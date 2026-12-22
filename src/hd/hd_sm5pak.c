/* ============================================================================
 * hd_sm5pak.c - .sm5pak v1 Archive Mounter & Lock-Free Parallel LZ4 Reader
 *
 * Mounts packs\*.sm5pak in ascending lexicographical order (later packs
 * override earlier packs; loose overrides\ still takes top priority in VFS).
 * Uses a per-worker-slot Win32 file HANDLE array with sm5_io_pread_exact()
 * (zero 32-bit VA mmap bloat, zero ReadFile lock contention across workers).
 * ============================================================================ */
#include "hd_sm5pak.h"
#include "hd_dds.h"
#include "sm5_exe_detect.h"
#include "sm5_io.h"
#include "sm5_log.h"
#include "sm5_lz4.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HD_PAK_HANDLE_SLOTS (HD_MAX_IO_WORKERS + 2u)
#define HD_PAK_MAX_PAYLOAD  0x10000000u /* 256 MB sanity cap */

typedef struct hd_pak_archive_s {
    char             name[MAX_PATH];
    char             full_path[MAX_PATH];
    uint8_t          is_lang_specific; /* 1 = native active-EXE entry_ids (packs_<lang>\) */
    hd_pak_header_t  hdr;
    hd_pak_entry_t  *entries;
    HANDLE           handles[HD_PAK_HANDLE_SLOTS];
    CRITICAL_SECTION handle_cs;
} hd_pak_archive_t;

static hd_pak_archive_t *g_packs[HD_MAX_PACKS];
static uint32_t          g_pack_count      = 0u;
static int               g_pak_initialized = 0;

static int cmp_str_ci(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return _stricmp(sa, sb);
}

static int validate_pak_entry(const hd_pak_entry_t *e)
{
    if (!e)
        return 0;
    if (e->width == 0u || e->height == 0u || e->width > 16384u || e->height > 16384u)
        return 0;
    if (e->mips == 0u || e->mips > 16u || e->tail_start_mip >= e->mips)
        return 0;
    if (e->is_compressed) {
        if (e->elem_bytes != 8u && e->elem_bytes != 16u)
            return 0;
    } else {
        if (e->elem_bytes != 1u && e->elem_bytes != 2u && e->elem_bytes != 4u)
            return 0;
    }
    if (e->tail_raw_size == 0u || e->tail_raw_size > HD_PAK_MAX_PAYLOAD ||
        e->tail_comp_size > HD_PAK_MAX_PAYLOAD)
        return 0;
    if ((e->flags & HD_PAK_ENT_FLAG_TAIL_LZ4) && e->tail_comp_size == 0u)
        return 0;
    if (e->top_raw_size > 0u) {
        if (e->top_raw_size > HD_PAK_MAX_PAYLOAD || e->top_comp_size > HD_PAK_MAX_PAYLOAD)
            return 0;
        if ((e->flags & HD_PAK_ENT_FLAG_TOP_LZ4) && e->top_comp_size == 0u)
            return 0;
    }
    return 1;
}

static HANDLE acquire_pak_handle(hd_pak_archive_t *pak, uint32_t worker_slot)
{
    uint32_t slot = (worker_slot < HD_PAK_HANDLE_SLOTS) ? worker_slot : (HD_PAK_HANDLE_SLOTS - 1u);
    HANDLE h = (HANDLE)InterlockedCompareExchangePointer(
        (PVOID volatile *)&pak->handles[slot], NULL, NULL);
    if (h != INVALID_HANDLE_VALUE)
        return h;

    EnterCriticalSection(&pak->handle_cs);
    h = pak->handles[slot];
    if (h == INVALID_HANDLE_VALUE) {
        h = CreateFileA(pak->full_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL,
                        OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, NULL);
        InterlockedExchangePointer((PVOID volatile *)&pak->handles[slot], h);
    }
    LeaveCriticalSection(&pak->handle_cs);
    return h;
}

