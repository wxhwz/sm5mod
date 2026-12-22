/* ============================================================================
 * ui_resolution.c - Unbound Resolution Enumeration, Zero-Flash Options Commit
 *                   & Multi-Language Savedata Resolution Persistence (L2)
 *
 * Static IAT impact: ZERO (d3d9.dll & shell32.dll resolved lazily).
 * ============================================================================ */
#ifndef COBJMACROS
#define COBJMACROS
#endif

#include "ui_resolution.h"
#include "ui_hud_layout.h"
#include "platform/win_window.h"
#include "platform/win_ime.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"
#include "sm5_exe_detect.h"
#include "sm5_io.h"
#include <d3d9.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SM5_MAX_MODES   256
#define SM5_MODE_FMT    D3DFMT_X8R8G8B8
#define SM5_SAFE_INDEX  9     /* Factory 1920x1080 save compatibility index */
#define SM5_NAME_SLOTS  11
#define CFG_FILE_NAME   "sm5resmod.cfg"
#define CFG_FILE_NAME_W L"sm5resmod.cfg"

#ifndef CSIDL_PERSONAL
#define CSIDL_PERSONAL  0x0005
#endif
#ifndef SHGFP_TYPE_CURRENT
#define SHGFP_TYPE_CURRENT 0
#endif

typedef struct sm5_mode_s {
    int  w;
    int  h;
    char name[16];
} sm5_mode_t;

typedef struct sm5_mode_list_s {
    sm5_mode_t  mode[SM5_MAX_MODES];
    int         count;
    int         desktop_w;
    int         desktop_h;
    int         sm_w;
    int         sm_h;
    int         raw_count;
    int         fallback;
    const char *reason;
} sm5_mode_list_t;

typedef struct sm5_aspect_s {
    int num;
    int den;
    const char *tag;
} sm5_aspect_t;

static const sm5_aspect_t k_test_aspects[] = {
    { 21,  9, "21:9 " },
    { 32,  9, "32:9 " },
    { 16, 10, "16:10" },
    {  4,  3, "4:3  " },
    {  3,  2, "3:2  " },
};

static const int k_factory_w[11]  = { 640, 800, 1024, 1280, 1280, 1280, 1280, 1600, 1600, 1920, 1920 };
static const int k_factory_h[11]  = { 360, 450,  576,  720,  720,  720,  720,  900,  900, 1080, 1080 };
static const int k_factory_dh[11] = { 480, 600,  768,  720,  768,  960, 1024,  900, 1200, 1080, 1200 };

static const uint8_t k_exp_getter[6] = { 0x8B, 0x80, 0xD0, 0x00, 0x00, 0x00 };
static const uint8_t k_exp_build[7]  = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8, 0x51 };
static const uint8_t k_exp_cycle[8]  = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8, 0x81, 0xEC };
static const uint8_t k_exp_t53[5]    = { 0x83, 0xEC, 0x1C, 0x56, 0xE8 };
static const uint8_t k_exp_commit[5] = { 0x80, 0x7C, 0x24, 0x13, 0x00 };

/* ---- Parameters ---- */
static struct {
    int min_pixels;
    int max_pixels;
    int ratio_lock;
    int test_aspects;
} g_res_cfg = { 640 * 360, 0, 1, 1 };

