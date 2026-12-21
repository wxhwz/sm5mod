/* ============================================================================
 * d3d_screenshot.c - Zero-Idle-Cost D3D9 BackBuffer Async BMP Screenshot (S1)
 *
 * Uses COM vtable calls on IDirect3DDevice9* only -> ZERO static d3d9.dll IAT.
 * ============================================================================ */
#ifndef COBJMACROS
#define COBJMACROS
#endif

#include "d3d_screenshot.h"
#include "d3d_ex.h"
#include "platform/win_input.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_offsets.h"
#include <d3d9.h>
#include <stdio.h>
#include <string.h>

typedef struct shot_job_s {
    uint8_t  *raw;    /* tightly packed top-down rows (w * bpp) */
    int       w;
    int       h;
    D3DFORMAT fmt;
    int       bpp;    /* 4 or 2 */
    DWORD     cap_ms;
} shot_job_t;

/* ---- Parameters ---- */
static struct {
    int      enable;
    uint32_t hotkey_vk;
    int      printscreen;
    int      include_overlay;
} g_shot_cfg = { 1, VK_F12, 1, 0 };

static const sm5_param_t k_shot_params[] = {
    { "Screenshot", "Enable", "SM5RES_SHOT", "Enable Built-in Screenshot",
      "Capture D3D9 backbuffer to Screenshots\\SM5_*.bmp asynchronously",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_shot_cfg.enable,
      0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Screenshot", "HotkeyVK", "SM5RES_SHOT_KEY", "Screenshot Hotkey (VK)",
      "Virtual-key code for screenshot, optional (mods<<16)|vk (default 123 = F12; 0 disables)",
      SM5_PARAM_HOTKEY, SM5_APPLY_LIVE, SM5_PF_NONE, &g_shot_cfg.hotkey_vk,
      0, VK_F12, 0, 0x0007FFFF, 1, NULL, NULL, 0, "Screenshot.Enable", NULL, NULL },
    { "Screenshot", "PrintScreen", "SM5RES_SHOT_PRTSCR", "Also Capture on PrintScreen",
      "Passively save BMP on PrintScreen key-up without blocking Windows Snipping Tool",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_shot_cfg.printscreen,
      0, 1, 0, 1, 1, NULL, NULL, 0, "Screenshot.Enable", NULL, NULL },
    { "Screenshot", "IncludeOverlay", "SM5MOD_SHOT_OVERLAY", "Include Mod Menu Overlay",
      "0 (default) captures clean game frame before overlay; 1 includes mod menu",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_shot_cfg.include_overlay,
      0, 0, 0, 1, 1, NULL, NULL, 0, "Screenshot.Enable", NULL, NULL },
};

static volatile LONG g_shot_writing     = 0;
static DWORD         g_shot_last_tick   = 0u;
static int           g_shot_fail_logged = 0;

void d3d_screenshot_register_params(void)
{
    sm5_param_register_list(k_shot_params, SM5_ARRAY_LEN(k_shot_params));
}

int d3d_screenshot_is_enabled(void)       { return g_shot_cfg.enable != 0; }
int d3d_screenshot_include_overlay(void)  { return g_shot_cfg.include_overlay != 0; }

static void request_screenshot(void)
{
    DWORD now = GetTickCount();
    if (now - g_shot_last_tick < 200u)
        return;
    g_shot_last_tick = now;
    d3d_ex_request_present_work(D3D_PRESENT_WORK_SHOT);
}

