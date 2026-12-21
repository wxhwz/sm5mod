/* ============================================================================
 * hd_dds.c - Zero-Dependency DDS Parser & D3DPOOL_DEFAULT GPU Uploader
 *
 * Supports both direct file->staging upload (zero extra heap copy) and
 * worker-decoded memory->staging upload (for .sm5pak LZ4 & parallel prefetch).
 * Uses a bounded reusable D3DPOOL_SYSTEMMEM staging texture + UpdateTexture()
 * so 4K/8K textures consume ~0 MB resident 32-bit process VA, and completely
 * bypasses the game's UploadTexture2D_R194 DXT 2x2/1x1 small-mip OOB bug.
 * ============================================================================ */
#include "hd_dds.h"
#include "sm5_io.h"
#include "sm5_log.h"
#include <stdlib.h>
#include <string.h>

#define HD_MAKEFOURCC(a, b, c, d) \
    ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) | \
     ((uint32_t)(uint8_t)(c) << 16) | ((uint32_t)(uint8_t)(d) << 24))

#define HD_FMT_DXT1 HD_MAKEFOURCC('D', 'X', 'T', '1')
#define HD_FMT_DXT3 HD_MAKEFOURCC('D', 'X', 'T', '3')
#define HD_FMT_DXT5 HD_MAKEFOURCC('D', 'X', 'T', '5')
#define HD_FMT_ATI2 HD_MAKEFOURCC('A', 'T', 'I', '2')
#define HD_FMT_BC5U HD_MAKEFOURCC('B', 'C', '5', 'U')
#define HD_FMT_DX10 HD_MAKEFOURCC('D', 'X', '1', '0')

/* Bounded single-slot reusable SYSTEMMEM staging cache */
typedef struct hd_staging_slot_s {
    IDirect3DDevice9  *owner_dev;
    IDirect3DTexture9 *sys_tex;
    uint32_t           w, h, mips;
    D3DFORMAT          fmt;
    uint64_t           bytes;
} hd_staging_slot_t;

static hd_staging_slot_t g_staging;
static CRITICAL_SECTION  g_staging_cs;
static int               g_staging_ready = 0;

static inline uint32_t rd32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void hd_dds_init(void)
{
    if (!g_staging_ready) {
        InitializeCriticalSection(&g_staging_cs);
        memset(&g_staging, 0, sizeof(g_staging));
        g_staging_ready = 1;
    }
}

void hd_dds_release_staging_cache(void)
{
    if (!g_staging_ready)
        return;
    EnterCriticalSection(&g_staging_cs);
    if (g_staging.sys_tex) {
        IDirect3DTexture9_Release(g_staging.sys_tex);
        g_staging.sys_tex = NULL;
    }
    memset(&g_staging, 0, sizeof(g_staging));
    LeaveCriticalSection(&g_staging_cs);
}

void hd_dds_shutdown(int proc_term)
{
    if (!g_staging_ready)
        return;
    if (proc_term) {
        /* Skip COM Release and CS teardown during DLL_PROCESS_DETACH termination. */
        g_staging_ready = 0;
        return;
    }
    hd_dds_release_staging_cache();
    DeleteCriticalSection(&g_staging_cs);
    g_staging_ready = 0;
}

uint32_t hd_dds_mip_row_bytes(const hd_dds_info_t *info, uint32_t w)
{
    if (info->is_compressed) {
        uint32_t bw = (w < 4u) ? 1u : ((w + 3u) >> 2);
        return bw * (uint32_t)info->block_bytes;
    }
    return w * (uint32_t)info->bytes_per_pixel;
}

uint32_t hd_dds_mip_rows(const hd_dds_info_t *info, uint32_t h)
{
    if (info->is_compressed)
        return (h < 4u) ? 1u : ((h + 3u) >> 2);
    return h;
}

/* Microsoft d3d9.dll does not recognize IHV FourCC ATI2 (BC5) as a 4x4 block-compressed
 * format inside CMipMap::ComputeMipMapSize; it allocates max(4, mw) * mh bytes per mip
 * (reporting lr.Pitch = max(4, mw)). For mips with mw < 4 or mh < 4, d3d9 allocates only
 * 4..16B instead of 16..32B, so writing a full BC5 block overflows the heap chunk header.
 * Cap ATI2 D3D9 mip count so the smallest mip is always >= 4x4 (multiple of 4). */