static hd_pak_archive_t *mount_one_pak(const char *full_path, const char *name)
{
    HANDLE hf = CreateFileA(full_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL,
                            OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        SM5_LOGE("hd_pak", "cannot open %s (%lu)", full_path, GetLastError());
        return NULL;
    }

    hd_pak_header_t hdr;
    if (!sm5_io_pread_exact(hf, 0u, &hdr, (uint32_t)sizeof(hdr))) {
        CloseHandle(hf);
        return NULL;
    }
    if (hdr.magic != HD_PAK_MAGIC || hdr.version != HD_PAK_VERSION) {
        SM5_LOGW("hd_pak", "%s bad magic/version (0x%08X v%u), skipping", name, hdr.magic, hdr.version);
        CloseHandle(hf);
        return NULL;
    }
    if ((hdr.flags & HD_PAK_HDR_FLAG_COMPANION_NRM) && !g_hd_cfg.enable_companion_maps) {
        SM5_LOGI("hd_pak", "skipping companion normal pack %s (EnableCompanionMaps=0)", name);
        CloseHandle(hf);
        return NULL;
    }
    if (hdr.entry_count == 0u ||
        hdr.index_bytes != (uint64_t)hdr.entry_count * (uint64_t)sizeof(hd_pak_entry_t) ||
        hdr.index_bytes > HD_PAK_MAX_PAYLOAD) {
        SM5_LOGW("hd_pak", "%s empty or invalid index_bytes", name);
        CloseHandle(hf);
        return NULL;
    }

    hd_pak_entry_t *ents = (hd_pak_entry_t *)malloc((size_t)hdr.index_bytes);
    if (!ents) {
        CloseHandle(hf);
        return NULL;
    }
    if (!sm5_io_pread_exact(hf, hdr.index_offset, ents, (uint32_t)hdr.index_bytes)) {
        free(ents);
        CloseHandle(hf);
        return NULL;
    }

    uint64_t h64 = sm5_xxh64(ents, (size_t)hdr.index_bytes, 0x534D354944583031ULL);
    if (h64 != hdr.index_hash64) {
        SM5_LOGE("hd_pak", "%s index_hash64 mismatch, skipping corrupted archive", name);
        free(ents);
        CloseHandle(hf);
        return NULL;
    }

    hd_pak_archive_t *pak = (hd_pak_archive_t *)calloc(1, sizeof(hd_pak_archive_t));
    if (!pak) {
        free(ents);
        CloseHandle(hf);
        return NULL;
    }

    lstrcpynA(pak->name, name, MAX_PATH);
    lstrcpynA(pak->full_path, full_path, MAX_PATH);
    pak->hdr     = hdr;
    pak->entries = ents;
    InitializeCriticalSection(&pak->handle_cs);
    for (uint32_t i = 0u; i < HD_PAK_HANDLE_SLOTS; i++)
        pak->handles[i] = INVALID_HANDLE_VALUE;
    pak->handles[0] = hf; /* reuse boot handle for slot 0 */

    return pak;
}

static int pak_dir_exists(const char *path)
{
    if (!path || !path[0])
        return 0;
    DWORD attr = GetFileAttributesA(path);
    return (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) ? 1 : 0;
}

static void mount_packs_from_dir(const char *dir_path, int is_lang_specific, uint32_t *io_total_ents)
{
    if (!dir_path || !dir_path[0])
        return;

    char pat[MAX_PATH];
    int n = _snprintf(pat, sizeof(pat), "%s\\*.sm5pak", dir_path);
    if (n < 0 || (size_t)n >= sizeof(pat))
        return;

    WIN32_FIND_DATAA fd;
    HANDLE hf = FindFirstFileA(pat, &fd);
    if (hf == INVALID_HANDLE_VALUE) {
        if (!is_lang_specific)
            SM5_LOGI("hd_pak", "no *.sm5pak found in %s", dir_path);
        return;
    }

    char *names[HD_MAX_PACKS];
    uint32_t ncnt = 0u;
    uint32_t skipped_overflow = 0u;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        if (g_pack_count + ncnt < HD_MAX_PACKS) {
            size_t len = strlen(fd.cFileName);
            names[ncnt] = (char *)malloc(len + 1u);
            if (names[ncnt]) {
                memcpy(names[ncnt], fd.cFileName, len + 1u);
                ncnt++;
            }
        } else {
            skipped_overflow++;
        }
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);
    if (skipped_overflow > 0u) {
        SM5_LOGW("hd_pak", "found more than %u .sm5pak archives; %u extra archive(s) skipped",
                 HD_MAX_PACKS, skipped_overflow);
    }

    if (ncnt > 1u)
        qsort(names, ncnt, sizeof(char *), cmp_str_ci);

    for (uint32_t i = 0u; i < ncnt; i++) {
        char full[MAX_PATH];
        int fn = _snprintf(full, sizeof(full), "%s\\%s", dir_path, names[i]);
        if (fn < 0 || (size_t)fn >= sizeof(full)) {
            free(names[i]);
            continue;
        }

        hd_pak_archive_t *pak = mount_one_pak(full, names[i]);
        if (pak) {
            pak->is_lang_specific = (uint8_t)(is_lang_specific ? 1u : 0u);
            g_packs[g_pack_count++] = pak;
            *io_total_ents += pak->hdr.entry_count;
            double comp_mb = (double)pak->hdr.total_comp_bytes / (1024.0 * 1024.0);
            double raw_mb  = (double)pak->hdr.total_raw_bytes / (1024.0 * 1024.0);
            double pct = pak->hdr.total_raw_bytes
                       ? (100.0 * (double)pak->hdr.total_comp_bytes / (double)pak->hdr.total_raw_bytes)
                       : 100.0;
            SM5_LOGI("hd_pak", "mounted [%u] %s%s%s | entries=%u | payload=%.2f/%.2f MB (%.1f%%)",
                     g_pack_count - 1u, pak->name,
                     is_lang_specific ? " [LANG]" : "",
                     (pak->hdr.flags & HD_PAK_HDR_FLAG_COMPANION_NRM) ? " [COMPANION_NRM]" : "",
                     pak->hdr.entry_count, comp_mb, raw_mb, pct);
        }
        free(names[i]);
    }
}