static const sm5_param_t k_res_params[] = {
    { "Display", "MinPixels", "SM5RES_MINPIXELS", "Minimum Mode Pixels",
      "Filter out display modes with fewer than W*H pixels (default 640*360)",
      SM5_PARAM_INT, SM5_APPLY_RESTART, SM5_PF_ADVANCED, &g_res_cfg.min_pixels,
      0, 640 * 360, 0, 33177600, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Display", "MaxPixels", "SM5RES_MAXPIXELS", "Maximum Mode Pixels",
      "0 = desktop native W*H; >0 caps enumerated resolutions",
      SM5_PARAM_INT, SM5_APPLY_RESTART, SM5_PF_ADVANCED, &g_res_cfg.max_pixels,
      0, 0, 0, 33177600, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Display", "RatioLock", "SM5RES_RATIO", "Match Desktop Aspect Ratio",
      "1 = only list adapter modes matching desktop aspect ratio; 0 = list all",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_res_cfg.ratio_lock,
      0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Display", "TestAspects", "SM5RES_TEST", "Synthetic Non-16:9 Window Modes",
      "Append windowed 21:9, 32:9, 16:10, 4:3, 3:2 test modes to options list",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_ADVANCED, &g_res_cfg.test_aspects,
      0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
};

/* ---- Runtime state ---- */
static sm5_mode_list_t g_list;
static int             g_ready        = 0;
static int             g_ready_tried  = 0;
static int             g_applied      = 0;
static int             g_pending      = 0;
static char            g_name[16];
static int             g_cfg_windowed = -1;
static int             g_ts_synced    = 0;
static int             g_commit_depth = 0;

static volatile int    g_fast_ready   = 0;
static int             g_cur_w        = 1280;
static int             g_cur_h        = 720;

static void           *g_tramp_build   = NULL;
static uintptr_t       g_commit_yes_va = 0u;
static uintptr_t       g_commit_no_va  = 0u;

void ui_res_register_params(void)
{
    sm5_param_register_list(k_res_params, SM5_ARRAY_LEN(k_res_params));
}

int ui_res_is_ready(void)
{
    return g_ready;
}

void ui_res_get_applied_size(int *out_w, int *out_h)
{
    if (out_w) *out_w = g_cur_w;
    if (out_h) *out_h = g_cur_h;
}

static char *table_set(void)
{
    typedef void *(__cdecl *pfn_ts_get_t)(void);
    if (!g_va.ui.fn_tableset_get)
        return NULL;
    return (char *)((pfn_ts_get_t)g_va.ui.fn_tableset_get)();
}

/* ---- Lazy Win32 / D3D9 helpers (zero static IAT on d3d9/shell32) ---- */
static IDirect3D9 *lazy_direct3d_create9(UINT sdk_ver)
{
    typedef IDirect3D9 *(WINAPI *pfn_create9_t)(UINT);
    HMODULE hm = GetModuleHandleA("d3d9.dll");
    pfn_create9_t fn;
    if (!hm)
        hm = LoadLibraryA("d3d9.dll");
    if (!hm)
        return NULL;
    fn = (pfn_create9_t)(void *)GetProcAddress(hm, "Direct3DCreate9");
    return fn ? fn(sdk_ver) : NULL;
}

static int lazy_get_personal_dir_w(wchar_t *out, size_t cap)
{
    typedef HRESULT (WINAPI *pfn_shgetfolder_w_t)(HWND, int, HANDLE, DWORD, LPWSTR);
    HMODULE hm;
    pfn_shgetfolder_w_t fn;
    wchar_t tmp[MAX_PATH];

    if (!out || cap == 0u)
        return 0;
    out[0] = L'\0';
    hm = GetModuleHandleA("shell32.dll");
    if (!hm)
        hm = LoadLibraryA("shell32.dll");
    if (!hm)
        return 0;
    fn = (pfn_shgetfolder_w_t)(void *)GetProcAddress(hm, "SHGetFolderPathW");
    if (!fn)
        return 0;
    if (fn(NULL, CSIDL_PERSONAL, NULL, SHGFP_TYPE_CURRENT, tmp) != S_OK)
        return 0;
    lstrcpynW(out, tmp, (int)cap);
    return out[0] != L'\0';
}

/* ---- Mode enumeration ---- */
static int physical_desktop_size(IDirect3D9 *d3d, int *w, int *h, const char **src)
{
    D3DDISPLAYMODE dm;
    DEVMODEA dev;

    if (d3d && IDirect3D9_GetAdapterDisplayMode(d3d, 0, &dm) == D3D_OK &&
        dm.Width > 0 && dm.Height > 0) {
        *w = (int)dm.Width;
        *h = (int)dm.Height;
        *src = "GetAdapterDisplayMode";
        return 1;
    }
    memset(&dev, 0, sizeof(dev));
    dev.dmSize = sizeof(dev);
    if (EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dev) &&
        dev.dmPelsWidth > 0 && dev.dmPelsHeight > 0) {
        *w = (int)dev.dmPelsWidth;
        *h = (int)dev.dmPelsHeight;
        *src = "EnumDisplaySettings";
        return 1;
    }
    *w = GetSystemMetrics(SM_CXSCREEN);
    *h = GetSystemMetrics(SM_CYSCREEN);
    *src = "GetSystemMetrics";
    return *w > 0 && *h > 0;
}