static uint32_t dds_effective_mip_count(const hd_dds_info_t *info, uint32_t mip_skip)
{
    if (!info || info->mips == 0u)
        return 0u;
    if (mip_skip >= info->mips)
        mip_skip = info->mips - 1u;
    uint32_t req = info->mips - mip_skip;
    if (info->d3d_fmt == (D3DFORMAT)HD_FMT_ATI2) {
        uint32_t mw = info->width >> mip_skip;
        uint32_t mh = info->height >> mip_skip;
        if (mw == 0u) mw = 1u;
        if (mh == 0u) mh = 1u;
        uint32_t safe = 0u;
        while (safe < req && mw >= 4u && mh >= 4u && (mw & 3u) == 0u && (mh & 3u) == 0u) {
            safe++;
            mw >>= 1;
            mh >>= 1;
        }
        return safe;
    }
    return req;
}

/* NVIDIA D3D9 LockRect on ATI2 (BC5) reports lr.Pitch = bytes_per_pixel_row (= row_bytes / 4)
 * even though the 4x4 block buffer is strictly contiguous (row_bytes per 4-pixel block row). */
static inline uint32_t dds_effective_row_stride(const hd_dds_info_t *info,
                                                uint32_t row_bytes, int32_t pitch)
{
    uint32_t p = (pitch > 0) ? (uint32_t)pitch : 0u;
    if (info->d3d_fmt == (D3DFORMAT)HD_FMT_ATI2 && p > 0u && p < row_bytes) {
        if ((uint64_t)p * 4ULL >= (uint64_t)row_bytes)
            p *= 4u;
        else
            p = row_bytes;
    }
    return (p >= row_bytes) ? p : row_bytes;
}

/* Defensive bounds check for LockRect to prevent heap buffer overflow on both
 * standard formats (requiring lr.Pitch >= row_bytes) and ATI2/BC5. */
static inline int dds_lock_fits(const hd_dds_info_t *info, uint32_t mh,
                                uint32_t row_bytes, uint32_t stride,
                                uint32_t rows, int32_t raw_pitch)
{
    if (raw_pitch <= 0)
        return 0;
    if (info->d3d_fmt != (D3DFORMAT)HD_FMT_ATI2)
        return ((uint32_t)raw_pitch >= row_bytes) ? 1 : 0;
    uint64_t alloc_cap = (uint64_t)(uint32_t)raw_pitch * (uint64_t)mh;
    uint64_t write_sz  = (uint64_t)stride * (uint64_t)rows;
    return (write_sz <= alloc_cap) ? 1 : 0;
}

static uint64_t dds_mip_bytes(const hd_dds_info_t *info, uint32_t w, uint32_t h)
{
    return (uint64_t)hd_dds_mip_row_bytes(info, w) * (uint64_t)hd_dds_mip_rows(info, h);
}

uint64_t hd_dds_chain_bytes(const hd_dds_info_t *info, uint32_t start_mip, uint32_t count)
{
    if (!info || info->width == 0u || info->height == 0u || count == 0u)
        return 0u;
    uint32_t w = (start_mip < 32u) ? (info->width >> start_mip) : 1u;
    uint32_t h = (start_mip < 32u) ? (info->height >> start_mip) : 1u;
    if (w == 0u) w = 1u;
    if (h == 0u) h = 1u;
    uint64_t total = 0u;
    for (uint32_t m = 0u; m < count; m++) {
        total += dds_mip_bytes(info, w, h);
        if (w > 1u) w >>= 1;
        if (h > 1u) h >>= 1;
    }
    return total;
}

uint8_t hd_dds_calc_tail_start(const hd_dds_info_t *info, uint32_t tail_max_dim)
{
    if (!info || tail_max_dim == 0u || info->mips <= 1u)
        return 0u;
    for (uint32_t s = 0u; s < info->mips; s++) {
        uint32_t w = info->width >> s;
        uint32_t h = info->height >> s;
        if (w == 0u) w = 1u;
        if (h == 0u) h = 1u;
        if (w <= tail_max_dim && h <= tail_max_dim)
            return (uint8_t)s;
    }
    return (uint8_t)(info->mips - 1u);
}