void hd_sm5pak_init(void)
{
    if (g_pak_initialized)
        return;

    memset(g_packs, 0, sizeof(g_packs));
    g_pack_count = 0u;
    g_pak_initialized = 1;

    hd_resolve_asset_dirs();

    if (!g_hd_cfg.enable_packs || !g_hd_cfg.packs_dir[0]) {
        SM5_LOGI("hd_pak", "disabled via config");
        return;
    }

    uint32_t total_ents = 0u;
    /* 1. Shared packs (TW-indexed baseline; auto-remapped on non-TW EXEs) */
    mount_packs_from_dir(g_hd_cfg.packs_dir, 0, &total_ents);

    /* 2. Optional language-specific packs (packs_<lang>\, native active-EXE entry_ids, higher priority) */
    const sm5_exe_info_t *exe = sm5_exe_get_info();
    const char *lang = (exe && exe->profile && exe->profile->lang_tag && exe->profile->lang_tag[0])
                     ? exe->profile->lang_tag : NULL;
    if (lang) {
        char base_dir[MAX_PATH];
        lstrcpynA(base_dir, g_hd_cfg.packs_dir, (int)sizeof(base_dir));
        size_t blen = strlen(base_dir);
        while (blen > 0u && (base_dir[blen - 1u] == '\\' || base_dir[blen - 1u] == '/'))
            base_dir[--blen] = '\0';

        char lang_dir1[MAX_PATH] = { 0 };
        int n1 = _snprintf(lang_dir1, sizeof(lang_dir1), "%s_%s", base_dir, lang);
        if (n1 > 0 && (size_t)n1 < sizeof(lang_dir1) && pak_dir_exists(lang_dir1))
            mount_packs_from_dir(lang_dir1, 1, &total_ents);

        if (g_sm5_mod_dir[0]) {
            char lang_dir2[MAX_PATH] = { 0 };
            int n2 = _snprintf(lang_dir2, sizeof(lang_dir2), "%s\\packs_%s", g_sm5_mod_dir, lang);
            if (n2 > 0 && (size_t)n2 < sizeof(lang_dir2) &&
                (!lang_dir1[0] || _stricmp(lang_dir1, lang_dir2) != 0) &&
                pak_dir_exists(lang_dir2)) {
                mount_packs_from_dir(lang_dir2, 1, &total_ents);
            }
        }
    }

    g_hd_stats.packs_mounted = g_pack_count;
    g_hd_stats.pak_entries   = total_ents;
}

void hd_sm5pak_shutdown(int proc_term)
{
    if (proc_term) {
        g_pack_count = 0u;
        g_pak_initialized = 0;
        return;
    }
    for (uint32_t i = 0u; i < g_pack_count; i++) {
        hd_pak_archive_t *pak = g_packs[i];
        if (!pak)
            continue;
        for (uint32_t s = 0u; s < HD_PAK_HANDLE_SLOTS; s++) {
            if (pak->handles[s] != INVALID_HANDLE_VALUE) {
                CloseHandle(pak->handles[s]);
                pak->handles[s] = INVALID_HANDLE_VALUE;
            }
        }
        DeleteCriticalSection(&pak->handle_cs);
        free(pak->entries);
        free(pak);
        g_packs[i] = NULL;
    }
    g_pack_count = 0u;
    g_pak_initialized = 0;
}