static int build_mode_list(sm5_mode_list_t *out, IDirect3D9 *d3d)
{
    int kept_w[SM5_MAX_MODES], kept_h[SM5_MAX_MODES];
    int kept = 0, i, j, n, dw = 0, dh = 0;
    int min_px = g_res_cfg.min_pixels;
    int max_px = g_res_cfg.max_pixels;
    int ratio_lock = g_res_cfg.ratio_lock;
    const char *src = "none";

    memset(out, 0, sizeof(*out));
    out->sm_w = GetSystemMetrics(SM_CXSCREEN);
    out->sm_h = GetSystemMetrics(SM_CYSCREEN);

    if (!d3d) {
        out->reason = "no IDirect3D9";
        return 0;
    }
    if (!physical_desktop_size(d3d, &dw, &dh, &src) || dw <= 0 || dh <= 0) {
        out->reason = "no desktop size available";
        return 0;
    }
    out->desktop_w = dw;
    out->desktop_h = dh;

    if (min_px <= 0) min_px = 640 * 360;
    if (max_px <= 0) max_px = dw * dh;

    SM5_LOGI("display", "Desktop=%dx%d (%s) GetSystemMetrics=%dx%d ratioLock=%d",
             dw, dh, src, out->sm_w, out->sm_h, ratio_lock);

    n = (int)IDirect3D9_GetAdapterModeCount(d3d, 0, SM5_MODE_FMT);
    out->raw_count = n;
    if (n <= 0) {
        out->reason = "GetAdapterModeCount returned 0";
        return 0;
    }

    for (i = 0; i < n; i++) {
        D3DDISPLAYMODE dm;
        int take = 1;
        if (IDirect3D9_EnumAdapterModes(d3d, 0, SM5_MODE_FMT, (UINT)i, &dm) != D3D_OK)
            continue;
        if ((int)dm.Width > dw || (int)dm.Height > dh)
            take = 0;
        else if (ratio_lock &&
                 (uint64_t)dm.Width * (uint64_t)dh != (uint64_t)dm.Height * (uint64_t)dw)
            take = 0;
        else if ((uint64_t)dm.Width * (uint64_t)dm.Height < (uint64_t)min_px)
            take = 0;
        else if ((uint64_t)dm.Width * (uint64_t)dm.Height > (uint64_t)max_px)
            take = 0;

        if (take) {
            for (j = 0; j < kept; j++) {
                if (kept_w[j] == (int)dm.Width && kept_h[j] == (int)dm.Height) {
                    take = 0;
                    break;
                }
            }
            if (take && kept < SM5_MAX_MODES) {
                kept_w[kept] = (int)dm.Width;
                kept_h[kept] = (int)dm.Height;
                kept++;
            }
        }
    }

    for (i = 1; i < kept; i++) {
        int tw = kept_w[i], th = kept_h[i], k = i - 1;
        while (k >= 0 && ((int64_t)kept_w[k] * kept_h[k] > (int64_t)tw * th ||
                          ((int64_t)kept_w[k] * kept_h[k] == (int64_t)tw * th && kept_w[k] > tw))) {
            kept_w[k + 1] = kept_w[k];
            kept_h[k + 1] = kept_h[k];
            k--;
        }
        kept_w[k + 1] = tw;
        kept_h[k + 1] = th;
    }

    out->count = kept;
    for (i = 0; i < kept; i++) {
        out->mode[i].w = kept_w[i];
        out->mode[i].h = kept_h[i];
    }

    if (out->count == 0) {
        out->count     = 1;
        out->mode[0].w = dw;
        out->mode[0].h = dh;
        out->fallback  = 1;
        out->reason    = "no mode passed filter; using desktop native";
    }

    for (i = 0; i < out->count; i++)
        _snprintf(out->mode[i].name, sizeof(out->mode[i].name),
                  "%dx%d", out->mode[i].w, out->mode[i].h);

    return 1;
}

static int append_aspect_modes(sm5_mode_list_t *out, int base_h)
{
    int i, j, added = 0;
    int cap_w = out->desktop_w;

    if (base_h <= 0) base_h = 1080;
    if (cap_w <= 0) cap_w = base_h * 16 / 9;

    for (i = 0; i < (int)SM5_ARRAY_LEN(k_test_aspects); i++) {
        int a = k_test_aspects[i].num;
        int b = k_test_aspects[i].den;
        int w = (int)(((int64_t)base_h * a + b / 2) / b);
        int h = base_h;

        if (w > cap_w) {
            w = cap_w;
            h = (int)(((int64_t)w * b + a / 2) / a);
        }
        w &= ~1;
        h &= ~1;
        if (w <= 0 || h <= 0 || out->count >= SM5_MAX_MODES)
            continue;

        for (j = 0; j < out->count; j++) {
            if (out->mode[j].w == w && out->mode[j].h == h)
                break;
        }
        if (j < out->count)
            continue;

        out->mode[out->count].w = w;
        out->mode[out->count].h = h;
        _snprintf(out->mode[out->count].name, sizeof(out->mode[0].name),
                  "%dx%d", w & 0xFFFF, h & 0xFFFF);
        out->count++;
        added++;
    }

    for (i = 1; i < out->count; i++) {
        sm5_mode_t t = out->mode[i];
        int k = i - 1;
        while (k >= 0 && ((int64_t)out->mode[k].w * out->mode[k].h > (int64_t)t.w * t.h ||
                          ((int64_t)out->mode[k].w * out->mode[k].h == (int64_t)t.w * t.h &&
                           out->mode[k].w > t.w))) {
            out->mode[k + 1] = out->mode[k];
            k--;
        }
        out->mode[k + 1] = t;
    }
    return added;
}