void d3d_screenshot_on_wndmsg(UINT msg, WPARAM wp, LPARAM lp)
{
    uint32_t packed, want_vk, want_mods;

    if (!g_shot_cfg.enable || !d3d_ex_is_present_hooked())
        return;

    packed    = __atomic_load_n(&g_shot_cfg.hotkey_vk, __ATOMIC_RELAXED);
    want_vk   = packed & 0xFFFFu;
    want_mods = (packed >> 16) & 0x7u;

    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) &&
        want_vk != 0u && want_vk != VK_SNAPSHOT &&
        (uint32_t)(wp & 0xFFFFu) == want_vk && (lp & 0x40000000u) == 0u) {
        uint32_t mods = 0u;
        if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) mods |= WIN_MOD_CTRL;
        if ((GetKeyState(VK_MENU)    & 0x8000) != 0) mods |= WIN_MOD_ALT;
        if ((GetKeyState(VK_SHIFT)   & 0x8000) != 0) mods |= WIN_MOD_SHIFT;
        if (mods == want_mods)
            request_screenshot();
    } else if ((msg == WM_KEYUP || msg == WM_SYSKEYUP) && wp == VK_SNAPSHOT) {
        if (g_shot_cfg.printscreen) {
            request_screenshot();
        } else if (want_vk == VK_SNAPSHOT) {
            uint32_t mods = 0u;
            if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) mods |= WIN_MOD_CTRL;
            if ((GetKeyState(VK_MENU)    & 0x8000) != 0) mods |= WIN_MOD_ALT;
            if ((GetKeyState(VK_SHIFT)   & 0x8000) != 0) mods |= WIN_MOD_SHIFT;
            if (mods == want_mods)
                request_screenshot();
        }
    }
}

static int format_bpp(D3DFORMAT fmt)
{
    switch (fmt) {
    case D3DFMT_X8R8G8B8:
    case D3DFMT_A8R8G8B8:
    case D3DFMT_A2R10G10B10:
    case D3DFMT_A2B10G10R10:
        return 4;
    case D3DFMT_R5G6B5:
    case D3DFMT_X1R5G5B5:
    case D3DFMT_A1R5G5B5:
        return 2;
    default:
        return 0;
    }
}