static int parse_dds_header(const uint8_t *hdr, size_t hdr_len,
                            uint32_t file_size, hd_dds_info_t *out)
{
    memset(out, 0, sizeof(*out));
    if (hdr_len < 128u || memcmp(hdr, "DDS ", 4) != 0)
        return 0;
    if (rd32_le(hdr + 4) != 124u)
        return 0;

    uint32_t height   = rd32_le(hdr + 12);
    uint32_t width    = rd32_le(hdr + 16);
    uint32_t mips     = rd32_le(hdr + 28);
    uint32_t pf_flags = rd32_le(hdr + 80);
    uint32_t fourcc   = rd32_le(hdr + 84);
    uint32_t rgb_bits = rd32_le(hdr + 88);
    uint32_t r_mask   = rd32_le(hdr + 92);
    uint32_t g_mask   = rd32_le(hdr + 96);
    uint32_t b_mask   = rd32_le(hdr + 100);
    uint32_t a_mask   = rd32_le(hdr + 104);

    if (width == 0u || height == 0u || width > 16384u || height > 16384u)
        return 0;
    if (mips == 0u) mips = 1u;
    if (mips > 16u) mips = 16u;

    out->width       = width;
    out->height      = height;
    out->mips        = mips;
    out->data_offset = 128u;
    out->file_size   = file_size;

    if (pf_flags & 0x4u) { /* DDPF_FOURCC */
        if (fourcc == HD_FMT_DX10) {
            if (hdr_len < 148u)
                return 0;
            uint32_t dxgi = rd32_le(hdr + 128);
            out->data_offset = 148u;
            switch (dxgi) {
                case 71: case 72:
                    out->d3d_fmt = D3DFMT_DXT1; out->ksg_fmt_idx = 6; out->is_compressed = 1; out->block_bytes = 8; break;
                case 74: case 75:
                    out->d3d_fmt = D3DFMT_DXT3; out->ksg_fmt_idx = 7; out->is_compressed = 1; out->block_bytes = 16; break;
                case 77: case 78:
                    out->d3d_fmt = D3DFMT_DXT5; out->ksg_fmt_idx = 8; out->is_compressed = 1; out->block_bytes = 16; break;
                case 83:
                    out->d3d_fmt = (D3DFORMAT)HD_FMT_ATI2; out->ksg_fmt_idx = 8; out->is_compressed = 1; out->block_bytes = 16; break;
                case 87: case 91:
                    out->d3d_fmt = D3DFMT_A8R8G8B8; out->ksg_fmt_idx = 1; out->bytes_per_pixel = 4; break;
                case 28: case 29:
                    out->d3d_fmt = D3DFMT_A8B8G8R8; out->ksg_fmt_idx = 0; out->bytes_per_pixel = 4; break;
                default:
                    return 0;
            }
        } else if (fourcc == HD_FMT_DXT1) {
            out->d3d_fmt = D3DFMT_DXT1; out->ksg_fmt_idx = 6; out->is_compressed = 1; out->block_bytes = 8;
        } else if (fourcc == HD_FMT_DXT3) {
            out->d3d_fmt = D3DFMT_DXT3; out->ksg_fmt_idx = 7; out->is_compressed = 1; out->block_bytes = 16;
        } else if (fourcc == HD_FMT_DXT5) {
            out->d3d_fmt = D3DFMT_DXT5; out->ksg_fmt_idx = 8; out->is_compressed = 1; out->block_bytes = 16;
        } else if (fourcc == HD_FMT_ATI2 || fourcc == HD_FMT_BC5U) {
            out->d3d_fmt = (D3DFORMAT)HD_FMT_ATI2; out->ksg_fmt_idx = 8; out->is_compressed = 1; out->block_bytes = 16;
        } else {
            return 0;
        }
    } else if (pf_flags & 0x40u) { /* DDPF_RGB */
        if (rgb_bits == 32u) {
            out->bytes_per_pixel = 4;
            if (r_mask == 0x00FF0000u && g_mask == 0x0000FF00u && b_mask == 0x000000FFu) {
                out->d3d_fmt = (a_mask == 0xFF000000u) ? D3DFMT_A8R8G8B8 : D3DFMT_X8R8G8B8;
                out->ksg_fmt_idx = 1;
            } else if (r_mask == 0x000000FFu && g_mask == 0x0000FF00u && b_mask == 0x00FF0000u) {
                out->d3d_fmt = D3DFMT_A8B8G8R8;
                out->ksg_fmt_idx = 0;
            } else {
                return 0;
            }
        } else {
            return 0;
        }
    } else if ((pf_flags & 0x20000u) && (pf_flags & 0x1u) && rgb_bits == 16u) {
        out->d3d_fmt = D3DFMT_A8L8; out->ksg_fmt_idx = 20; out->bytes_per_pixel = 2;
    } else if ((pf_flags & 0x20000u) && rgb_bits == 8u) {
        out->d3d_fmt = D3DFMT_L8; out->ksg_fmt_idx = 15; out->bytes_per_pixel = 1;
    } else if ((pf_flags & 0x2u) && rgb_bits == 8u) {
        out->d3d_fmt = D3DFMT_A8; out->ksg_fmt_idx = 15; out->bytes_per_pixel = 1;
    } else {
        return 0;
    }

    uint64_t need = (uint64_t)out->data_offset + hd_dds_chain_bytes(out, 0u, out->mips);
    if ((uint64_t)file_size < need)
        return 0;
    return 1;
}