static int index_for_size(const sm5_mode_list_t *list, int w, int h)
{
    int i;
    for (i = 0; i < list->count; i++) {
        if (list->mode[i].w == w && list->mode[i].h == h)
            return i;
    }
    return -1;
}

/* ---- Legacy sm5resmod.cfg persistence in language-specific Savedata dir ---- */
static void build_cfg_path_w(wchar_t *out, size_t cap)
{
    wchar_t docs[MAX_PATH];
    wchar_t rel_w[MAX_PATH];
    const sm5_exe_info_t *exe = sm5_exe_get_info();
    const char *rel_dir = (exe && exe->profile && exe->profile->savedata_rel_dir)
                        ? exe->profile->savedata_rel_dir
                        : "KOEI\\Shin Sangokumusou 5\\Savedata";

    if (!out || cap == 0u)
        return;
    out[0] = L'\0';
    if (!lazy_get_personal_dir_w(docs, SM5_ARRAY_LEN(docs)))
        return;
    if (MultiByteToWideChar(CP_UTF8, 0, rel_dir, -1, rel_w, (int)SM5_ARRAY_LEN(rel_w)) <= 0)
        return;
    _snwprintf(out, cap, L"%ls\\%ls\\%ls", docs, rel_w, CFG_FILE_NAME_W);
    out[cap - 1u] = L'\0';
}

static void cfg_read(int *w, int *h, int *windowed, int *borderless)
{
    wchar_t path[2 * MAX_PATH + 32];
    char buf[256];
    HANDLE fh;
    DWORD got = 0;
    char *p;

    *w = *h = 0;
    *windowed   = -1;
    *borderless = -1;
    build_cfg_path_w(path, SM5_ARRAY_LEN(path));
    if (!path[0]) return;

    fh = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                     FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh == INVALID_HANDLE_VALUE) {
        SM5_LOGI("display", "No saved %s -> defaulting to desktop native", CFG_FILE_NAME);
        return;
    }
    ReadFile(fh, buf, (DWORD)sizeof(buf) - 1u, &got, NULL);
    CloseHandle(fh);
    buf[got] = '\0';

    p = strchr(buf, 'x');
    if (p) {
        *w = atoi(buf);
        *h = atoi(p + 1);
    }
    p = strstr(buf, "windowed=");
    if (p) *windowed = atoi(p + 9);
    p = strstr(buf, "borderless=");
    if (p) *borderless = atoi(p + 11);
    SM5_LOGI("display", "Loaded %s: %dx%d windowed=%d (legacy borderless=%d ignored; sm5mod.ini is authoritative)",
             CFG_FILE_NAME, *w, *h, *windowed, *borderless);
}

static void cfg_write(void)
{
    wchar_t path[2 * MAX_PATH + 32];
    char buf[128];
    int len, win, bl;

    if (!g_ready) return;
    build_cfg_path_w(path, SM5_ARRAY_LEN(path));
    if (!path[0]) return;
    {
        char *ts = table_set();
        win = ts ? (*(int *)(ts + SM5_OFF_TS_WINDOWED) != 0) : 0;
    }
    bl = win_get_borderless();
    len = _snprintf(buf, sizeof(buf), "%dx%d\nwindowed=%d\nborderless=%d\n",
                    g_list.mode[g_applied].w, g_list.mode[g_applied].h, win, bl);
    if (len <= 0 || !sm5_io_write_atomic_w(path, buf, (uint32_t)len)) {
        SM5_LOGW("display", "Cannot atomically write %s err=%lu", CFG_FILE_NAME, (unsigned long)GetLastError());
        return;
    }
    SM5_LOGI("display", "Saved %s: %dx%d windowed=%d borderless=%d",
             CFG_FILE_NAME, g_list.mode[g_applied].w, g_list.mode[g_applied].h, win, bl);
}