static HANDLE open_screenshot_file(WCHAR *out_path, int cap)
{
    SYSTEMTIME st;
    WCHAR exe_path[MAX_PATH];
    WCHAR dir[MAX_PATH + 32];
    WCHAR *slash;
    HANDLE fh;

    GetLocalTime(&st);
    out_path[0] = 0;

    if (GetModuleFileNameW(NULL, exe_path, MAX_PATH) > 0) {
        slash = wcsrchr(exe_path, L'\\');
        if (slash) *slash = 0;
        _snwprintf(dir, SM5_ARRAY_LEN(dir), L"%ls\\Screenshots", exe_path);
        dir[SM5_ARRAY_LEN(dir) - 1] = 0;
        CreateDirectoryW(dir, NULL);
        _snwprintf(out_path, (size_t)cap,
                   L"%ls\\SM5_%04u%02u%02u_%02u%02u%02u_%03u.bmp",
                   dir, st.wYear, st.wMonth, st.wDay,
                   st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        out_path[cap - 1] = 0;
        fh = CreateFileW(out_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, NULL);
        if (fh != INVALID_HANDLE_VALUE)
            return fh;
    }

    if (GetTempPathW(MAX_PATH, dir) > 0) {
        _snwprintf(out_path, (size_t)cap,
                   L"%lsSM5_%04u%02u%02u_%02u%02u%02u_%03u.bmp",
                   dir, st.wYear, st.wMonth, st.wDay,
                   st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        out_path[cap - 1] = 0;
        fh = CreateFileW(out_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, NULL);
        if (fh != INVALID_HANDLE_VALUE)
            return fh;
    }
    return INVALID_HANDLE_VALUE;
}

static void convert_row_to_bgr24(const uint8_t *src, uint8_t *dst, int w, D3DFORMAT fmt)
{
    int x;
    if (fmt == D3DFMT_X8R8G8B8 || fmt == D3DFMT_A8R8G8B8) {
        for (x = 0; x < w; x++) {
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
            src += 4;
            dst += 3;
        }
    } else if (fmt == D3DFMT_A2R10G10B10) {
        const uint32_t *s32 = (const uint32_t *)src;
        for (x = 0; x < w; x++) {
            uint32_t p = s32[x];
            dst[0] = (uint8_t)((p & 0x3FFu) >> 2);
            dst[1] = (uint8_t)(((p >> 10) & 0x3FFu) >> 2);
            dst[2] = (uint8_t)(((p >> 20) & 0x3FFu) >> 2);
            dst += 3;
        }
    } else if (fmt == D3DFMT_A2B10G10R10) {
        const uint32_t *s32 = (const uint32_t *)src;
        for (x = 0; x < w; x++) {
            uint32_t p = s32[x];
            dst[2] = (uint8_t)((p & 0x3FFu) >> 2);
            dst[1] = (uint8_t)(((p >> 10) & 0x3FFu) >> 2);
            dst[0] = (uint8_t)(((p >> 20) & 0x3FFu) >> 2);
            dst += 3;
        }
    } else if (fmt == D3DFMT_R5G6B5) {
        const uint16_t *s16 = (const uint16_t *)src;
        for (x = 0; x < w; x++) {
            uint16_t p = s16[x];
            unsigned b = (p & 0x1Fu);
            unsigned g = (p >> 5) & 0x3Fu;
            unsigned r = (p >> 11) & 0x1Fu;
            dst[0] = (uint8_t)((b << 3) | (b >> 2));
            dst[1] = (uint8_t)((g << 2) | (g >> 4));
            dst[2] = (uint8_t)((r << 3) | (r >> 2));
            dst += 3;
        }
    } else {
        const uint16_t *s16 = (const uint16_t *)src;
        for (x = 0; x < w; x++) {
            uint16_t p = s16[x];
            unsigned b = (p & 0x1Fu);
            unsigned g = (p >> 5) & 0x1Fu;
            unsigned r = (p >> 10) & 0x1Fu;
            dst[0] = (uint8_t)((b << 3) | (b >> 2));
            dst[1] = (uint8_t)((g << 3) | (g >> 2));
            dst[2] = (uint8_t)((r << 3) | (r >> 2));
            dst += 3;
        }
    }
}

static void execute_shot_job(shot_job_t *job)
{
    DWORD t0 = GetTickCount();
    int w = job->w, h = job->h;
    DWORD stride24 = (DWORD)((w * 3 + 3) & ~3);
    DWORD img_bytes = stride24 * (DWORD)h;
    DWORD total_bytes = (DWORD)sizeof(BITMAPFILEHEADER) +
                        (DWORD)sizeof(BITMAPINFOHEADER) + img_bytes;
    uint8_t *bmp = NULL;
    WCHAR wpath[MAX_PATH + 64];
    char  apath[MAX_PATH + 64];
    HANDLE fh = INVALID_HANDLE_VALUE;
    DWORD written = 0;
    int y;

    bmp = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, total_bytes);
    if (!bmp) {
        SM5_LOGW("shot", "BMP alloc failed (%lu bytes)", (unsigned long)total_bytes);
        goto cleanup;
    }

    {
        BITMAPFILEHEADER *bfh = (BITMAPFILEHEADER *)bmp;
        BITMAPINFOHEADER *bih = (BITMAPINFOHEADER *)(bmp + sizeof(BITMAPFILEHEADER));
        uint8_t *dst_base = bmp + sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
        size_t src_stride = (size_t)w * (size_t)job->bpp;

        memset(bfh, 0, sizeof(*bfh));
        bfh->bfType    = 0x4D42;
        bfh->bfSize    = total_bytes;
        bfh->bfOffBits = (DWORD)(sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER));

        memset(bih, 0, sizeof(*bih));
        bih->biSize        = sizeof(BITMAPINFOHEADER);
        bih->biWidth       = w;
        bih->biHeight      = h;
        bih->biPlanes      = 1;
        bih->biBitCount    = 24;
        bih->biCompression = BI_RGB;
        bih->biSizeImage   = img_bytes;

        for (y = 0; y < h; y++) {
            const uint8_t *src_row = job->raw + (size_t)(h - 1 - y) * src_stride;
            uint8_t *dst_row = dst_base + (size_t)y * (size_t)stride24;
            convert_row_to_bgr24(src_row, dst_row, w, job->fmt);
            if (stride24 > (DWORD)(w * 3))
                memset(dst_row + w * 3, 0, stride24 - (DWORD)(w * 3));
        }
    }

    fh = open_screenshot_file(wpath, (int)SM5_ARRAY_LEN(wpath));
    if (fh == INVALID_HANDLE_VALUE) {
        SM5_LOGW("shot", "CreateFileW failed err=%lu", (unsigned long)GetLastError());
        goto cleanup;
    }
    if (!WriteFile(fh, bmp, total_bytes, &written, NULL) || written != total_bytes) {
        SM5_LOGW("shot", "WriteFile failed err=%lu (%lu/%lu)",
                 (unsigned long)GetLastError(), (unsigned long)written, (unsigned long)total_bytes);
        CloseHandle(fh);
        goto cleanup;
    }
    CloseHandle(fh);

    apath[0] = '\0';
    WideCharToMultiByte(CP_UTF8, 0, wpath, -1, apath, (int)sizeof(apath), NULL, NULL);
    SM5_LOGI("shot", "Saved %dx%d fmt=%d (readback=%lums io=%lums) -> %s",
             w, h, (int)job->fmt,
             (unsigned long)job->cap_ms,
             (unsigned long)(GetTickCount() - t0), apath);

cleanup:
    if (bmp) HeapFree(GetProcessHeap(), 0, bmp);
    if (job->raw) HeapFree(GetProcessHeap(), 0, job->raw);
    HeapFree(GetProcessHeap(), 0, job);
    InterlockedExchange(&g_shot_writing, 0);
}