int hd_dds_probe_file(const char *path, hd_dds_info_t *out_info, uint64_t *out_mtime)
{
    if (!path || !out_info)
        return 0;

    HANDLE hf = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE)
        return 0;

    BY_HANDLE_FILE_INFORMATION fi;
    if (!GetFileInformationByHandle(hf, &fi)) {
        CloseHandle(hf);
        return 0;
    }
    uint64_t fsz = ((uint64_t)fi.nFileSizeHigh << 32) | (uint64_t)fi.nFileSizeLow;
    if (fsz < 128u || fsz > 0x7FFFFFFFULL) {
        CloseHandle(hf);
        return 0;
    }
    if (out_mtime) {
        *out_mtime = ((uint64_t)fi.ftLastWriteTime.dwHighDateTime << 32) |
                     (uint64_t)fi.ftLastWriteTime.dwLowDateTime;
    }

    uint8_t hdr[148];
    DWORD got = 0;
    BOOL ok = ReadFile(hf, hdr, (DWORD)sizeof(hdr), &got, NULL);
    CloseHandle(hf);
    if (!ok || got < 128u)
        return 0;
    return parse_dds_header(hdr, (size_t)got, (uint32_t)fsz, out_info);
}

uint32_t hd_dds_choose_mip_skip(const hd_dds_info_t *info, uint64_t current_hd_vram_bytes)
{
    uint32_t skip = (g_hd_cfg.hd_mip_skip > 0) ? (uint32_t)g_hd_cfg.hd_mip_skip : 0u;
    if (g_hd_cfg.vram_budget_mb > 0 && info->mips > 1u) {
        uint64_t budget = (uint64_t)g_hd_cfg.vram_budget_mb * 1024ULL * 1024ULL;
        while (skip + 1u < info->mips && (info->width >> skip) > 512u && (info->height >> skip) > 512u) {
            uint64_t need = hd_dds_chain_bytes(info, skip, info->mips - skip);
            if (current_hd_vram_bytes + need <= budget)
                break;
            skip++;
        }
    }
    if (skip >= info->mips)
        skip = info->mips - 1u;
    return skip;
}