void ui_res_sync_windowed_setting(int windowed)
{
    char *ts = table_set();
    int val = windowed ? 1 : 0;
    if (ts)
        *(int *)(ts + SM5_OFF_TS_WINDOWED) = val;
    g_cfg_windowed = val;
    cfg_write();
}

/* ---- Mode name table & scale sync ---- */
static void set_pending_name(void)
{
    if (!g_ready || g_list.count <= 0) return;
    _snprintf(g_name, sizeof(g_name), "%dx%d",
              g_list.mode[g_pending].w, g_list.mode[g_pending].h);
    g_name[sizeof(g_name) - 1] = '\0';
}

static void install_name_table(void)
{
    DWORD old;
    uint32_t *slot;
    int i;

    if (!g_va.ui.dat_mode_name_table)
        return;
    slot = (uint32_t *)g_va.ui.dat_mode_name_table;
    if (!VirtualProtect(slot, SM5_NAME_SLOTS * sizeof(uint32_t), PAGE_READWRITE, &old)) {
        SM5_LOGW("display", "VirtualProtect failed on name table 0x%08X",
                 (unsigned)g_va.ui.dat_mode_name_table);
        return;
    }
    for (i = 0; i < SM5_NAME_SLOTS; i++)
        slot[i] = (uint32_t)(uintptr_t)g_name;
    VirtualProtect(slot, SM5_NAME_SLOTS * sizeof(uint32_t), old, &old);
}

static void sync_table_set(void)
{
    char *ts;
    if (g_ts_synced || !g_ready) return;
    ts = table_set();
    if (!ts) return;
    *(int *)(ts + SM5_OFF_TS_MODE_INDEX) = SM5_SAFE_INDEX;
    if (g_cfg_windowed >= 0)
        *(int *)(ts + SM5_OFF_TS_WINDOWED) = g_cfg_windowed;
    g_ts_synced = 1;
    __asm__ __volatile__("" ::: "memory");
    g_fast_ready = 1;
    SM5_LOGI("display", "TableSet synced: +0xD0=%d (compat), +0xD4=%d",
             *(int *)(ts + SM5_OFF_TS_MODE_INDEX), *(int *)(ts + SM5_OFF_TS_WINDOWED));
}

static void notify_resolution_change(void)
{
    int w, h;
    if (g_ready && g_applied >= 0 && g_applied < g_list.count) {
        w = g_list.mode[g_applied].w;
        h = g_list.mode[g_applied].h;
    } else {
        char *ts = table_set();
        int idx = ts ? *(int *)(ts + SM5_OFF_TS_MODE_INDEX) : 2;
        w = (unsigned)idx < 11u ? k_factory_w[idx] : 1024;
        h = (unsigned)idx < 11u ? k_factory_h[idx] : 576;
    }
    g_cur_w = w;
    g_cur_h = h;
    ui_hud_on_resolution_changed(w, h, g_ready);
}

static int ensure_ready(void)
{
    IDirect3D9 *d3d;
    int ok, cw = 0, ch = 0, cwin = -1, cbl = -1;

    if (g_ready) return 1;
    if (g_ready_tried) return 0;
    g_ready_tried = 1;

    /* Main-thread fallback for late/chained HWND upgrade & IME detach. */
    win_fixup_existing_window(0);
    if (g_va.platform.dat_global_state) {
        HWND hwnd = *(HWND *)(g_va.platform.dat_global_state + SM5_OFF_GS_HWND);
        if (hwnd && IsWindow(hwnd))
            win_ime_attach_window(hwnd, "ensure_ready");
    }

    d3d = lazy_direct3d_create9(D3D_SDK_VERSION);
    if (!d3d) {
        SM5_LOGW("display", "Direct3DCreate9 failed; staying factory");
        notify_resolution_change();
        return 0;
    }
    ok = build_mode_list(&g_list, d3d);
    IDirect3D9_Release(d3d);
    if (!ok) {
        SM5_LOGW("display", "Mode list build failed (%s); staying factory",
                 g_list.reason ? g_list.reason : "unknown");
        notify_resolution_change();
        return 0;
    }
    g_ready = 1;

    if (g_res_cfg.test_aspects) {
        int base_h = g_list.desktop_h < 1080 ? g_list.desktop_h : 1080;
        int nr = append_aspect_modes(&g_list, base_h);
        SM5_LOGI("display", "Appended %d synthetic non-16:9 test modes (base_h=%d)", nr, base_h);
    }

    cfg_read(&cw, &ch, &cwin, &cbl);
    (void)cbl; /* [Platform] Borderless in sm5mod.ini is the single source of truth */
    g_cfg_windowed = cwin;
    g_applied = index_for_size(&g_list, cw, ch);
    if (g_applied < 0) {
        g_applied = g_list.count - 1;
        SM5_LOGI("display", "Saved %dx%d not in list -> using %s",
                 cw, ch, g_list.mode[g_applied].name);
    }
    g_pending = g_applied;
    notify_resolution_change();
    set_pending_name();
    install_name_table();
    sync_table_set();

    SM5_LOGI("display", "Ready: %d mode(s), applied=%s (%dx%d)",
             g_list.count, g_list.mode[g_applied].name, g_cur_w, g_cur_h);
    return 1;
}