static DWORD WINAPI shot_writer_thread(LPVOID arg)
{
    execute_shot_job((shot_job_t *)arg);
    return 0;
}

void d3d_screenshot_capture(void *ksg_dev)
{
    IDirect3DDevice9  *d3ddev;
    IDirect3DSurface9 *bb  = NULL;
    IDirect3DSurface9 *rt  = NULL;
    IDirect3DSurface9 *sys = NULL;
    IDirect3DSurface9 *src;
    D3DSURFACE_DESC    desc;
    D3DLOCKED_RECT     lr;
    HRESULT            hr;
    DWORD              t0;
    int                bpp, y;
    size_t             row_bytes, total_raw;
    uint8_t           *raw = NULL;
    shot_job_t        *job = NULL;
    HANDLE             ht;

    if (!ksg_dev)
        return;
    if (*(const uint8_t *)((const uint8_t *)ksg_dev + SM5_OFF_DX9DEV_DEVLOST) != 0u)
        return;
    d3ddev = *(IDirect3DDevice9 * const *)((const uint8_t *)ksg_dev + SM5_OFF_DX9DEV_ID3DDEV);
    if (!sm5_is_user_ptr((uintptr_t)d3ddev))
        return;
    if (InterlockedCompareExchange(&g_shot_writing, 1, 0) != 0)
        return;

    t0 = GetTickCount();

    hr = IDirect3DDevice9_GetBackBuffer(d3ddev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    if (FAILED(hr) || !bb) {
        if (!g_shot_fail_logged++) SM5_LOGW("shot", "GetBackBuffer failed hr=%08X", (unsigned)hr);
        goto fail;
    }

    memset(&desc, 0, sizeof(desc));
    hr = IDirect3DSurface9_GetDesc(bb, &desc);
    if (FAILED(hr) || desc.Width == 0 || desc.Height == 0) {
        if (!g_shot_fail_logged++) SM5_LOGW("shot", "GetDesc failed hr=%08X", (unsigned)hr);
        goto fail;
    }

    bpp = format_bpp(desc.Format);
    if (bpp == 0) {
        if (!g_shot_fail_logged++) SM5_LOGW("shot", "Unsupported BackBuffer fmt=%d", (int)desc.Format);
        goto fail;
    }

    src = bb;
    if (desc.MultiSampleType != D3DMULTISAMPLE_NONE) {
        hr = IDirect3DDevice9_CreateRenderTarget(d3ddev, desc.Width, desc.Height,
                                                 desc.Format, D3DMULTISAMPLE_NONE,
                                                 0, FALSE, &rt, NULL);
        if (FAILED(hr) || !rt) {
            if (!g_shot_fail_logged++) SM5_LOGW("shot", "MSAA resolve CreateRT failed hr=%08X", (unsigned)hr);
            goto fail;
        }
        hr = IDirect3DDevice9_StretchRect(d3ddev, bb, NULL, rt, NULL, D3DTEXF_NONE);
        if (FAILED(hr)) {
            if (!g_shot_fail_logged++) SM5_LOGW("shot", "MSAA resolve StretchRect failed hr=%08X", (unsigned)hr);
            goto fail;
        }
        src = rt;
    }

    hr = IDirect3DDevice9_CreateOffscreenPlainSurface(d3ddev, desc.Width, desc.Height,
                                                      desc.Format, D3DPOOL_SYSTEMMEM,
                                                      &sys, NULL);
    if (FAILED(hr) || !sys) {
        if (!g_shot_fail_logged++) SM5_LOGW("shot", "CreateOffscreenPlainSurface failed hr=%08X", (unsigned)hr);
        goto fail;
    }

    hr = IDirect3DDevice9_GetRenderTargetData(d3ddev, src, sys);
    if (FAILED(hr)) {
        if (!g_shot_fail_logged++)
            SM5_LOGW("shot", "GetRenderTargetData failed hr=%08X (ms=%d fmt=%d)",
                     (unsigned)hr, (int)desc.MultiSampleType, (int)desc.Format);
        goto fail;
    }

    hr = IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY);
    if (FAILED(hr) || !lr.pBits) {
        if (!g_shot_fail_logged++) SM5_LOGW("shot", "LockRect failed hr=%08X", (unsigned)hr);
        goto fail;
    }

    row_bytes = (size_t)desc.Width * (size_t)bpp;
    total_raw = row_bytes * (size_t)desc.Height;
    raw = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, total_raw);
    if (raw) {
        const uint8_t *s = (const uint8_t *)lr.pBits;
        uint8_t *d = raw;
        if ((size_t)lr.Pitch == row_bytes) {
            memcpy(d, s, total_raw);
        } else {
            for (y = 0; y < (int)desc.Height; y++) {
                memcpy(d, s, row_bytes);
                s += lr.Pitch;
                d += row_bytes;
            }
        }
    }
    IDirect3DSurface9_UnlockRect(sys);

    IDirect3DSurface9_Release(sys); sys = NULL;
    if (rt) { IDirect3DSurface9_Release(rt); rt = NULL; }
    IDirect3DSurface9_Release(bb);  bb  = NULL;

    if (!raw) {
        SM5_LOGW("shot", "Raw pixel alloc failed (%lu bytes)", (unsigned long)total_raw);
        InterlockedExchange(&g_shot_writing, 0);
        return;
    }

    job = (shot_job_t *)HeapAlloc(GetProcessHeap(), 0, sizeof(shot_job_t));
    if (!job) {
        HeapFree(GetProcessHeap(), 0, raw);
        InterlockedExchange(&g_shot_writing, 0);
        return;
    }
    job->raw    = raw;
    job->w      = (int)desc.Width;
    job->h      = (int)desc.Height;
    job->fmt    = desc.Format;
    job->bpp    = bpp;
    job->cap_ms = GetTickCount() - t0;

    ht = CreateThread(NULL, 0, shot_writer_thread, job, 0, NULL);
    if (ht)
        CloseHandle(ht);
    else
        execute_shot_job(job);
    return;

fail:
    if (sys) IDirect3DSurface9_Release(sys);
    if (rt)  IDirect3DSurface9_Release(rt);
    if (bb)  IDirect3DSurface9_Release(bb);
    InterlockedExchange(&g_shot_writing, 0);
}