int hd_dds_create_default_tex(IDirect3DDevice9 *d3d, const hd_dds_info_t *info,
                              uint32_t mip_skip, IDirect3DTexture9 **out_tex,
                              uint32_t *out_w, uint32_t *out_h, uint32_t *out_mips,
                              uint64_t *out_vram_bytes)
{
    if (!d3d || !info || !out_tex || info->mips == 0u)
        return 0;
    if (mip_skip >= info->mips)
        mip_skip = info->mips - 1u;

    uint32_t w = info->width >> mip_skip;
    uint32_t h = info->height >> mip_skip;
    if (w == 0u) w = 1u;
    if (h == 0u) h = 1u;
    uint32_t mips = dds_effective_mip_count(info, mip_skip);
    if (mips == 0u) {
        SM5_LOGE("hd_dds", "CreateTexture(DEFAULT %ux%u fmt=0x%08X) invalid effective mip count (0)",
                 w, h, (unsigned)info->d3d_fmt);
        return 0;
    }

    IDirect3DTexture9 *tex = NULL;
    HRESULT hr = IDirect3DDevice9_CreateTexture(
        d3d, w, h, mips, 0, info->d3d_fmt, D3DPOOL_DEFAULT, &tex, NULL);
    if (FAILED(hr) || !tex) {
        SM5_LOGE("hd_dds", "CreateTexture(DEFAULT %ux%u mips=%u fmt=0x%08X) failed hr=0x%08X",
                 w, h, mips, (unsigned)info->d3d_fmt, (unsigned)hr);
        return 0;
    }

    *out_tex = tex;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    if (out_mips) *out_mips = mips;
    if (out_vram_bytes) *out_vram_bytes = hd_dds_chain_bytes(info, mip_skip, mips);
    return 1;
}

int hd_dds_create_and_upload_managed(IDirect3DDevice9 *d3d, const uint8_t *raw_mips,
                                     uint32_t raw_bytes, const hd_dds_info_t *info,
                                     IDirect3DTexture9 **out_tex, uint32_t *out_w,
                                     uint32_t *out_h, uint32_t *out_mips)
{
    if (!d3d || !raw_mips || !info || !out_tex || info->mips == 0u)
        return 0;

    uint32_t w    = info->width;
    uint32_t h    = info->height;
    uint32_t mips = dds_effective_mip_count(info, 0u);
    if (mips == 0u)
        return 0;
    uint64_t need = hd_dds_chain_bytes(info, 0u, mips);
    if (need == 0u || (uint64_t)raw_bytes < need)
        return 0;

    IDirect3DTexture9 *tex = NULL;
    HRESULT hr = IDirect3DDevice9_CreateTexture(
        d3d, w, h, mips, 0, info->d3d_fmt, D3DPOOL_MANAGED, &tex, NULL);
    if (FAILED(hr) || !tex) {
        /* Fallback for raw D3D9Ex devices where D3DPOOL_MANAGED is rejected. */
        uint32_t dw = 0u, dh = 0u, dm = 0u;
        if (!hd_dds_create_default_tex(d3d, info, 0u, &tex, &dw, &dh, &dm, NULL))
            return 0;
        if (!hd_dds_upload_mem(d3d, raw_mips, raw_bytes, info, 0u, tex)) {
            IDirect3DTexture9_Release(tex);
            return 0;
        }
        *out_tex = tex;
        if (out_w) *out_w = dw;
        if (out_h) *out_h = dh;
        if (out_mips) *out_mips = dm;
        return 1;
    }

    int ok = 1;
    const uint8_t *src = raw_mips;
    uint32_t mw = w, mh = h;
    for (uint32_t m = 0u; m < mips; m++) {
        D3DLOCKED_RECT lr;
        hr = IDirect3DTexture9_LockRect(tex, m, &lr, NULL, 0);
        if (FAILED(hr) || !lr.pBits) {
            ok = 0;
            break;
        }
        uint32_t row_bytes = hd_dds_mip_row_bytes(info, mw);
        uint32_t rows      = hd_dds_mip_rows(info, mh);
        uint32_t stride    = dds_effective_row_stride(info, row_bytes, lr.Pitch);
        if (!dds_lock_fits(info, mh, row_bytes, stride, rows, lr.Pitch)) {
            SM5_LOGE("hd_dds", "LockRect(managed mip=%u %ux%u) bounds guard pitch=%d row=%u",
                     m, mw, mh, lr.Pitch, row_bytes);
            IDirect3DTexture9_UnlockRect(tex, m);
            ok = 0;
            break;
        }
        if (stride == row_bytes) {
            uint32_t sz = row_bytes * rows;
            memcpy(lr.pBits, src, sz);
            src += sz;
        } else {
            uint8_t *dst_row = (uint8_t *)lr.pBits;
            for (uint32_t r = 0u; r < rows; r++) {
                memcpy(dst_row, src, row_bytes);
                src += row_bytes;
                dst_row += stride;
            }
        }
        IDirect3DTexture9_UnlockRect(tex, m);
        if (mw > 1u) mw >>= 1;
        if (mh > 1u) mh >>= 1;
    }

    if (!ok) {
        IDirect3DTexture9_Release(tex);
        return 0;
    }

    *out_tex = tex;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    if (out_mips) *out_mips = mips;
    return 1;
}