/* ---- H1/H2/H3 Getters (4-insn pure-integer fast path; leaf-safe ECX/EDX/XMM save on one-time cold path) ----
 * Original 0x60EF20/0x60EF90/0x60F000 are 119-caller pure-integer leaves (untouched XMM0..7).
 * Cold-path XMM preservation has zero hot-path cost and preserves leaf ABI across all language EXEs. */
static int __attribute__((regparm(1), noinline, used))
get_render_w_slow(void *tableset)
{
    int idx;
    if (ensure_ready()) { sync_table_set(); return g_cur_w; }
    idx = tableset ? *(int *)((char *)tableset + SM5_OFF_TS_MODE_INDEX) : 0;
    return (unsigned)idx < 11u ? k_factory_w[idx] : 1024;
}

static int __attribute__((regparm(1), noinline, used))
get_render_h_slow(void *tableset)
{
    int idx;
    if (ensure_ready()) { sync_table_set(); return g_cur_h; }
    idx = tableset ? *(int *)((char *)tableset + SM5_OFF_TS_MODE_INDEX) : 0;
    return (unsigned)idx < 11u ? k_factory_h[idx] : 576;
}

static int __attribute__((regparm(1), noinline, used))
get_display_h_slow(void *tableset)
{
    int idx;
    if (ensure_ready()) { sync_table_set(); return g_cur_h; }
    idx = tableset ? *(int *)((char *)tableset + SM5_OFF_TS_MODE_INDEX) : 0;
    return (unsigned)idx < 11u ? k_factory_dh[idx] : 768;
}

#define DEFINE_GETTER_THUNK(NAME, CUR_VAR, SLOW_FN)         \
static void __attribute__((naked)) NAME(void)               \
{                                                           \
    __asm__ __volatile__(                                   \
        "cmp  dword ptr [%P[ready]], 0\n\t"                 \
        "jz   1f\n\t"                                       \
        "mov  eax, dword ptr [%P[cur]]\n\t"                 \
        "ret\n\t"                                           \
        "1:\n\t"                                            \
        "push ecx\n\t"                                      \
        "push edx\n\t"                                      \
        SM5_ASM_SAVE_XMM                                    \
        "call %P[slow]\n\t"                                 \
        SM5_ASM_RESTORE_XMM                                 \
        "pop  edx\n\t"                                      \
        "pop  ecx\n\t"                                      \
        "ret\n\t"                                           \
        : : [ready]"i"(&g_fast_ready),                      \
            [cur]"i"(&CUR_VAR),                             \
            [slow]"i"(SLOW_FN)                              \
    );                                                      \
}

DEFINE_GETTER_THUNK(hook_get_w,    g_cur_w, get_render_w_slow)
DEFINE_GETTER_THUNK(hook_get_h,    g_cur_h, get_render_h_slow)
DEFINE_GETTER_THUNK(hook_get_disp, g_cur_h, get_display_h_slow)

/* ---- H4: GG_KsgGlobalState_BuildModeList_R169 ---- */
static int __stdcall hook_build_list(char *gs, int d3d9)
{
    typedef int (__stdcall *pfn_build_t)(char *, int);
    pfn_build_t orig = (pfn_build_t)g_tramp_build;
    int i;

    if (!gs) return orig ? orig(gs, d3d9) : 0;
    if (!ensure_ready())
        return orig ? orig(gs, d3d9) : 0;

    for (i = 0; i < SM5_NAME_SLOTS; i++) {
        gs[SM5_OFF_GS_MODE_SUP + i] = 1;
        *(int *)(gs + SM5_OFF_GS_MODE_W + 4 * i) = g_list.mode[g_applied].w;
        *(int *)(gs + SM5_OFF_GS_MODE_H + 4 * i) = g_list.mode[g_applied].h;
    }
    return (int)(uintptr_t)gs;
}