uint32_t hd_sm5pak_get_count(void)
{
    return g_pack_count;
}

const hd_pak_entry_t *hd_sm5pak_get_entries(uint32_t pak_idx, uint32_t *out_count)
{
    if (pak_idx >= g_pack_count || !g_packs[pak_idx]) {
        if (out_count) *out_count = 0u;
        return NULL;
    }
    if (out_count) *out_count = g_packs[pak_idx]->hdr.entry_count;
    return g_packs[pak_idx]->entries;
}

const char *hd_sm5pak_get_name(uint32_t pak_idx)
{
    if (pak_idx >= g_pack_count || !g_packs[pak_idx])
        return "<none>";
    return g_packs[pak_idx]->name;
}

int hd_sm5pak_is_lang_specific(uint32_t pak_idx)
{
    if (pak_idx >= g_pack_count || !g_packs[pak_idx])
        return 0;
    return g_packs[pak_idx]->is_lang_specific ? 1 : 0;
}

void hd_sm5pak_entry_to_dds_info(const hd_pak_entry_t *e, hd_dds_info_t *out_info)
{
    memset(out_info, 0, sizeof(*out_info));
    out_info->width           = e->width;
    out_info->height          = e->height;
    out_info->mips            = e->mips;
    out_info->d3d_fmt         = (D3DFORMAT)e->d3d_fmt;
    out_info->ksg_fmt_idx     = e->ksg_fmt_idx;
    out_info->is_compressed   = e->is_compressed;
    out_info->block_bytes     = e->is_compressed ? e->elem_bytes : 0u;
    out_info->bytes_per_pixel = e->is_compressed ? 0u : e->elem_bytes;
    out_info->data_offset     = 0u;
    out_info->file_size       = e->top_raw_size + e->tail_raw_size;
}