static IDirect3DTexture9 *acquire_staging(IDirect3DDevice9 *d3d, uint32_t w, uint32_t h,
                                          uint32_t mips, D3DFORMAT fmt, uint64_t bytes,
                                          int *out_cached)
{
    *out_cached = 0;
    uint64_t cap = (g_hd_cfg.staging_cache_mb > 0)
                 ? ((uint64_t)g_hd_cfg.staging_cache_mb * 1024ULL * 1024ULL)
                 : 0ULL;

    if (cap > 0u && bytes <= cap && g_staging_ready) {
        EnterCriticalSection(&g_staging_cs);
        if (g_staging.sys_tex && g_staging.owner_dev == d3d &&
            g_staging.w == w && g_staging.h == h &&
            g_staging.mips == mips && g_staging.fmt == fmt) {
            *out_cached = 1;
            return g_staging.sys_tex;
        }
        if (g_staging.sys_tex) {
            IDirect3DTexture9_Release(g_staging.sys_tex);
            g_staging.sys_tex = NULL;
        }
        IDirect3DTexture9 *st = NULL;
        HRESULT hr = IDirect3DDevice9_CreateTexture(
            d3d, w, h, mips, 0, fmt, D3DPOOL_SYSTEMMEM, &st, NULL);
        if (SUCCEEDED(hr) && st) {
            g_staging.owner_dev = d3d;
            g_staging.sys_tex   = st;
            g_staging.w         = w;
            g_staging.h         = h;
            g_staging.mips      = mips;
            g_staging.fmt       = fmt;
            g_staging.bytes     = bytes;
            *out_cached = 1;
            return st;
        }
        LeaveCriticalSection(&g_staging_cs);
        SM5_LOGE("hd_dds", "CreateTexture(SYSTEMMEM cached %ux%u mips=%u fmt=0x%08X) failed hr=0x%08X",
                 w, h, mips, (unsigned)fmt, (unsigned)hr);
        return NULL;
    }

    IDirect3DTexture9 *st = NULL;
    HRESULT hr = IDirect3DDevice9_CreateTexture(
        d3d, w, h, mips, 0, fmt, D3DPOOL_SYSTEMMEM, &st, NULL);
    if (FAILED(hr) || !st) {
        SM5_LOGE("hd_dds", "CreateTexture(SYSTEMMEM %ux%u mips=%u fmt=0x%08X) failed hr=0x%08X",
                 w, h, mips, (unsigned)fmt, (unsigned)hr);
        return NULL;
    }
    return st;
}

static void release_staging(IDirect3DTexture9 *st, int cached)
{
    if (cached)
        LeaveCriticalSection(&g_staging_cs);
    else if (st)
        IDirect3DTexture9_Release(st);
}

static int read_exact(HANDLE hf, void *dst, DWORD bytes)
{
    uint8_t *p = (uint8_t *)dst;
    DWORD left = bytes;
    while (left > 0u) {
        DWORD got = 0;
        if (!ReadFile(hf, p, left, &got, NULL) || got == 0u)
            return 0;
        p += got;
        left -= got;
    }
    return 1;
}