/* ---- C1/C2: Options Menu Browse Only (Zero Device Rebuild) ---- */
static int __stdcall hook_cycle_mode(int *ctx, int dir)
{
    int n;
    if (!ensure_ready() || g_list.count <= 0)
        return 0;
    n = g_list.count;
    g_pending = (g_pending + (dir ? 1 : -1) + n) % n;
    set_pending_name();
    if (ctx) ctx[4] = 0;
    SM5_LOGD("display", "Browse mode dir=%d -> pending %s (applied %s)",
             dir, g_list.mode[g_pending].name, g_list.mode[g_applied].name);
    return 0;
}

static void __stdcall hook_toggle_windowed(int *ctx, int dir)
{
    char *ts = table_set();
    int cur, flag;
    (void)dir;
    if (!ts) return;
    cur  = *(int *)(ts + SM5_OFF_TS_WINDOWED);
    flag = (cur + 1) % 2;
    *(int *)(ts + SM5_OFF_TS_WINDOWED) = flag;
    if (ctx) ctx[5] = flag;
    SM5_LOGD("display", "Browse windowed -> pending=%d", flag);
}

/* ---- Exit-Confirmed Commit (RG_COptionRoutine_vf4_Tick_S250 @ 0x5D14FD) ---- */
static void __attribute__((cdecl, used, noinline))
commit_apply(void)
{
    char *ts, *gs;
    int want_win, cur_win, res_changed, fs_changed, prev_applied;

    if (g_commit_depth || !g_ready)
        return;
    ts = table_set();
    gs = (char *)win_get_global_state();
    if (!ts || !gs)
        return;

    want_win    = *(int *)(ts + SM5_OFF_TS_WINDOWED) != 0;
    cur_win     = gs[SM5_OFF_GS_WINDOWED_LOGICAL] != 0;
    res_changed = (g_pending != g_applied);
    fs_changed  = (want_win != cur_win);
    if (!res_changed && !fs_changed)
        return;

    g_commit_depth = 1;
    prev_applied   = g_applied;
    SM5_LOGI("display", "Commit: %s -> %s, windowed %d -> %d",
             g_list.mode[g_applied].name, g_list.mode[g_pending].name, cur_win, want_win);

    g_applied = g_pending;
    notify_resolution_change();

    if (fs_changed) {
        if (!res_changed && win_try_fast_toggle_borderless(want_win)) {
            /* Toggled in-place without ResetEx */
        } else {
            gs[SM5_OFF_GS_WINDOWED_LOGICAL] = (char)(want_win ? 0 : 1);
            if (!win_call_toggle_fullscreen(gs)) {
                SM5_LOGW("display", "Commit ToggleFullscreen failed -> rolling back");
                gs[SM5_OFF_GS_WINDOWED_LOGICAL] = (char)(want_win ? 1 : 0);
                win_call_toggle_fullscreen(gs);
                *(int *)(ts + SM5_OFF_TS_WINDOWED) = cur_win;
                g_applied = prev_applied;
                notify_resolution_change();
                set_pending_name();
                g_commit_depth = 0;
                return;
            }
            if (want_win)
                win_call_center_window(gs, g_cur_w, g_cur_h, SWP_SHOWWINDOW);
        }
    } else {
        if (!win_call_reset_video_mode(gs)) {
            SM5_LOGW("display", "Commit ResetVideoModeState failed -> keeping %s",
                     g_list.mode[prev_applied].name);
            g_applied = prev_applied;
            notify_resolution_change();
            set_pending_name();
            g_commit_depth = 0;
            return;
        }
    }

    set_pending_name();
    cfg_write();
    SM5_LOGI("display", "Commit OK -> %dx%d windowed=%d",
             g_list.mode[g_applied].w, g_list.mode[g_applied].h,
             gs[SM5_OFF_GS_WINDOWED_LOGICAL]);
    g_commit_depth = 0;
}

/* Virtual tick exit-confirm branch (TW 0x5D14FD / EN 0x5D027D);
 * 0 live XMM locally or in callers.
 * Jumps back to the untouched native `v4 != 0` fall-through (after `je`) so
 * each language EXE executes its own `push ebp; mov byte ptr [ebp+off], 1`
 * without hardcoding COptionRoutine member offsets (TW +0x29408 vs EN +0x2B014). */