int hd_sm5pak_read_mips(uint32_t pak_idx, uint32_t ent_idx, uint32_t mip_skip,
                        uint32_t worker_slot, uint8_t **out_buf, uint32_t *out_bytes,
                        uint32_t *out_disk_bytes)
{
    if (pak_idx >= g_pack_count || !g_packs[pak_idx] || !out_buf || !out_bytes)
        return 0;
    hd_pak_archive_t *pak = g_packs[pak_idx];
    if (ent_idx >= pak->hdr.entry_count)
        return 0;

    const hd_pak_entry_t *e = &pak->entries[ent_idx];
    if (!validate_pak_entry(e))
        return 0;
    if (mip_skip >= e->mips)
        mip_skip = (uint32_t)(e->mips - 1u);

    HANDLE hf = acquire_pak_handle(pak, worker_slot);
    if (hf == INVALID_HANDLE_VALUE)
        return 0;

    hd_dds_info_t info;
    hd_sm5pak_entry_to_dds_info(e, &info);

    /* Fast path: mip_skip >= tail_start_mip -> skip MipTop completely and read MipTail only. */
    if (mip_skip >= e->tail_start_mip || e->top_raw_size == 0u) {
        uint8_t *tail_raw = (uint8_t *)malloc(e->tail_raw_size);
        if (!tail_raw)
            return 0;

        int ok = 0;
        if (e->flags & HD_PAK_ENT_FLAG_TAIL_LZ4) {
            uint8_t *comp = (uint8_t *)malloc(e->tail_comp_size);
            if (comp && sm5_io_pread_exact(hf, e->tail_offset, comp, e->tail_comp_size)) {
                int dec = sm5_lz4_decompress_safe(comp, (int)e->tail_comp_size,
                                                  tail_raw, (int)e->tail_raw_size);
                ok = (dec == (int)e->tail_raw_size);
            }
            free(comp);
        } else {
            ok = sm5_io_pread_exact(hf, e->tail_offset, tail_raw, e->tail_raw_size);
        }

        if (!ok) {
            free(tail_raw);
            return 0;
        }

        if (out_disk_bytes)
            *out_disk_bytes = e->tail_comp_size;

        uint32_t tail_skip = (mip_skip > e->tail_start_mip) ? (mip_skip - e->tail_start_mip) : 0u;
        if (tail_skip > 0u) {
            uint64_t skip_bytes64 = hd_dds_chain_bytes(&info, e->tail_start_mip, tail_skip);
            if (skip_bytes64 >= e->tail_raw_size) {
                free(tail_raw);
                return 0;
            }
            uint32_t skip_bytes = (uint32_t)skip_bytes64;
            uint32_t keep = e->tail_raw_size - skip_bytes;
            memmove(tail_raw, tail_raw + skip_bytes, keep);
            *out_buf   = tail_raw;
            *out_bytes = keep;
        } else {
            *out_buf   = tail_raw;
            *out_bytes = e->tail_raw_size;
        }
        return 1;
    }

    /* Full path (0 <= mip_skip < tail_start_mip): read [MipTop..MipTail] in one contiguous pread. */
    if (e->top_raw_size > HD_PAK_MAX_PAYLOAD || e->top_comp_size > HD_PAK_MAX_PAYLOAD ||
        e->tail_offset < e->top_offset)
        return 0;

    uint64_t full_raw64 = (uint64_t)e->top_raw_size + (uint64_t)e->tail_raw_size;
    uint64_t end_off    = e->tail_offset + (uint64_t)e->tail_comp_size;
    if (end_off < e->tail_offset || full_raw64 == 0u || full_raw64 > HD_PAK_MAX_PAYLOAD)
        return 0;
    uint64_t span64 = end_off - e->top_offset;
    if (span64 == 0u || span64 > HD_PAK_MAX_PAYLOAD)
        return 0;

    uint32_t full_raw_size = (uint32_t)full_raw64;
    uint32_t span          = (uint32_t)span64;
    uint32_t tail_rel      = (uint32_t)(e->tail_offset - e->top_offset);
    uint32_t top_need      = (e->flags & HD_PAK_ENT_FLAG_TOP_LZ4) ? e->top_comp_size : e->top_raw_size;
    uint32_t tail_need     = (e->flags & HD_PAK_ENT_FLAG_TAIL_LZ4) ? e->tail_comp_size : e->tail_raw_size;
    if (top_need > span || tail_rel > span || tail_need > (span - tail_rel))
        return 0;

    uint8_t *io_buf = (uint8_t *)malloc(span);
    uint8_t *raw    = (uint8_t *)malloc(full_raw_size);
    if (!io_buf || !raw) {
        free(io_buf);
        free(raw);
        return 0;
    }

    int ok = sm5_io_pread_exact(hf, e->top_offset, io_buf, span);
    if (ok) {
        if (e->flags & HD_PAK_ENT_FLAG_TOP_LZ4) {
            int dec = sm5_lz4_decompress_safe(io_buf, (int)e->top_comp_size, raw, (int)e->top_raw_size);
            if (dec != (int)e->top_raw_size)
                ok = 0;
        } else {
            memcpy(raw, io_buf, e->top_raw_size);
        }
    }
    if (ok) {
        const uint8_t *tptr = io_buf + tail_rel;
        if (e->flags & HD_PAK_ENT_FLAG_TAIL_LZ4) {
            int dec = sm5_lz4_decompress_safe(tptr, (int)e->tail_comp_size,
                                              raw + e->top_raw_size, (int)e->tail_raw_size);
            if (dec != (int)e->tail_raw_size)
                ok = 0;
        } else {
            memcpy(raw + e->top_raw_size, tptr, e->tail_raw_size);
        }
    }
    free(io_buf);

    if (!ok) {
        free(raw);
        return 0;
    }

    if (out_disk_bytes)
        *out_disk_bytes = e->top_comp_size + e->tail_comp_size;

    if (mip_skip > 0u) {
        uint64_t skip_bytes64 = hd_dds_chain_bytes(&info, 0u, mip_skip);
        if (skip_bytes64 >= full_raw_size) {
            free(raw);
            return 0;
        }
        uint32_t skip_bytes = (uint32_t)skip_bytes64;
        uint32_t keep = full_raw_size - skip_bytes;
        memmove(raw, raw + skip_bytes, keep);
        *out_buf   = raw;
        *out_bytes = keep;
    } else {
        *out_buf   = raw;
        *out_bytes = full_raw_size;
    }
    return 1;
}