int hd_dds_read_file_to_mem(const char *path, const hd_dds_info_t *info,
                            uint32_t mip_skip, uint8_t **out_buf, uint32_t *out_bytes)
{
    if (!path || !info || !out_buf || !out_bytes || info->mips == 0u)
        return 0;
    if (mip_skip >= info->mips)
        mip_skip = info->mips - 1u;

    uint32_t mips   = info->mips - mip_skip;
    uint64_t need64 = hd_dds_chain_bytes(info, mip_skip, mips);
    if (need64 == 0u || need64 > 0x10000000ULL)
        return 0;
    uint32_t need = (uint32_t)need64;

    HANDLE hf = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                            OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hf == INVALID_HANDLE_VALUE)
        return 0;

    uint64_t seek_off = (uint64_t)info->data_offset + hd_dds_chain_bytes(info, 0u, mip_skip);
    uint8_t *buf = (uint8_t *)malloc(need);
    if (!buf) {
        CloseHandle(hf);
        return 0;
    }

    int ok = sm5_io_pread_exact(hf, seek_off, buf, need);
    CloseHandle(hf);
    if (!ok) {
        free(buf);
        return 0;
    }

    *out_buf   = buf;
    *out_bytes = need;
    return 1;
}

int hd_dds_upload_mem(IDirect3DDevice9 *d3d, const uint8_t *raw_mips, uint32_t raw_bytes,
                      const hd_dds_info_t *info, uint32_t mip_skip,
                      IDirect3DTexture9 *dst_gpu_tex)
{
    if (!d3d || !raw_mips || !info || !dst_gpu_tex || info->mips == 0u)
        return 0;
    if (mip_skip >= info->mips)
        mip_skip = info->mips - 1u;

    uint32_t w = info->width >> mip_skip;
    uint32_t h = info->height >> mip_skip;
    if (w == 0u) w = 1u;
    if (h == 0u) h = 1u;
    uint32_t mips = dds_effective_mip_count(info, mip_skip);
    if (mips == 0u)
        return 0;
    uint64_t need = hd_dds_chain_bytes(info, mip_skip, mips);
    if ((uint64_t)raw_bytes < need)
        return 0;

    int cached = 0;
    IDirect3DTexture9 *sys_tex = acquire_staging(d3d, w, h, mips, info->d3d_fmt, need, &cached);
    if (!sys_tex)
        return 0;

    int ok = 1;
    const uint8_t *src = raw_mips;
    uint32_t mw = w, mh = h;
    for (uint32_t m = 0u; m < mips; m++) {
        D3DLOCKED_RECT lr;
        HRESULT hr = IDirect3DTexture9_LockRect(sys_tex, m, &lr, NULL, 0);
        if (FAILED(hr) || !lr.pBits) {
            SM5_LOGE("hd_dds", "LockRect(mem mip=%u) failed hr=0x%08X", m, (unsigned)hr);
            ok = 0;
            break;
        }
        uint32_t row_bytes = hd_dds_mip_row_bytes(info, mw);
        uint32_t rows      = hd_dds_mip_rows(info, mh);
        uint32_t stride    = dds_effective_row_stride(info, row_bytes, lr.Pitch);
        if (!dds_lock_fits(info, mh, row_bytes, stride, rows, lr.Pitch)) {
            SM5_LOGE("hd_dds", "LockRect(mem mip=%u %ux%u) bounds guard pitch=%d row=%u",
                     m, mw, mh, lr.Pitch, row_bytes);
            IDirect3DTexture9_UnlockRect(sys_tex, m);
            ok = 0;
            break;
        }
        if (stride == row_bytes) {
            uint32_t sz = row_bytes * rows;
            memcpy(lr.pBits, src, sz);
            src += sz;
        } else {
            uint8_t *dst_row = (uint8_t *)lr.pBits;
            for (uint32_t r = 0u; r < rows; r++) {
                memcpy(dst_row, src, row_bytes);
                src += row_bytes;
                dst_row += stride;
            }
        }
        IDirect3DTexture9_UnlockRect(sys_tex, m);
        if (mw > 1u) mw >>= 1;
        if (mh > 1u) mh >>= 1;
    }

    if (ok) {
        HRESULT hr = IDirect3DDevice9_UpdateTexture(
            d3d, (IDirect3DBaseTexture9 *)sys_tex, (IDirect3DBaseTexture9 *)dst_gpu_tex);
        if (FAILED(hr)) {
            SM5_LOGE("hd_dds", "UpdateTexture(mem) failed hr=0x%08X", (unsigned)hr);
            ok = 0;
        }
    }

    release_staging(sys_tex, cached);
    return ok;
}