static void __attribute__((naked)) stub_opt_commit(void)
{
    __asm__ __volatile__(
        "cmp  byte ptr [esp+0x13], 0\n\t"
        "jz   1f\n\t"
        "pushad\n\t"
        "call %P[fn]\n\t"
        "popad\n\t"
        "jmp  dword ptr [%P[yes]]\n\t"
        "1:\n\t"
        "jmp  dword ptr [%P[no]]\n\t"
        : : [fn]"i"(commit_apply),
            [yes]"i"(&g_commit_yes_va),
            [no]"i"(&g_commit_no_va)
    );
}

int ui_res_install(void)
{
    int ok = 0;

    if (g_va.ui.fn_get_width)
        ok += sm5_hook_install_replace(g_va.ui.fn_get_width, k_exp_getter, NULL, 6u,
                                       (void *)hook_get_w, "H1 GetWidth");
    if (g_va.ui.fn_get_height)
        ok += sm5_hook_install_replace(g_va.ui.fn_get_height, k_exp_getter, NULL, 6u,
                                       (void *)hook_get_h, "H2 GetHeight");
    if (g_va.ui.fn_get_match_height)
        ok += sm5_hook_install_replace(g_va.ui.fn_get_match_height, k_exp_getter, NULL, 6u,
                                       (void *)hook_get_disp, "H3 GetMatchHeight");
    if (g_va.ui.fn_build_mode_list)
        ok += sm5_hook_install_detour(g_va.ui.fn_build_mode_list, k_exp_build, NULL, 7u,
                                      (void *)hook_build_list, &g_tramp_build, "H4 BuildModeList");

    if (g_va.ui.va_p1_scissor_w && g_va.ui.va_p1_scissor_w_after)
        ok += sm5_hook_install_lookup6(g_va.ui.va_p1_scissor_w, k_exp_getter,
                                       (void *)hook_get_w, g_va.ui.va_p1_scissor_w_after,
                                       "P1 ScissorWidth");
    if (g_va.ui.va_p2_scissor_h && g_va.ui.va_p2_scissor_h_after)
        ok += sm5_hook_install_lookup6(g_va.ui.va_p2_scissor_h, k_exp_getter,
                                       (void *)hook_get_h, g_va.ui.va_p2_scissor_h_after,
                                       "P2 ScissorHeight");

    if (g_va.ui.fn_opt_cycle_mode)
        ok += sm5_hook_install_replace(g_va.ui.fn_opt_cycle_mode, k_exp_cycle, NULL, 8u,
                                       (void *)hook_cycle_mode, "C1 CycleVideoMode");
    if (g_va.ui.fn_opt_toggle_win)
        ok += sm5_hook_install_replace(g_va.ui.fn_opt_toggle_win, k_exp_t53, NULL, 5u,
                                       (void *)hook_toggle_windowed, "C2 ToggleWindowed");

    if (g_va.ui.va_opt_commit_cmp && g_va.ui.va_opt_commit_no) {
        const uint8_t *p = (const uint8_t *)g_va.ui.va_opt_commit_cmp;
        uintptr_t yes_va = 0u;

        if (memcmp(p, k_exp_commit, sizeof(k_exp_commit)) == 0) {
            if (p[5] == 0x74u &&
                (uintptr_t)(g_va.ui.va_opt_commit_cmp + 7u + (intptr_t)(int8_t)p[6]) == g_va.ui.va_opt_commit_no) {
                yes_va = g_va.ui.va_opt_commit_cmp + 7u;
            } else if (p[5] == 0x0Fu && p[6] == 0x84u) {
                int32_t rel32 = 0;
                memcpy(&rel32, p + 7, sizeof(rel32));
                if ((uintptr_t)(g_va.ui.va_opt_commit_cmp + 11u + (intptr_t)rel32) == g_va.ui.va_opt_commit_no)
                    yes_va = g_va.ui.va_opt_commit_cmp + 11u;
            }
        }

        if (yes_va && yes_va < g_va.ui.va_opt_commit_no &&
            (!g_va.ui.va_opt_commit_upd || yes_va <= g_va.ui.va_opt_commit_upd)) {
            g_commit_yes_va = yes_va;
            g_commit_no_va  = g_va.ui.va_opt_commit_no;
            ok += sm5_hook_install_replace(g_va.ui.va_opt_commit_cmp, k_exp_commit, NULL, 5u,
                                           (void *)stub_opt_commit, "C3 OptionsCommit");
        } else {
            SM5_LOGW("display", "C3 OptionsCommit skipped: unexpected branch at 0x%08X",
                     (unsigned)g_va.ui.va_opt_commit_cmp);
        }
    }

    SM5_LOGI("display", "Resolution subsystem active (%d/9 hooks)", ok);
    return ok;
}