int hd_dds_upload_file(IDirect3DDevice9 *d3d, const char *path, const hd_dds_info_t *info,
                       uint32_t mip_skip, IDirect3DTexture9 *dst_gpu_tex)
{
    if (!d3d || !path || !info || !dst_gpu_tex || info->mips == 0u)
        return 0;
    if (mip_skip >= info->mips)
        mip_skip = info->mips - 1u;

    uint32_t w = info->width >> mip_skip;
    uint32_t h = info->height >> mip_skip;
    if (w == 0u) w = 1u;
    if (h == 0u) h = 1u;
    uint32_t mips = dds_effective_mip_count(info, mip_skip);
    if (mips == 0u)
        return 0;
    uint64_t vbytes = hd_dds_chain_bytes(info, mip_skip, mips);

    HANDLE hf = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                            OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        SM5_LOGE("hd_dds", "cannot open DDS %s (%lu)", path, GetLastError());
        return 0;
    }

    uint64_t seek_off = (uint64_t)info->data_offset + hd_dds_chain_bytes(info, 0u, mip_skip);
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)seek_off;
    if (!SetFilePointerEx(hf, li, NULL, FILE_BEGIN)) {
        CloseHandle(hf);
        return 0;
    }

    int cached = 0;
    IDirect3DTexture9 *sys_tex = acquire_staging(d3d, w, h, mips, info->d3d_fmt, vbytes, &cached);
    if (!sys_tex) {
        CloseHandle(hf);
        return 0;
    }

    int ok = 1;
    uint32_t mw = w, mh = h;
    for (uint32_t m = 0u; m < mips; m++) {
        D3DLOCKED_RECT lr;
        HRESULT hr = IDirect3DTexture9_LockRect(sys_tex, m, &lr, NULL, 0);
        if (FAILED(hr) || !lr.pBits) {
            SM5_LOGE("hd_dds", "LockRect(mip=%u) failed hr=0x%08X on %s", m, (unsigned)hr, path);
            ok = 0;
            break;
        }
        uint32_t row_bytes = hd_dds_mip_row_bytes(info, mw);
        uint32_t rows      = hd_dds_mip_rows(info, mh);
        uint32_t stride    = dds_effective_row_stride(info, row_bytes, lr.Pitch);
        if (!dds_lock_fits(info, mh, row_bytes, stride, rows, lr.Pitch)) {
            SM5_LOGE("hd_dds", "LockRect(file mip=%u %ux%u) bounds guard pitch=%d row=%u on %s",
                     m, mw, mh, lr.Pitch, row_bytes, path);
            IDirect3DTexture9_UnlockRect(sys_tex, m);
            ok = 0;
            break;
        }
        if (stride == row_bytes) {
            if (!read_exact(hf, lr.pBits, row_bytes * rows))
                ok = 0;
        } else {
            uint8_t *dst_row = (uint8_t *)lr.pBits;
            for (uint32_t r = 0u; r < rows; r++) {
                if (!read_exact(hf, dst_row, row_bytes)) {
                    ok = 0;
                    break;
                }
                dst_row += stride;
            }
        }
        IDirect3DTexture9_UnlockRect(sys_tex, m);
        if (!ok)
            break;
        if (mw > 1u) mw >>= 1;
        if (mh > 1u) mh >>= 1;
    }

    CloseHandle(hf);

    if (ok) {
        InterlockedExchangeAdd64((volatile LONGLONG *)&g_hd_stats.io_bytes_read, (LONGLONG)vbytes);
        InterlockedExchangeAdd64((volatile LONGLONG *)&g_hd_stats.io_bytes_decoded, (LONGLONG)vbytes);
        HRESULT hr = IDirect3DDevice9_UpdateTexture(
            d3d, (IDirect3DBaseTexture9 *)sys_tex, (IDirect3DBaseTexture9 *)dst_gpu_tex);
        if (FAILED(hr)) {
            SM5_LOGE("hd_dds", "UpdateTexture failed hr=0x%08X on %s", (unsigned)hr, path);
            ok = 0;
        }
    }

    release_staging(sys_tex, cached);
    return ok;
}
