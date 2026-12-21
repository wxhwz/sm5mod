/* ============================================================================
 * d3d_ex.c - Direct3D 9Ex + D3DSWAPEFFECT_FLIPEX + Managed->Default Compat
 *            + Unified PresentFrame Pre-Present Slot (Screenshot / Overlay / Alt+Enter)
 *
 * Static IAT impact: ZERO (d3d9.dll loaded lazily on first Direct3DCreate9).
 * ============================================================================ */
#ifndef COBJMACROS
#define COBJMACROS
#endif

#include "d3d_ex.h"
#include "d3d_screenshot.h"
#include "platform/win_window.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"
#include <d3d9.h>
#include <string.h>

#ifndef D3DPRESENT_FORCEIMMEDIATE
#define D3DPRESENT_FORCEIMMEDIATE 0x00000100u
#endif
#ifndef S_PRESENT_OCCLUDED
#define S_PRESENT_OCCLUDED        ((HRESULT)0x08760878L)
#endif
#ifndef S_PRESENT_MODE_CHANGED
#define S_PRESENT_MODE_CHANGED    ((HRESULT)0x08760877L)
#endif
#ifndef D3DERR_DEVICEHUNG
#define D3DERR_DEVICEHUNG         ((HRESULT)0x88760874L)
#endif
#ifndef D3DERR_DEVICEREMOVED
#define D3DERR_DEVICEREMOVED      ((HRESULT)0x88760870L)
#endif
#ifndef HR_INVALID_WINDOW_HANDLE
#define HR_INVALID_WINDOW_HANDLE  ((HRESULT)0x80070578L)
#endif

/* Expected instruction bytes (masked where rel32 operands vary across EXEs) */
static const uint8_t k_exp_e2a_recreate[6]  = { 0x81, 0xEC, 0xB0, 0x00, 0x00, 0x00 };
static const uint8_t k_exp_e2b_createdev[9] = { 0x8B, 0x86, 0xF4, 0x00, 0x00, 0x00, 0x50, 0xFF, 0xD2 };
static const uint8_t k_exp_e2c_reset[13]    = { 0x8B, 0x01, 0x8B, 0x40, 0x40, 0x8D, 0x54, 0x24, 0x78, 0x52, 0x51, 0xFF, 0xD0 };
static const uint8_t k_exp_e4a_present[9]   = { 0x8B, 0x11, 0x50, 0x51, 0x8B, 0x4A, 0x44, 0xFF, 0xD1 };
static const uint8_t k_exp_e4b_postpres[5]  = { 0xE9, 0x00, 0x00, 0x00, 0x00 };
static const uint8_t k_msk_e4b_postpres[5]  = { 0xFF, 0x00, 0x00, 0x00, 0x00 };
static const uint8_t k_exp_present_entry[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8 };

static const GUID k_iid_d3d9ex =
    { 0x02177241u, 0x69FCu, 0x400Cu, { 0x8F, 0xF1, 0x93, 0xA4, 0x4D, 0xF6, 0x86, 0x1D } };
static const GUID k_iid_d3ddev9ex =
    { 0xB18B10CEu, 0x2649u, 0x405Au, { 0x87, 0x0F, 0x95, 0xF7, 0x77, 0xD4, 0x31, 0x3A } };

#define VT_IDX(vt_type, member) (offsetof(vt_type, member) / sizeof(void *))

_Static_assert(VT_IDX(IDirect3DDevice9Vtbl, CreateTexture)       == 23, "CreateTexture slot");
_Static_assert(VT_IDX(IDirect3DDevice9Vtbl, CreateVolumeTexture) == 24, "CreateVolumeTexture slot");
_Static_assert(VT_IDX(IDirect3DDevice9Vtbl, CreateCubeTexture)   == 25, "CreateCubeTexture slot");
_Static_assert(VT_IDX(IDirect3DDevice9Vtbl, CreateVertexBuffer)  == 26, "CreateVertexBuffer slot");
_Static_assert(VT_IDX(IDirect3DDevice9Vtbl, CreateIndexBuffer)   == 27, "CreateIndexBuffer slot");
_Static_assert(VT_IDX(IDirect3DTexture9Vtbl, Release)            == 2,  "Tex2D Release slot");
_Static_assert(VT_IDX(IDirect3DTexture9Vtbl, LockRect)           == 19, "Tex2D LockRect slot");
_Static_assert(VT_IDX(IDirect3DTexture9Vtbl, UnlockRect)         == 20, "Tex2D UnlockRect slot");
_Static_assert(VT_IDX(IDirect3DCubeTexture9Vtbl, Release)        == 2,  "Cube Release slot");
_Static_assert(VT_IDX(IDirect3DCubeTexture9Vtbl, LockRect)       == 19, "Cube LockRect slot");
_Static_assert(VT_IDX(IDirect3DCubeTexture9Vtbl, UnlockRect)     == 20, "Cube UnlockRect slot");
_Static_assert(VT_IDX(IDirect3DVolumeTexture9Vtbl, Release)      == 2,  "Vol Release slot");
_Static_assert(VT_IDX(IDirect3DVolumeTexture9Vtbl, LockBox)      == 19, "Vol LockBox slot");
_Static_assert(VT_IDX(IDirect3DVolumeTexture9Vtbl, UnlockBox)    == 20, "Vol UnlockBox slot");

/* ---- Parameters ---- */
static const char *const k_vsync_names[] = { "immediate", "one", "auto" };
static const char *const k_fmt_names[]   = { "auto", "A8R8G8B8", "X8R8G8B8" };

static struct {
    int enable;
    int flipex;
    int flipex_vsync;       /* 0=immediate, 1=one, 2=auto (borderless=one, windowed=immediate) */
    int flipex_fmt;         /* 0=auto (engine A8R8G8B8), 1=A8R8G8B8, 2=X8R8G8B8 */
    int flipex_max_latency; /* 1..3 */
    int shutdown_skip;
} g_d3d_cfg = { 1, 1, 2, 0, 1, 1 };

static const char *const k_latency_names[] = { "1 Frame", "2 Frames", "3 Frames" };
static const int         k_latency_vals[]  = { 1, 2, 3 };

static const sm5_param_t k_d3d_params[] = {
    { "D3D", "D3D9Ex", "SM5RES_D3D9EX", "Upgrade to Direct3D 9Ex",
      "Enable Direct3D 9Ex + transparent D3DPOOL_MANAGED compatibility layer",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_d3d_cfg.enable,
      0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "D3D", "FlipEx", "SM5RES_FLIPEX", "FLIPEX Swapchain (G-SYNC/MPO)",
      "Use D3DSWAPEFFECT_FLIPEX in borderless/windowed for Hardware Independent Flip & VRR",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_d3d_cfg.flipex,
      0, 1, 0, 1, 1, NULL, NULL, 0, "D3D.D3D9Ex", NULL, NULL },
    { "D3D", "FlipExVsync", "SM5RES_FLIPEX_VSYNC", "FLIPEX VSync Mode",
      "auto = INTERVAL_ONE in borderless (G-SYNC) / FORCEIMMEDIATE in windowed",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_NONE, &g_d3d_cfg.flipex_vsync,
      0, 2, 0, 2, 1, NULL, k_vsync_names, 3, "D3D.FlipEx", NULL, NULL },
    { "D3D", "FlipExFormat", "SM5RES_FLIPEX_FMT", "FLIPEX BackBuffer Format",
      "auto preserves engine A8R8G8B8 (required for 2D destination-alpha masking)",
      SM5_PARAM_ENUM, SM5_APPLY_RESTART, SM5_PF_ADVANCED, &g_d3d_cfg.flipex_fmt,
      0, 0, 0, 2, 1, NULL, k_fmt_names, 3, "D3D.FlipEx", NULL, NULL },
    { "D3D", "FlipExMaxLatency", "SM5RES_FLIPEX_LATENCY", "Maximum Frame Latency",
      "SetMaximumFrameLatency (1 = lowest input lag)",
      SM5_PARAM_ENUM, SM5_APPLY_RESTART, SM5_PF_ADVANCED, &g_d3d_cfg.flipex_max_latency,
      0, 1, 1, 3, 1, NULL, k_latency_names, 3, "D3D.FlipEx", NULL, NULL, k_latency_vals },
    { "D3D", "FlipExShutdownSkip", "SM5RES_FLIPEX_SHUTDOWN_SKIP", "Skip PresentEx On Exit",
      "Prevent 2000ms DWM FlipEx timeout stalls when closing the game window",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_d3d_cfg.shutdown_skip,
      0, 1, 0, 1, 1, NULL, NULL, 0, "D3D.FlipEx", NULL, NULL },
};

void d3d_ex_register_params(void)
{
    sm5_param_register_list(k_d3d_params, SM5_ARRAY_LEN(k_d3d_params));
}

/* ---- Runtime state ---- */
static uint32_t           g_installed_mask    = 0u; /* bit0..5 = E1,E2a,E2b,E2c,E4a,E4b */
static void              *g_tramp_recreate    = NULL;
static uintptr_t          g_e2b_resume_va     = 0u;
static uintptr_t          g_e2c_resume_va     = 0u;
static uintptr_t          g_e4a_resume_va     = 0u;
static uintptr_t          g_e4b_tail_va       = 0u;

static void              *g_tramp_present     = NULL;
static volatile LONG      g_present_work      = 0;
static volatile d3d_overlay_present_cb_t g_overlay_cb = NULL;

static volatile int       g_d3d9ex_active     = 0;
static volatile int       g_flipex_active     = 0;
static IDirect3DDevice9  *volatile g_active_dev = NULL;
static HWND               g_flipex_hwnd       = NULL;
static volatile int       g_wnd_destroyed     = 0;
static volatile int       g_present_hwnd_dead = 0;

static int                g_create9_logged    = 0;
static int                g_occluded_logged   = 0;
static int                g_rebind_logged     = 0;
static int                g_skip_logged       = 0;

/* Diagnostic counters */
static volatile LONG      g_stat_vb_remap      = 0;
static volatile LONG      g_stat_ib_remap      = 0;
static volatile LONG      g_stat_tex2d_managed = 0;
static volatile LONG      g_stat_cube_managed  = 0;
static volatile LONG      g_stat_vol_managed   = 0;
static volatile LONG      g_stat_sys_freed     = 0;
static volatile LONG      g_stat_up_surface    = 0;
static volatile LONG      g_stat_up_texture    = 0;
static volatile LONG      g_stat_uninit_zeroed = 0;

volatile LONG             g_d3d_ex_mtex_uninit = 0;

void d3d_ex_request_present_work(LONG bit)
{
    LONG cur, next;
    do {
        cur  = g_present_work;
        next = cur | bit;
    } while (InterlockedCompareExchange(&g_present_work, next, cur) != cur);
}

int d3d_ex_is_present_hooked(void)
{
    return g_tramp_present != NULL;
}

void d3d_ex_set_overlay_cb(d3d_overlay_present_cb_t cb)
{
    g_overlay_cb = cb;
}

void d3d_ex_on_window_destroy(HWND hWnd)
{
    if (!hWnd || !g_flipex_hwnd || hWnd == g_flipex_hwnd)
        g_wnd_destroyed = 1;
}

void *d3d_ex_get_active_device(void)
{
    return (void *)g_active_dev;
}

int d3d_ex_is_enabled(void)
{
    return (g_d3d_cfg.enable || g_d3d9ex_active) ? 1 : 0;
}

static int flipex_want_vsync_now(void)
{
    if (g_d3d_cfg.flipex_vsync == 0) return 0;
    if (g_d3d_cfg.flipex_vsync == 1) return 1;
    if (g_va.platform.dat_global_state) {
        const volatile uint8_t *gs = (const volatile uint8_t *)g_va.platform.dat_global_state;
        return (gs[SM5_OFF_GS_WINDOWED_LOGICAL] == 0u) ? 1 : 0;
    }
    return 1;
}

static int is_shutting_down_fast(void);

/* ---- Unified PresentFrame pre-Present dispatcher (0x628460) ---- */
static void __attribute__((stdcall, used, noinline))
on_present_entry(void *ksg_dev)
{
    LONG work;
    d3d_overlay_present_cb_t ov;
    int inc_ov;

    if (is_shutting_down_fast())
        return;

    work   = InterlockedExchange(&g_present_work, 0);
    ov     = g_overlay_cb;
    inc_ov = d3d_screenshot_include_overlay();

    /* 1) Clean screenshot before overlay (default) */
    if ((work & D3D_PRESENT_WORK_SHOT) && !inc_ov)
        d3d_screenshot_capture(ksg_dev);

    /* 2) Reserved Phase 7 overlay menu render slot */
    if (ov && ksg_dev) {
        if (*(const uint8_t *)((const uint8_t *)ksg_dev + SM5_OFF_DX9DEV_DEVLOST) == 0u) {
            void *id3d_dev = *(void * const *)((const uint8_t *)ksg_dev + SM5_OFF_DX9DEV_ID3DDEV);
            if (id3d_dev)
                ov(id3d_dev, ksg_dev);
        }
    }

    /* 3) Optional screenshot with overlay */
    if ((work & D3D_PRESENT_WORK_SHOT) && inc_ov)
        d3d_screenshot_capture(ksg_dev);

    /* 4) Deferred Alt+Enter toggle */
    if (work & D3D_PRESENT_WORK_ALT_ENTER)
        win_run_deferred_alt_enter();
}

/* Fast path: when no one-shot work and no overlay callback, executes 4 instructions.
 * PresentFrame calls COM Present (clobbers XMM0..7) with 0 live XMM in callers. */
static void __attribute__((naked)) stub_present_entry(void)
{
    __asm__ __volatile__(
        "cmp  dword ptr [%P[req]], 0\n\t"
        "jnz  1f\n\t"
        "cmp  dword ptr [%P[ov]], 0\n\t"
        "jnz  1f\n\t"
        "jmp  dword ptr [%P[tramp]]\n\t"
        "1:\n\t"
        "pushad\n\t"
        "push ecx\n\t"
        "call %P[fn]\n\t"
        "popad\n\t"
        "jmp  dword ptr [%P[tramp]]\n\t"
        : : [req]"i"(&g_present_work),
            [ov]"i"(&g_overlay_cb),
            [tramp]"i"(&g_tramp_present),
            [fn]"i"(on_present_entry)
    );
}

/* ---- E3: D3DPOOL_MANAGED -> D3DPOOL_DEFAULT compatibility layer ---- */
typedef HRESULT      (WINAPI *pfn_d3dcreate9ex_t)(UINT, IDirect3D9Ex **);
typedef IDirect3D9 * (WINAPI *pfn_d3dcreate9_t)(UINT);

typedef HRESULT (STDMETHODCALLTYPE *pfn_create_tex_t)(
    IDirect3DDevice9 *, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
    IDirect3DTexture9 **, HANDLE *);
typedef HRESULT (STDMETHODCALLTYPE *pfn_create_voltex_t)(
    IDirect3DDevice9 *, UINT, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
    IDirect3DVolumeTexture9 **, HANDLE *);
typedef HRESULT (STDMETHODCALLTYPE *pfn_create_cubetex_t)(
    IDirect3DDevice9 *, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
    IDirect3DCubeTexture9 **, HANDLE *);
typedef HRESULT (STDMETHODCALLTYPE *pfn_create_vb_t)(
    IDirect3DDevice9 *, UINT, DWORD, DWORD, D3DPOOL,
    IDirect3DVertexBuffer9 **, HANDLE *);
typedef HRESULT (STDMETHODCALLTYPE *pfn_create_ib_t)(
    IDirect3DDevice9 *, UINT, DWORD, D3DFORMAT, D3DPOOL,
    IDirect3DIndexBuffer9 **, HANDLE *);

typedef ULONG   (STDMETHODCALLTYPE *pfn_release_t)(void *);
typedef HRESULT (STDMETHODCALLTYPE *pfn_tex2d_lock_t)(
    IDirect3DTexture9 *, UINT, D3DLOCKED_RECT *, const RECT *, DWORD);
typedef HRESULT (STDMETHODCALLTYPE *pfn_tex2d_unlock_t)(
    IDirect3DTexture9 *, UINT);
typedef HRESULT (STDMETHODCALLTYPE *pfn_cube_lock_t)(
    IDirect3DCubeTexture9 *, D3DCUBEMAP_FACES, UINT, D3DLOCKED_RECT *, const RECT *, DWORD);
typedef HRESULT (STDMETHODCALLTYPE *pfn_cube_unlock_t)(
    IDirect3DCubeTexture9 *, D3DCUBEMAP_FACES, UINT);
typedef HRESULT (STDMETHODCALLTYPE *pfn_vol_lock_t)(
    IDirect3DVolumeTexture9 *, UINT, D3DLOCKED_BOX *, const D3DBOX *, DWORD);
typedef HRESULT (STDMETHODCALLTYPE *pfn_vol_unlock_t)(
    IDirect3DVolumeTexture9 *, UINT);

static void                **g_hooked_dev_vt       = NULL;
static pfn_create_tex_t      g_orig_create_tex     = NULL;
static pfn_create_voltex_t   g_orig_create_voltex  = NULL;
static pfn_create_cubetex_t  g_orig_create_cubetex = NULL;
static pfn_create_vb_t       g_orig_create_vb      = NULL;
static pfn_create_ib_t       g_orig_create_ib      = NULL;

#define MAX_TEX_VTABLES 8

typedef struct tex_vt_rec_s {
    void        **vt;
    pfn_release_t orig_release;
    void         *orig_lock;
    void         *orig_unlock;
} tex_vt_rec_t;

static tex_vt_rec_t g_vt_tex2d[MAX_TEX_VTABLES];
static int          g_vt_tex2d_n = 0;
static tex_vt_rec_t g_vt_cube[MAX_TEX_VTABLES];
static int          g_vt_cube_n  = 0;
static tex_vt_rec_t g_vt_vol[MAX_TEX_VTABLES];
static int          g_vt_vol_n   = 0;

enum { MTEX_KIND_2D = 1, MTEX_KIND_CUBE = 2, MTEX_KIND_VOL = 3 };
#define MTEX_TOMBSTONE ((void *)(uintptr_t)1u)

typedef struct managed_tex_entry_s {
    void             *gpu_tex;
    void             *sys_tex;
    IDirect3DDevice9 *dev;
    uint32_t          gen;
    uint32_t          width;
    uint32_t          height;
    uint32_t          depth;
    uint32_t          levels;
    D3DFORMAT         fmt;
    uint8_t           kind;
    uint8_t           uploaded_all;
    uint8_t           keep_sys;
    uint8_t           gpu_inited;
    uint32_t          dirty_mask;
    uint32_t          written_mask;
    uint32_t          cube_dirty[6];
    uint32_t          cube_mask[6];
} managed_tex_entry_t;

static CRITICAL_SECTION     g_tex_cs;
static volatile LONG        g_tex_cs_ready    = 0;
static CRITICAL_SECTION     g_vtable_cs;
static volatile LONG        g_vtable_cs_ready = 0;

static void ensure_vtable_cs(void)
{
    if (g_vtable_cs_ready == 2) return;
    if (InterlockedCompareExchange(&g_vtable_cs_ready, 1, 0) == 0) {
        InitializeCriticalSection(&g_vtable_cs);
        __asm__ __volatile__("" ::: "memory");
        InterlockedExchange(&g_vtable_cs_ready, 2);
    } else {
        while (g_vtable_cs_ready != 2)
            Sleep(0);
    }
}

void d3d_ex_vtable_lock(void)
{
    ensure_vtable_cs();
    EnterCriticalSection(&g_vtable_cs);
}

void d3d_ex_vtable_unlock(void)
{
    LeaveCriticalSection(&g_vtable_cs);
}
static managed_tex_entry_t *g_mtex_tab      = NULL;
static uint32_t             g_mtex_cap      = 0u;
static volatile LONG        g_mtex_count    = 0;
static uint32_t             g_mtex_used     = 0u;
static uint32_t             g_mtex_next_gen = 1u;

static void ensure_tex_cs(void)
{
    if (g_tex_cs_ready == 2) return;
    if (InterlockedCompareExchange(&g_tex_cs_ready, 1, 0) == 0) {
        InitializeCriticalSection(&g_tex_cs);
        __asm__ __volatile__("" ::: "memory");
        InterlockedExchange(&g_tex_cs_ready, 2);
    } else {
        while (g_tex_cs_ready != 2)
            Sleep(0);
    }
}

static uint32_t ptr_hash(const void *p)
{
    uint32_t x = (uint32_t)(uintptr_t)p;
    x >>= 3;
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}

static uint32_t levels_full_mask(uint32_t levels)
{
    if (levels == 0u) return 0u;
    if (levels >= 32u) return 0xFFFFFFFFu;
    return (1u << levels) - 1u;
}

static int mtex_rehash_locked(uint32_t new_cap)
{
    managed_tex_entry_t *nt;
    uint32_t i, mask;

    nt = (managed_tex_entry_t *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                          (size_t)new_cap * sizeof(managed_tex_entry_t));
    if (!nt) return 0;

    mask = new_cap - 1u;
    if (g_mtex_tab) {
        for (i = 0; i < g_mtex_cap; i++) {
            void *k = g_mtex_tab[i].gpu_tex;
            if (k && k != MTEX_TOMBSTONE) {
                uint32_t idx = ptr_hash(k) & mask;
                while (nt[idx].gpu_tex != NULL)
                    idx = (idx + 1u) & mask;
                nt[idx] = g_mtex_tab[i];
            }
        }
        HeapFree(GetProcessHeap(), 0, g_mtex_tab);
    }
    g_mtex_tab  = nt;
    g_mtex_cap  = new_cap;
    g_mtex_used = (uint32_t)g_mtex_count;
    return 1;
}

static managed_tex_entry_t *mtex_find_locked(const void *gpu_tex)
{
    uint32_t mask, idx, step;
    if (!g_mtex_tab || g_mtex_cap == 0u || !gpu_tex) return NULL;
    mask = g_mtex_cap - 1u;
    idx  = ptr_hash(gpu_tex) & mask;
    for (step = 0u; step < g_mtex_cap; step++) {
        void *k = g_mtex_tab[idx].gpu_tex;
        if (k == NULL) return NULL;
        if (k == gpu_tex) return &g_mtex_tab[idx];
        idx = (idx + 1u) & mask;
    }
    return NULL;
}

static void *mtex_insert_locked(const managed_tex_entry_t *src)
{
    uint32_t mask, idx, first_tomb, step;
    void *stale_sys = NULL;

    if (!g_mtex_tab) {
        if (!mtex_rehash_locked(1024u)) return NULL;
    } else if ((g_mtex_used + 1u) * 10u >= g_mtex_cap * 7u) {
        uint32_t target = ((uint32_t)g_mtex_count * 2u >= g_mtex_cap)
                        ? (g_mtex_cap * 2u) : g_mtex_cap;
        if (target < 1024u) target = 1024u;
        if (!mtex_rehash_locked(target) && (uint32_t)g_mtex_count >= g_mtex_cap)
            return NULL;
    }

    mask = g_mtex_cap - 1u;
    idx  = ptr_hash(src->gpu_tex) & mask;
    first_tomb = 0xFFFFFFFFu;
    for (step = 0u; step < g_mtex_cap; step++) {
        void *k = g_mtex_tab[idx].gpu_tex;
        if (k == NULL) {
            uint32_t dst = (first_tomb != 0xFFFFFFFFu) ? first_tomb : idx;
            g_mtex_tab[dst] = *src;
            if (first_tomb == 0xFFFFFFFFu)
                g_mtex_used++;
            InterlockedIncrement(&g_mtex_count);
            if (src->kind == MTEX_KIND_2D && !src->gpu_inited)
                InterlockedIncrement(&g_d3d_ex_mtex_uninit);
            return NULL;
        }
        if (k == src->gpu_tex) {
            int old_uninit = (g_mtex_tab[idx].kind == MTEX_KIND_2D && !g_mtex_tab[idx].gpu_inited);
            int new_uninit = (src->kind == MTEX_KIND_2D && !src->gpu_inited);
            stale_sys = g_mtex_tab[idx].sys_tex;
            g_mtex_tab[idx] = *src;
            if (old_uninit && !new_uninit)
                InterlockedDecrement(&g_d3d_ex_mtex_uninit);
            else if (!old_uninit && new_uninit)
                InterlockedIncrement(&g_d3d_ex_mtex_uninit);
            return stale_sys;
        }
        if (k == MTEX_TOMBSTONE && first_tomb == 0xFFFFFFFFu)
            first_tomb = idx;
        idx = (idx + 1u) & mask;
    }
    if (first_tomb != 0xFFFFFFFFu) {
        g_mtex_tab[first_tomb] = *src;
        InterlockedIncrement(&g_mtex_count);
        if (src->kind == MTEX_KIND_2D && !src->gpu_inited)
            InterlockedIncrement(&g_d3d_ex_mtex_uninit);
    }
    return NULL;
}

static void *mtex_remove_gen_locked(const void *gpu_tex, uint32_t expected_gen)
{
    managed_tex_entry_t *e = mtex_find_locked(gpu_tex);
    void *sys = NULL;
    if (!e || e->gen != expected_gen)
        return NULL;
    if (e->kind == MTEX_KIND_2D && !e->gpu_inited)
        InterlockedDecrement(&g_d3d_ex_mtex_uninit);
    sys = e->sys_tex;
    memset(e, 0, sizeof(*e));
    e->gpu_tex = MTEX_TOMBSTONE;
    InterlockedDecrement(&g_mtex_count);
    return sys;
}

static int patch_vtable_slot(void **vt, size_t slot, void *new_fn, void **orig_out)
{
    DWORD old;
    void *cur;
    int ok = 0;

    d3d_ex_vtable_lock();
    cur = vt[slot];
    if (cur == new_fn) {
        d3d_ex_vtable_unlock();
        return 1;
    }
    if (VirtualProtect(&vt[slot], sizeof(void *), PAGE_READWRITE, &old)) {
        if (orig_out && !*orig_out)
            *orig_out = cur;
        vt[slot] = new_fn;
        VirtualProtect(&vt[slot], sizeof(void *), old, &old);
        ok = 1;
    }
    d3d_ex_vtable_unlock();
    return ok;
}

static const tex_vt_rec_t *find_tex_vt_exact(const tex_vt_rec_t *arr, int n, void **vt)
{
    int i;
    for (i = 0; i < n; i++) {
        if (arr[i].vt == vt)
            return &arr[i];
    }
    return NULL;
}

static pfn_release_t get_orig_release(void *obj, const tex_vt_rec_t *arr, int n)
{
    void **vt = *(void ***)obj;
    const tex_vt_rec_t *rec = find_tex_vt_exact(arr, n, vt);
    return rec ? rec->orig_release : (pfn_release_t)vt[2];
}

static void *get_orig_lock(void *obj, const tex_vt_rec_t *arr, int n)
{
    void **vt = *(void ***)obj;
    const tex_vt_rec_t *rec = find_tex_vt_exact(arr, n, vt);
    return rec ? rec->orig_lock : vt[19];
}

static void *get_orig_unlock(void *obj, const tex_vt_rec_t *arr, int n)
{
    void **vt = *(void ***)obj;
    const tex_vt_rec_t *rec = find_tex_vt_exact(arr, n, vt);
    return rec ? rec->orig_unlock : vt[20];
}

static void release_sys_tex(void *sys_tex, uint8_t kind)
{
    pfn_release_t fn = NULL;
    if (!sys_tex) return;
    if (kind == MTEX_KIND_2D)        fn = get_orig_release(sys_tex, g_vt_tex2d, g_vt_tex2d_n);
    else if (kind == MTEX_KIND_CUBE) fn = get_orig_release(sys_tex, g_vt_cube,  g_vt_cube_n);
    else if (kind == MTEX_KIND_VOL)  fn = get_orig_release(sys_tex, g_vt_vol,   g_vt_vol_n);
    if (fn) fn(sys_tex);
    InterlockedIncrement(&g_stat_sys_freed);
}

static void *create_sys_tex_for_spec(const managed_tex_entry_t *spec)
{
    void *sys = NULL;
    HRESULT hr = E_FAIL;

    if (!spec->dev) return NULL;
    if (spec->kind == MTEX_KIND_2D) {
        pfn_create_tex_t fn = g_orig_create_tex
            ? g_orig_create_tex
            : (*(IDirect3DDevice9Vtbl **)spec->dev)->CreateTexture;
        hr = fn(spec->dev, spec->width, spec->height, spec->levels,
                0, spec->fmt, D3DPOOL_SYSTEMMEM, (IDirect3DTexture9 **)&sys, NULL);
    } else if (spec->kind == MTEX_KIND_CUBE) {
        pfn_create_cubetex_t fn = g_orig_create_cubetex
            ? g_orig_create_cubetex
            : (*(IDirect3DDevice9Vtbl **)spec->dev)->CreateCubeTexture;
        hr = fn(spec->dev, spec->width, spec->levels,
                0, spec->fmt, D3DPOOL_SYSTEMMEM, (IDirect3DCubeTexture9 **)&sys, NULL);
    } else if (spec->kind == MTEX_KIND_VOL) {
        pfn_create_voltex_t fn = g_orig_create_voltex
            ? g_orig_create_voltex
            : (*(IDirect3DDevice9Vtbl **)spec->dev)->CreateVolumeTexture;
        hr = fn(spec->dev, spec->width, spec->height, spec->depth, spec->levels,
                0, spec->fmt, D3DPOOL_SYSTEMMEM, (IDirect3DVolumeTexture9 **)&sys, NULL);
    }
    return (SUCCEEDED(hr) && sys) ? sys : NULL;
}

static DWORD sanitize_sysmem_lock_flags(DWORD flags)
{
    return flags & ~(DWORD)(D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE);
}

/* ---- 2D Texture Hooks ---- */
static ULONG STDMETHODCALLTYPE hook_tex2d_release(IDirect3DTexture9 *self)
{
    pfn_release_t orig = get_orig_release(self, g_vt_tex2d, g_vt_tex2d_n);
    uint32_t gen = 0u;
    int tracked = 0;
    ULONG rc;

    if (g_mtex_count > 0) {
        EnterCriticalSection(&g_tex_cs);
        managed_tex_entry_t *e = mtex_find_locked(self);
        if (e) { tracked = 1; gen = e->gen; }
        LeaveCriticalSection(&g_tex_cs);
    }

    rc = orig ? orig(self) : 0u;
    if (rc == 0u && tracked) {
        void *sys;
        EnterCriticalSection(&g_tex_cs);
        sys = mtex_remove_gen_locked(self, gen);
        LeaveCriticalSection(&g_tex_cs);
        if (sys)
            release_sys_tex(sys, MTEX_KIND_2D);
    }
    return rc;
}

static HRESULT STDMETHODCALLTYPE hook_tex2d_lock_rect(
    IDirect3DTexture9 *self, UINT level, D3DLOCKED_RECT *locked_rect,
    const RECT *rect, DWORD flags)
{
    pfn_tex2d_lock_t orig = (pfn_tex2d_lock_t)get_orig_lock(self, g_vt_tex2d, g_vt_tex2d_n);
    managed_tex_entry_t spec;
    void *sys = NULL;
    int found = 0;

    if (!orig) return D3DERR_INVALIDCALL;

    if (g_mtex_count > 0) {
        EnterCriticalSection(&g_tex_cs);
        managed_tex_entry_t *e = mtex_find_locked(self);
        if (e) {
            found = 1;
            if (e->uploaded_all)
                e->keep_sys = 1;
            if ((flags & D3DLOCK_READONLY) == 0u && level < 32u)
                e->dirty_mask |= (1u << level);
            sys  = e->sys_tex;
            spec = *e;
        }
        LeaveCriticalSection(&g_tex_cs);
    }

    if (!found)
        return orig(self, level, locked_rect, rect, flags);

    if (!sys) {
        void *new_sys = create_sys_tex_for_spec(&spec);
        if (!new_sys)
            return D3DERR_OUTOFVIDEOMEMORY;
        EnterCriticalSection(&g_tex_cs);
        managed_tex_entry_t *e = mtex_find_locked(self);
        if (e && e->gen == spec.gen) {
            if (!e->sys_tex) { e->sys_tex = new_sys; sys = new_sys; new_sys = NULL; }
            else             { sys = e->sys_tex; }
        }
        LeaveCriticalSection(&g_tex_cs);
        if (new_sys)
            release_sys_tex(new_sys, MTEX_KIND_2D);
        if (!sys)
            return D3DERR_INVALIDCALL;
    }

    return ((pfn_tex2d_lock_t)get_orig_lock(sys, g_vt_tex2d, g_vt_tex2d_n))(
        (IDirect3DTexture9 *)sys, level, locked_rect, rect,
        sanitize_sysmem_lock_flags(flags));
}

static HRESULT STDMETHODCALLTYPE hook_tex2d_unlock_rect(IDirect3DTexture9 *self, UINT level)
{
    pfn_tex2d_unlock_t orig = (pfn_tex2d_unlock_t)get_orig_unlock(self, g_vt_tex2d, g_vt_tex2d_n);
    managed_tex_entry_t spec;
    void *sys = NULL;
    int found = 0, was_dirty = 0;
    HRESULT hr;

    if (!orig) return D3DERR_INVALIDCALL;

    if (g_mtex_count > 0) {
        EnterCriticalSection(&g_tex_cs);
        managed_tex_entry_t *e = mtex_find_locked(self);
        if (e) {
            found = 1;
            if (level < 32u && (e->dirty_mask & (1u << level)) != 0u) {
                was_dirty = 1;
                e->dirty_mask &= ~(1u << level);
            }
            sys  = e->sys_tex;
            spec = *e;
        }
        LeaveCriticalSection(&g_tex_cs);
    }

    if (!found)
        return orig(self, level);
    if (!sys)
        return D3D_OK;

    hr = ((pfn_tex2d_unlock_t)get_orig_unlock(sys, g_vt_tex2d, g_vt_tex2d_n))(
        (IDirect3DTexture9 *)sys, level);
    if (FAILED(hr))
        return hr;

    if (was_dirty && spec.dev) {
        IDirect3DSurface9 *s_sys = NULL, *s_gpu = NULL;
        HRESULT hr_up = E_FAIL;

        if (SUCCEEDED(IDirect3DTexture9_GetSurfaceLevel((IDirect3DTexture9 *)sys, level, &s_sys)) &&
            SUCCEEDED(IDirect3DTexture9_GetSurfaceLevel(self, level, &s_gpu))) {
            hr_up = IDirect3DDevice9_UpdateSurface(spec.dev, s_sys, NULL, s_gpu, NULL);
        }
        if (s_sys) IDirect3DSurface9_Release(s_sys);
        if (s_gpu) IDirect3DSurface9_Release(s_gpu);

        if (SUCCEEDED(hr_up)) {
            InterlockedIncrement(&g_stat_up_surface);
        } else {
            IDirect3DDevice9_UpdateTexture(spec.dev,
                                           (IDirect3DBaseTexture9 *)sys,
                                           (IDirect3DBaseTexture9 *)self);
            InterlockedIncrement(&g_stat_up_texture);
        }

        {
            void *to_free = NULL;
            uint32_t all_mask = levels_full_mask(spec.levels);

            EnterCriticalSection(&g_tex_cs);
            managed_tex_entry_t *e = mtex_find_locked(self);
            if (e && e->gen == spec.gen) {
                if (!e->gpu_inited) {
                    e->gpu_inited = 1;
                    InterlockedDecrement(&g_d3d_ex_mtex_uninit);
                }
                if (level < 32u)
                    e->written_mask |= (1u << level);
                if (all_mask != 0u && (e->written_mask & all_mask) == all_mask) {
                    e->uploaded_all = 1;
                    if (!e->keep_sys && e->sys_tex) {
                        to_free = e->sys_tex;
                        e->sys_tex = NULL;
                    }
                }
            }
            LeaveCriticalSection(&g_tex_cs);

            if (to_free)
                release_sys_tex(to_free, MTEX_KIND_2D);
        }
    }

    return hr;
}

static UINT tex2d_lock_rows(D3DFORMAT fmt, UINT h)
{
    switch ((uint32_t)fmt) {
    case D3DFMT_DXT1:
    case D3DFMT_DXT2:
    case D3DFMT_DXT3:
    case D3DFMT_DXT4:
    case D3DFMT_DXT5:
    case MAKEFOURCC('A', 'T', 'I', '1'):
    case MAKEFOURCC('A', 'T', 'I', '2'):
        return (h + 3u) / 4u;
    default:
        /* Guard against unknown FourCC / planar YUV formats whose Pitch*h is invalid */
        if (((uint32_t)fmt & 0xFFFF0000u) != 0u)
            return 0u;
        return h;
    }
}

/* Zero-initialize an emulated D3DPOOL_MANAGED 2D texture in VRAM using a
 * temporary zeroed D3DPOOL_SYSTEMMEM staging texture. Only invoked when the
 * caller binds a newly created managed texture to SetTexture() before its
 * first LockRect/UnlockRect (e.g., DirectShow CVideoTextureRenderer between
 * sequential WMV clips), preventing stale recycled-VRAM ghost frames while
 * adding zero overhead to textures written normally at load time. */
static void zero_init_gpu_tex2d(const managed_tex_entry_t *spec, IDirect3DDevice9 *dev_hint)
{
    IDirect3DDevice9 *dev = spec->dev ? spec->dev : dev_hint;
    void *sys;
    UINT lvl, mh;
    HRESULT hr_up = E_FAIL;
    int still_unwritten = 0;

    if (!dev || !spec->gpu_tex || spec->width == 0u || spec->height == 0u || spec->levels == 0u)
        return;
    if (tex2d_lock_rows(spec->fmt, spec->height) == 0u)
        return;

    sys = create_sys_tex_for_spec(spec);
    if (!sys)
        return;

    {
        pfn_tex2d_lock_t   fn_lock   = (pfn_tex2d_lock_t)get_orig_lock(sys, g_vt_tex2d, g_vt_tex2d_n);
        pfn_tex2d_unlock_t fn_unlock = (pfn_tex2d_unlock_t)get_orig_unlock(sys, g_vt_tex2d, g_vt_tex2d_n);
        mh = spec->height;
        for (lvl = 0u; lvl < spec->levels; lvl++) {
            D3DLOCKED_RECT lr;
            if (SUCCEEDED(fn_lock((IDirect3DTexture9 *)sys, lvl, &lr, NULL, 0u))) {
                if (lr.pBits && lr.Pitch > 0) {
                    UINT rows = tex2d_lock_rows(spec->fmt, mh);
                    if (rows > 0u)
                        memset(lr.pBits, 0, (size_t)lr.Pitch * (size_t)rows);
                }
                fn_unlock((IDirect3DTexture9 *)sys, lvl);
            }
            mh = (mh > 1u) ? (mh >> 1u) : 1u;
        }
    }

    /* Re-verify the texture wasn't written/locked by another thread while staging */
    EnterCriticalSection(&g_tex_cs);
    {
        managed_tex_entry_t *e = mtex_find_locked(spec->gpu_tex);
        if (e && e->gen == spec->gen && e->written_mask == 0u && e->dirty_mask == 0u)
            still_unwritten = 1;
    }
    LeaveCriticalSection(&g_tex_cs);

    if (!still_unwritten) {
        release_sys_tex(sys, MTEX_KIND_2D);
        return;
    }

    if (spec->levels == 1u) {
        IDirect3DSurface9 *s_sys = NULL, *s_gpu = NULL;
        if (SUCCEEDED(IDirect3DTexture9_GetSurfaceLevel((IDirect3DTexture9 *)sys, 0u, &s_sys)) &&
            SUCCEEDED(IDirect3DTexture9_GetSurfaceLevel((IDirect3DTexture9 *)spec->gpu_tex, 0u, &s_gpu))) {
            hr_up = IDirect3DDevice9_UpdateSurface(dev, s_sys, NULL, s_gpu, NULL);
        }
        if (s_sys) IDirect3DSurface9_Release(s_sys);
        if (s_gpu) IDirect3DSurface9_Release(s_gpu);
    }

    if (SUCCEEDED(hr_up)) {
        InterlockedIncrement(&g_stat_up_surface);
    } else {
        hr_up = IDirect3DDevice9_UpdateTexture(dev,
                                               (IDirect3DBaseTexture9 *)sys,
                                               (IDirect3DBaseTexture9 *)spec->gpu_tex);
        if (SUCCEEDED(hr_up))
            InterlockedIncrement(&g_stat_up_texture);
    }

    release_sys_tex(sys, MTEX_KIND_2D);

    if (SUCCEEDED(hr_up)) {
        LONG z = InterlockedIncrement(&g_stat_uninit_zeroed);
        if (z <= 8) {
            SM5_LOGI("d3d9ex", "E3: zero-initialized unwritten managed 2D texture %ux%u (fmt=0x%X, levels=%u) on first bind",
                     (unsigned)spec->width, (unsigned)spec->height,
                     (unsigned)spec->fmt, (unsigned)spec->levels);
        }
    } else {
        SM5_LOGW("d3d9ex", "E3: failed to zero-init unwritten managed 2D texture %ux%u (fmt=0x%X, hr=0x%08X)",
                 (unsigned)spec->width, (unsigned)spec->height,
                 (unsigned)spec->fmt, (unsigned)hr_up);
    }
}

void d3d_ex_ensure_tex_initialized(void *dev, void *tex)
{
    managed_tex_entry_t spec;
    int need_zero = 0;

    if (!g_d3d9ex_active || !tex || g_d3d_ex_mtex_uninit <= 0 || g_tex_cs_ready != 2)
        return;

    EnterCriticalSection(&g_tex_cs);
    managed_tex_entry_t *e = mtex_find_locked(tex);
    if (e && e->kind == MTEX_KIND_2D && !e->gpu_inited && e->dirty_mask == 0u) {
        e->gpu_inited = 1;
        InterlockedDecrement(&g_d3d_ex_mtex_uninit);
        spec = *e;
        IDirect3DTexture9_AddRef((IDirect3DTexture9 *)spec.gpu_tex);
        need_zero = 1;
    }
    LeaveCriticalSection(&g_tex_cs);

    if (need_zero) {
        zero_init_gpu_tex2d(&spec, (IDirect3DDevice9 *)dev);
        IDirect3DTexture9_Release((IDirect3DTexture9 *)spec.gpu_tex);
    }
}

/* ---- Cube Texture Hooks ---- */
static ULONG STDMETHODCALLTYPE hook_cube_release(IDirect3DCubeTexture9 *self)
{
    pfn_release_t orig = get_orig_release(self, g_vt_cube, g_vt_cube_n);
    uint32_t gen = 0u;
    int tracked = 0;
    ULONG rc;

    if (g_mtex_count > 0) {
        EnterCriticalSection(&g_tex_cs);
        managed_tex_entry_t *e = mtex_find_locked(self);
        if (e) { tracked = 1; gen = e->gen; }
        LeaveCriticalSection(&g_tex_cs);
    }

    rc = orig ? orig(self) : 0u;
    if (rc == 0u && tracked) {
        void *sys;
        EnterCriticalSection(&g_tex_cs);
        sys = mtex_remove_gen_locked(self, gen);
        LeaveCriticalSection(&g_tex_cs);
        if (sys)
            release_sys_tex(sys, MTEX_KIND_CUBE);
    }
    return rc;
}

static HRESULT STDMETHODCALLTYPE hook_cube_lock_rect(
    IDirect3DCubeTexture9 *self, D3DCUBEMAP_FACES face, UINT level,
    D3DLOCKED_RECT *locked_rect, const RECT *rect, DWORD flags)
{
    pfn_cube_lock_t orig = (pfn_cube_lock_t)get_orig_lock(self, g_vt_cube, g_vt_cube_n);
    managed_tex_entry_t spec;
    void *sys = NULL;
    int found = 0;

    if (!orig) return D3DERR_INVALIDCALL;

    if (g_mtex_count > 0) {
        EnterCriticalSection(&g_tex_cs);
        managed_tex_entry_t *e = mtex_find_locked(self);
        if (e) {
            found = 1;
            if (e->uploaded_all)
                e->keep_sys = 1;
            if ((flags & D3DLOCK_READONLY) == 0u && (unsigned)face < 6u && level < 32u)
                e->cube_dirty[face] |= (1u << level);
            sys  = e->sys_tex;
            spec = *e;
        }
        LeaveCriticalSection(&g_tex_cs);
    }

    if (!found)
        return orig(self, face, level, locked_rect, rect, flags);

    if (!sys) {
        void *new_sys = create_sys_tex_for_spec(&spec);
        if (!new_sys)
            return D3DERR_OUTOFVIDEOMEMORY;
        EnterCriticalSection(&g_tex_cs);
        managed_tex_entry_t *e = mtex_find_locked(self);
        if (e && e->gen == spec.gen) {
            if (!e->sys_tex) { e->sys_tex = new_sys; sys = new_sys; new_sys = NULL; }
            else             { sys = e->sys_tex; }
        }
        LeaveCriticalSection(&g_tex_cs);
        if (new_sys)
            release_sys_tex(new_sys, MTEX_KIND_CUBE);
        if (!sys)
            return D3DERR_INVALIDCALL;
    }

    return ((pfn_cube_lock_t)get_orig_lock(sys, g_vt_cube, g_vt_cube_n))(
        (IDirect3DCubeTexture9 *)sys, face, level, locked_rect, rect,
        sanitize_sysmem_lock_flags(flags));
}

static HRESULT STDMETHODCALLTYPE hook_cube_unlock_rect(
    IDirect3DCubeTexture9 *self, D3DCUBEMAP_FACES face, UINT level)
{
    pfn_cube_unlock_t orig = (pfn_cube_unlock_t)get_orig_unlock(self, g_vt_cube, g_vt_cube_n);
    managed_tex_entry_t spec;
    void *sys = NULL;
    int found = 0, was_dirty = 0;
    HRESULT hr;

    if (!orig) return D3DERR_INVALIDCALL;

    if (g_mtex_count > 0) {
        EnterCriticalSection(&g_tex_cs);
        managed_tex_entry_t *e = mtex_find_locked(self);
        if (e) {
            found = 1;
            if ((unsigned)face < 6u && level < 32u && (e->cube_dirty[face] & (1u << level)) != 0u) {
                was_dirty = 1;
                e->cube_dirty[face] &= ~(1u << level);
            }
            sys  = e->sys_tex;
            spec = *e;
        }
        LeaveCriticalSection(&g_tex_cs);
    }

    if (!found)
        return orig(self, face, level);
    if (!sys)
        return D3D_OK;

    hr = ((pfn_cube_unlock_t)get_orig_unlock(sys, g_vt_cube, g_vt_cube_n))(
        (IDirect3DCubeTexture9 *)sys, face, level);
    if (FAILED(hr))
        return hr;

    if (was_dirty && spec.dev) {
        IDirect3DSurface9 *s_sys = NULL, *s_gpu = NULL;
        HRESULT hr_up = E_FAIL;

        if (SUCCEEDED(IDirect3DCubeTexture9_GetCubeMapSurface((IDirect3DCubeTexture9 *)sys, face, level, &s_sys)) &&
            SUCCEEDED(IDirect3DCubeTexture9_GetCubeMapSurface(self, face, level, &s_gpu))) {
            hr_up = IDirect3DDevice9_UpdateSurface(spec.dev, s_sys, NULL, s_gpu, NULL);
        }
        if (s_sys) IDirect3DSurface9_Release(s_sys);
        if (s_gpu) IDirect3DSurface9_Release(s_gpu);

        if (SUCCEEDED(hr_up)) {
            InterlockedIncrement(&g_stat_up_surface);
        } else {
            IDirect3DDevice9_UpdateTexture(spec.dev,
                                           (IDirect3DBaseTexture9 *)sys,
                                           (IDirect3DBaseTexture9 *)self);
            InterlockedIncrement(&g_stat_up_texture);
        }

        {
            void *to_free = NULL;
            uint32_t all_mask = levels_full_mask(spec.levels);

            EnterCriticalSection(&g_tex_cs);
            managed_tex_entry_t *e = mtex_find_locked(self);
            if (e && e->gen == spec.gen) {
                if ((unsigned)face < 6u && level < 32u)
                    e->cube_mask[face] |= (1u << level);
                if (all_mask != 0u) {
                    int f, done = 1;
                    for (f = 0; f < 6; f++) {
                        if ((e->cube_mask[f] & all_mask) != all_mask) { done = 0; break; }
                    }
                    if (done) {
                        e->uploaded_all = 1;
                        if (!e->keep_sys && e->sys_tex) {
                            to_free = e->sys_tex;
                            e->sys_tex = NULL;
                        }
                    }
                }
            }
            LeaveCriticalSection(&g_tex_cs);

            if (to_free)
                release_sys_tex(to_free, MTEX_KIND_CUBE);
        }
    }

    return hr;
}

/* ---- Volume Texture Hooks ---- */
static ULONG STDMETHODCALLTYPE hook_vol_release(IDirect3DVolumeTexture9 *self)
{
    pfn_release_t orig = get_orig_release(self, g_vt_vol, g_vt_vol_n);
    uint32_t gen = 0u;
    int tracked = 0;
    ULONG rc;

    if (g_mtex_count > 0) {
        EnterCriticalSection(&g_tex_cs);
        managed_tex_entry_t *e = mtex_find_locked(self);
        if (e) { tracked = 1; gen = e->gen; }
        LeaveCriticalSection(&g_tex_cs);
    }

    rc = orig ? orig(self) : 0u;
    if (rc == 0u && tracked) {
        void *sys;
        EnterCriticalSection(&g_tex_cs);
        sys = mtex_remove_gen_locked(self, gen);
        LeaveCriticalSection(&g_tex_cs);
        if (sys)
            release_sys_tex(sys, MTEX_KIND_VOL);
    }
    return rc;
}

static HRESULT STDMETHODCALLTYPE hook_vol_lock_box(
    IDirect3DVolumeTexture9 *self, UINT level, D3DLOCKED_BOX *locked_box,
    const D3DBOX *box, DWORD flags)
{
    pfn_vol_lock_t orig = (pfn_vol_lock_t)get_orig_lock(self, g_vt_vol, g_vt_vol_n);
    managed_tex_entry_t spec;
    void *sys = NULL;
    int found = 0;

    if (!orig) return D3DERR_INVALIDCALL;

    if (g_mtex_count > 0) {
        EnterCriticalSection(&g_tex_cs);
        managed_tex_entry_t *e = mtex_find_locked(self);
        if (e) {
            found = 1;
            if (e->uploaded_all)
                e->keep_sys = 1;
            if ((flags & D3DLOCK_READONLY) == 0u && level < 32u)
                e->dirty_mask |= (1u << level);
            sys  = e->sys_tex;
            spec = *e;
        }
        LeaveCriticalSection(&g_tex_cs);
    }

    if (!found)
        return orig(self, level, locked_box, box, flags);

    if (!sys) {
        void *new_sys = create_sys_tex_for_spec(&spec);
        if (!new_sys)
            return D3DERR_OUTOFVIDEOMEMORY;
        EnterCriticalSection(&g_tex_cs);
        managed_tex_entry_t *e = mtex_find_locked(self);
        if (e && e->gen == spec.gen) {
            if (!e->sys_tex) { e->sys_tex = new_sys; sys = new_sys; new_sys = NULL; }
            else             { sys = e->sys_tex; }
        }
        LeaveCriticalSection(&g_tex_cs);
        if (new_sys)
            release_sys_tex(new_sys, MTEX_KIND_VOL);
        if (!sys)
            return D3DERR_INVALIDCALL;
    }

    return ((pfn_vol_lock_t)get_orig_lock(sys, g_vt_vol, g_vt_vol_n))(
        (IDirect3DVolumeTexture9 *)sys, level, locked_box, box,
        sanitize_sysmem_lock_flags(flags));
}

static HRESULT STDMETHODCALLTYPE hook_vol_unlock_box(IDirect3DVolumeTexture9 *self, UINT level)
{
    pfn_vol_unlock_t orig = (pfn_vol_unlock_t)get_orig_unlock(self, g_vt_vol, g_vt_vol_n);
    managed_tex_entry_t spec;
    void *sys = NULL;
    int found = 0, was_dirty = 0;
    HRESULT hr;

    if (!orig) return D3DERR_INVALIDCALL;

    if (g_mtex_count > 0) {
        EnterCriticalSection(&g_tex_cs);
        managed_tex_entry_t *e = mtex_find_locked(self);
        if (e) {
            found = 1;
            if (level < 32u && (e->dirty_mask & (1u << level)) != 0u) {
                was_dirty = 1;
                e->dirty_mask &= ~(1u << level);
            }
            sys  = e->sys_tex;
            spec = *e;
        }
        LeaveCriticalSection(&g_tex_cs);
    }

    if (!found)
        return orig(self, level);
    if (!sys)
        return D3D_OK;

    hr = ((pfn_vol_unlock_t)get_orig_unlock(sys, g_vt_vol, g_vt_vol_n))(
        (IDirect3DVolumeTexture9 *)sys, level);
    if (FAILED(hr))
        return hr;

    if (was_dirty && spec.dev) {
        void *to_free = NULL;
        uint32_t all_mask = levels_full_mask(spec.levels);
        int do_upload = 0;

        EnterCriticalSection(&g_tex_cs);
        managed_tex_entry_t *e = mtex_find_locked(self);
        if (e && e->gen == spec.gen) {
            if (level < 32u)
                e->written_mask |= (1u << level);
            if (all_mask == 0u || (e->written_mask & all_mask) == all_mask ||
                e->uploaded_all || level + 1u >= spec.levels) {
                do_upload = 1;
                if (all_mask != 0u && (e->written_mask & all_mask) == all_mask)
                    e->uploaded_all = 1;
            }
        }
        LeaveCriticalSection(&g_tex_cs);

        if (do_upload) {
            IDirect3DDevice9_UpdateTexture(spec.dev,
                                           (IDirect3DBaseTexture9 *)sys,
                                           (IDirect3DBaseTexture9 *)self);
            InterlockedIncrement(&g_stat_up_texture);

            EnterCriticalSection(&g_tex_cs);
            e = mtex_find_locked(self);
            if (e && e->gen == spec.gen && e->uploaded_all && !e->keep_sys && e->sys_tex) {
                to_free = e->sys_tex;
                e->sys_tex = NULL;
            }
            LeaveCriticalSection(&g_tex_cs);

            if (to_free)
                release_sys_tex(to_free, MTEX_KIND_VOL);
        }
    }

    return hr;
}

static void ensure_tex_vtable_hooked(void *tex, uint8_t kind)
{
    void **vt;
    tex_vt_rec_t *arr;
    int *pcount;
    void *fn_rel, *fn_lock, *fn_unlock;
    int i;

    if (!tex) return;
    vt = *(void ***)tex;
    if (!vt) return;

    if (kind == MTEX_KIND_2D) {
        arr = g_vt_tex2d; pcount = &g_vt_tex2d_n;
        fn_rel = (void *)hook_tex2d_release;
        fn_lock = (void *)hook_tex2d_lock_rect;
        fn_unlock = (void *)hook_tex2d_unlock_rect;
    } else if (kind == MTEX_KIND_CUBE) {
        arr = g_vt_cube; pcount = &g_vt_cube_n;
        fn_rel = (void *)hook_cube_release;
        fn_lock = (void *)hook_cube_lock_rect;
        fn_unlock = (void *)hook_cube_unlock_rect;
    } else {
        arr = g_vt_vol; pcount = &g_vt_vol_n;
        fn_rel = (void *)hook_vol_release;
        fn_lock = (void *)hook_vol_lock_box;
        fn_unlock = (void *)hook_vol_unlock_box;
    }

    EnterCriticalSection(&g_tex_cs);
    for (i = 0; i < *pcount; i++) {
        if (arr[i].vt == vt) {
            LeaveCriticalSection(&g_tex_cs);
            return;
        }
    }
    if (*pcount < MAX_TEX_VTABLES) {
        tex_vt_rec_t *rec = &arr[*pcount];
        rec->vt           = vt;
        rec->orig_release = (pfn_release_t)vt[2];
        rec->orig_lock    = vt[19];
        rec->orig_unlock  = vt[20];
        __asm__ __volatile__("" ::: "memory");
        (*pcount)++;
        patch_vtable_slot(vt, 2,  fn_rel,    NULL);
        patch_vtable_slot(vt, 19, fn_lock,   NULL);
        patch_vtable_slot(vt, 20, fn_unlock, NULL);
    }
    LeaveCriticalSection(&g_tex_cs);
}

/* ---- Device creation vtable hooks (slots 23..27) ---- */
static HRESULT STDMETHODCALLTYPE hook_dev_create_texture(
    IDirect3DDevice9 *dev, UINT w, UINT h, UINT levels, DWORD usage,
    D3DFORMAT fmt, D3DPOOL pool, IDirect3DTexture9 **ppTex, HANDLE *pShared)
{
    HRESULT hr;
    if (pool != D3DPOOL_MANAGED || !g_d3d9ex_active)
        return g_orig_create_tex(dev, w, h, levels, usage, fmt, pool, ppTex, pShared);

    hr = g_orig_create_tex(dev, w, h, levels, usage, fmt, D3DPOOL_DEFAULT, ppTex, pShared);
    if (SUCCEEDED(hr) && ppTex && *ppTex) {
        managed_tex_entry_t entry;
        void *stale_sys;
        UINT actual_levels = IDirect3DTexture9_GetLevelCount(*ppTex);
        if (actual_levels == 0u) actual_levels = (levels > 0u) ? levels : 1u;

        ensure_tex_vtable_hooked(*ppTex, MTEX_KIND_2D);

        memset(&entry, 0, sizeof(entry));
        entry.gpu_tex = *ppTex;
        entry.dev     = dev;
        entry.width   = w;
        entry.height  = h;
        entry.depth   = 1u;
        entry.levels  = actual_levels;
        entry.fmt     = fmt;
        entry.kind    = MTEX_KIND_2D;

        EnterCriticalSection(&g_tex_cs);
        entry.gen = ++g_mtex_next_gen;
        stale_sys = mtex_insert_locked(&entry);
        LeaveCriticalSection(&g_tex_cs);

        if (stale_sys)
            release_sys_tex(stale_sys, MTEX_KIND_2D);
        InterlockedIncrement(&g_stat_tex2d_managed);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hook_dev_create_volume_texture(
    IDirect3DDevice9 *dev, UINT w, UINT h, UINT d, UINT levels, DWORD usage,
    D3DFORMAT fmt, D3DPOOL pool, IDirect3DVolumeTexture9 **ppTex, HANDLE *pShared)
{
    HRESULT hr;
    if (pool != D3DPOOL_MANAGED || !g_d3d9ex_active)
        return g_orig_create_voltex(dev, w, h, d, levels, usage, fmt, pool, ppTex, pShared);

    hr = g_orig_create_voltex(dev, w, h, d, levels, usage, fmt, D3DPOOL_DEFAULT, ppTex, pShared);
    if (SUCCEEDED(hr) && ppTex && *ppTex) {
        managed_tex_entry_t entry;
        void *stale_sys;
        UINT actual_levels = IDirect3DVolumeTexture9_GetLevelCount(*ppTex);
        if (actual_levels == 0u) actual_levels = (levels > 0u) ? levels : 1u;

        ensure_tex_vtable_hooked(*ppTex, MTEX_KIND_VOL);

        memset(&entry, 0, sizeof(entry));
        entry.gpu_tex = *ppTex;
        entry.dev     = dev;
        entry.width   = w;
        entry.height  = h;
        entry.depth   = d;
        entry.levels  = actual_levels;
        entry.fmt     = fmt;
        entry.kind    = MTEX_KIND_VOL;

        EnterCriticalSection(&g_tex_cs);
        entry.gen = ++g_mtex_next_gen;
        stale_sys = mtex_insert_locked(&entry);
        LeaveCriticalSection(&g_tex_cs);

        if (stale_sys)
            release_sys_tex(stale_sys, MTEX_KIND_VOL);
        InterlockedIncrement(&g_stat_vol_managed);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hook_dev_create_cube_texture(
    IDirect3DDevice9 *dev, UINT edge, UINT levels, DWORD usage,
    D3DFORMAT fmt, D3DPOOL pool, IDirect3DCubeTexture9 **ppTex, HANDLE *pShared)
{
    HRESULT hr;
    if (pool != D3DPOOL_MANAGED || !g_d3d9ex_active)
        return g_orig_create_cubetex(dev, edge, levels, usage, fmt, pool, ppTex, pShared);

    hr = g_orig_create_cubetex(dev, edge, levels, usage, fmt, D3DPOOL_DEFAULT, ppTex, pShared);
    if (SUCCEEDED(hr) && ppTex && *ppTex) {
        managed_tex_entry_t entry;
        void *stale_sys;
        UINT actual_levels = IDirect3DCubeTexture9_GetLevelCount(*ppTex);
        if (actual_levels == 0u) actual_levels = (levels > 0u) ? levels : 1u;

        ensure_tex_vtable_hooked(*ppTex, MTEX_KIND_CUBE);

        memset(&entry, 0, sizeof(entry));
        entry.gpu_tex = *ppTex;
        entry.dev     = dev;
        entry.width   = edge;
        entry.height  = edge;
        entry.depth   = 1u;
        entry.levels  = actual_levels;
        entry.fmt     = fmt;
        entry.kind    = MTEX_KIND_CUBE;

        EnterCriticalSection(&g_tex_cs);
        entry.gen = ++g_mtex_next_gen;
        stale_sys = mtex_insert_locked(&entry);
        LeaveCriticalSection(&g_tex_cs);

        if (stale_sys)
            release_sys_tex(stale_sys, MTEX_KIND_CUBE);
        InterlockedIncrement(&g_stat_cube_managed);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hook_dev_create_vb(
    IDirect3DDevice9 *dev, UINT length, DWORD usage, DWORD fvf,
    D3DPOOL pool, IDirect3DVertexBuffer9 **ppVB, HANDLE *pShared)
{
    if (pool == D3DPOOL_MANAGED && g_d3d9ex_active) {
        pool = D3DPOOL_DEFAULT;
        InterlockedIncrement(&g_stat_vb_remap);
    }
    return g_orig_create_vb(dev, length, usage, fvf, pool, ppVB, pShared);
}

static HRESULT STDMETHODCALLTYPE hook_dev_create_ib(
    IDirect3DDevice9 *dev, UINT length, DWORD usage, D3DFORMAT fmt,
    D3DPOOL pool, IDirect3DIndexBuffer9 **ppIB, HANDLE *pShared)
{
    if (pool == D3DPOOL_MANAGED && g_d3d9ex_active) {
        pool = D3DPOOL_DEFAULT;
        InterlockedIncrement(&g_stat_ib_remap);
    }
    return g_orig_create_ib(dev, length, usage, fmt, pool, ppIB, pShared);
}

static void hook_device_managed_pool_vtable(IDirect3DDevice9 *dev)
{
    void **vt;
    if (!dev) return;
    ensure_tex_cs();
    vt = *(void ***)dev;
    if (!vt) return;

    if (vt != g_hooked_dev_vt) {
        g_orig_create_tex     = NULL;
        g_orig_create_voltex  = NULL;
        g_orig_create_cubetex = NULL;
        g_orig_create_vb      = NULL;
        g_orig_create_ib      = NULL;
        g_hooked_dev_vt       = vt;
    }

    patch_vtable_slot(vt, 23, (void *)hook_dev_create_texture,        (void **)&g_orig_create_tex);
    patch_vtable_slot(vt, 24, (void *)hook_dev_create_volume_texture, (void **)&g_orig_create_voltex);
    patch_vtable_slot(vt, 25, (void *)hook_dev_create_cube_texture,   (void **)&g_orig_create_cubetex);
    patch_vtable_slot(vt, 26, (void *)hook_dev_create_vb,             (void **)&g_orig_create_vb);
    patch_vtable_slot(vt, 27, (void *)hook_dev_create_ib,             (void **)&g_orig_create_ib);
}

/* ---- E1: Direct3DCreate9 -> Direct3DCreate9Ex (lazy d3d9.dll) ---- */
static IDirect3D9 * WINAPI hook_direct3d_create9(UINT sdk_version)
{
    HMODULE h_d3d9 = GetModuleHandleA("d3d9.dll");
    pfn_d3dcreate9ex_t pCreateEx = NULL;
    pfn_d3dcreate9_t   pCreate9  = NULL;

    if (!h_d3d9)
        h_d3d9 = LoadLibraryA("d3d9.dll");

    if (g_d3d_cfg.enable && h_d3d9) {
        pCreateEx = (pfn_d3dcreate9ex_t)(void *)GetProcAddress(h_d3d9, "Direct3DCreate9Ex");
        if (pCreateEx) {
            IDirect3D9Ex *pEx = NULL;
            HRESULT hr = pCreateEx(sdk_version, &pEx);
            if (SUCCEEDED(hr) && pEx) {
                g_d3d9ex_active = 1;
                if (!g_create9_logged++) {
                    SM5_LOGI("d3d9ex", "E1: Direct3DCreate9(0x%X) upgraded -> Direct3DCreate9Ex OK (pD3D9Ex=%p)",
                             sdk_version, (void *)pEx);
                }
                return (IDirect3D9 *)pEx;
            }
            SM5_LOGW("d3d9ex", "E1: Direct3DCreate9Ex failed hr=%08X, falling back to Direct3DCreate9",
                     (unsigned)hr);
        }
    }

    if (h_d3d9)
        pCreate9 = (pfn_d3dcreate9_t)(void *)GetProcAddress(h_d3d9, "Direct3DCreate9");
    return pCreate9 ? pCreate9(sdk_version) : NULL;
}

/* ---- E2: RecreateDeviceAndResources ---- */
static void __attribute__((stdcall, used, noinline))
on_pre_recreate(void *dx9_dev, void *present_desc)
{
    const uint32_t *config;
    int pp_windowed;

    if (!g_d3d_cfg.enable || !g_d3d_cfg.flipex || !dx9_dev || !present_desc)
        return;

    config = *(const uint32_t * const *)((const uint8_t *)dx9_dev + SM5_OFF_DX9DEV_CONFIG);
    pp_windowed = sm5_is_user_ptr((uintptr_t)config) ? (int)config[4] : 0;
    if (pp_windowed) {
        uint32_t *ms_slot = (uint32_t *)((uint8_t *)present_desc + SM5_OFF_PRESDESC_MSAA_SLOT);
        uint32_t *bb_cnt  = (uint32_t *)((uint8_t *)present_desc + SM5_OFF_PRESDESC_BB_COUNT);
        if (*ms_slot != 0u) {
            SM5_LOGI("d3d9ex", "E2a: cleared swapchain MSAA slot %u -> 0 for FLIPEX (battle MSAA unaffected)",
                     (unsigned)*ms_slot);
            *ms_slot = 0u;
        }
        if (*bb_cnt < 2u)
            *bb_cnt = 3u;
    }
}

/* RecreateDeviceAndResources immediately overwrites XMM0 and calls D3D9 COM; 0 live XMM in callers. */
static void __attribute__((naked)) stub_e2a_recreate_entry(void)
{
    __asm__ __volatile__(
        "pushfd\n\t"
        "pushad\n\t"
        "push eax\n\t"
        "push ecx\n\t"
        "call %P[fn]\n\t"
        "popad\n\t"
        "popfd\n\t"
        "jmp  dword ptr [%P[tramp]]\n\t"
        : : [fn]"i"(on_pre_recreate),
            [tramp]"i"(&g_tramp_recreate)
    );
}

static void configure_flipex_pp(D3DPRESENT_PARAMETERS *pp, int *want_flipex)
{
    *want_flipex = 0;
    if (!g_d3d_cfg.flipex || !pp->Windowed)
        return;

    pp->SwapEffect = D3DSWAPEFFECT_FLIPEX;
    if (pp->BackBufferCount < 2u)
        pp->BackBufferCount = 3u;

    if (g_d3d_cfg.flipex_fmt == 1) {
        pp->BackBufferFormat = D3DFMT_A8R8G8B8;
    } else if (g_d3d_cfg.flipex_fmt == 2) {
        pp->BackBufferFormat = D3DFMT_X8R8G8B8;
    } else if (pp->BackBufferFormat != D3DFMT_A8R8G8B8 &&
               pp->BackBufferFormat != D3DFMT_X8R8G8B8 &&
               pp->BackBufferFormat != D3DFMT_A2B10G10R10 &&
               pp->BackBufferFormat != D3DFMT_A16B16G16R16F) {
        pp->BackBufferFormat = D3DFMT_A8R8G8B8;
    }

    pp->MultiSampleType            = D3DMULTISAMPLE_NONE;
    pp->MultiSampleQuality         = 0u;
    pp->Flags                     &= ~(DWORD)D3DPRESENTFLAG_LOCKABLE_BACKBUFFER;
    pp->FullScreen_RefreshRateInHz = 0u;
    /* Always configure INTERVAL_ONE so on_present_ex() can toggle D3DPRESENT_FORCEIMMEDIATE
     * live in all directions (0 <-> 1 <-> 2) without requiring a ResetEx. */
    pp->PresentationInterval       = D3DPRESENT_INTERVAL_ONE;
    *want_flipex = 1;
}

static void build_fullscreen_mode_ex(IDirect3D9Ex *pD3DEx, UINT adapter,
                                     const D3DPRESENT_PARAMETERS *pp,
                                     D3DDISPLAYMODEEX *out_mode)
{
    memset(out_mode, 0, sizeof(*out_mode));
    out_mode->Size             = sizeof(D3DDISPLAYMODEEX);
    out_mode->Width            = pp->BackBufferWidth;
    out_mode->Height           = pp->BackBufferHeight;
    out_mode->RefreshRate      = pp->FullScreen_RefreshRateInHz;
    out_mode->Format           = pp->BackBufferFormat;
    out_mode->ScanLineOrdering = D3DSCANLINEORDERING_PROGRESSIVE;
    if (out_mode->RefreshRate == 0u && pD3DEx) {
        D3DDISPLAYMODEEX cur;
        memset(&cur, 0, sizeof(cur));
        cur.Size = sizeof(cur);
        if (SUCCEEDED(IDirect3D9Ex_GetAdapterDisplayModeEx(pD3DEx, adapter, &cur, NULL)) &&
            cur.RefreshRate != 0u) {
            out_mode->RefreshRate = cur.RefreshRate;
        }
    }
}

static HRESULT __attribute__((stdcall, used, noinline))
on_create_device_ex(IDirect3D9 *pD3D, UINT adapter, D3DDEVTYPE dev_type,
                    HWND hFocusWnd, DWORD behavior_flags,
                    D3DPRESENT_PARAMETERS *pPP, IDirect3DDevice9 **ppDev)
{
    IDirect3D9Ex *pD3DEx = NULL;
    D3DPRESENT_PARAMETERS pp;
    D3DDISPLAYMODEEX fs_mode;
    D3DDISPLAYMODEEX *p_fs_mode = NULL;
    IDirect3DDevice9Ex *pDevEx = NULL;
    int want_flipex = 0;
    HRESULT hr;

    if (!pD3D || !pPP || !ppDev)
        return D3DERR_INVALIDCALL;

    if (!g_d3d_cfg.enable ||
        FAILED(IUnknown_QueryInterface((IUnknown *)pD3D, &k_iid_d3d9ex, (void **)&pD3DEx)) ||
        !pD3DEx) {
        g_d3d9ex_active = 0;
        g_flipex_active = 0;
        hr = IDirect3D9_CreateDevice(pD3D, adapter, dev_type, hFocusWnd,
                                     behavior_flags, pPP, ppDev);
        g_active_dev = (SUCCEEDED(hr) && ppDev) ? *ppDev : NULL;
        return hr;
    }

    pp = *pPP;
    configure_flipex_pp(&pp, &want_flipex);
    if (!pp.Windowed) {
        build_fullscreen_mode_ex(pD3DEx, adapter, &pp, &fs_mode);
        p_fs_mode = &fs_mode;
    }

    hr = IDirect3D9Ex_CreateDeviceEx(pD3DEx, adapter, dev_type, hFocusWnd,
                                     behavior_flags, &pp, p_fs_mode, &pDevEx);
    if (FAILED(hr) && want_flipex) {
        SM5_LOGW("d3d9ex", "E2b: CreateDeviceEx(FLIPEX %ux%u fmt=%d) failed hr=%08X, retrying DISCARD",
                 pp.BackBufferWidth, pp.BackBufferHeight, (int)pp.BackBufferFormat, (unsigned)hr);
        pp = *pPP;
        pp.MultiSampleType    = D3DMULTISAMPLE_NONE;
        pp.MultiSampleQuality = 0u;
        want_flipex = 0;
        hr = IDirect3D9Ex_CreateDeviceEx(pD3DEx, adapter, dev_type, hFocusWnd,
                                         behavior_flags, &pp, NULL, &pDevEx);
    }

    IDirect3D9Ex_Release(pD3DEx);

    if (SUCCEEDED(hr) && pDevEx) {
        UINT lat = (UINT)(g_d3d_cfg.flipex_max_latency < 1 ? 1 :
                          g_d3d_cfg.flipex_max_latency > 3 ? 3 : g_d3d_cfg.flipex_max_latency);
        HRESULT hr_lat = IDirect3DDevice9Ex_SetMaximumFrameLatency(pDevEx, lat);
        *pPP   = pp;
        *ppDev = (IDirect3DDevice9 *)pDevEx;
        g_d3d9ex_active     = 1;
        g_flipex_active     = want_flipex;
        g_active_dev        = (IDirect3DDevice9 *)pDevEx;
        g_flipex_hwnd       = pp.hDeviceWindow ? pp.hDeviceWindow : hFocusWnd;
        g_wnd_destroyed     = 0;
        g_present_hwnd_dead = 0;
        g_skip_logged       = 0;

        hook_device_managed_pool_vtable((IDirect3DDevice9 *)pDevEx);

        SM5_LOGI("d3d9ex", "E2b: CreateDeviceEx OK dev=%p %ux%u win=%d swap=%s fmt=%d cnt=%u int=0x%08X maxLat=%u(hr=%08X)",
                 (void *)pDevEx, pp.BackBufferWidth, pp.BackBufferHeight, (int)pp.Windowed,
                 (pp.SwapEffect == D3DSWAPEFFECT_FLIPEX) ? "FLIPEX" : "OTHER",
                 (int)pp.BackBufferFormat, pp.BackBufferCount,
                 (unsigned)pp.PresentationInterval, (unsigned)lat, (unsigned)hr_lat);
    } else {
        SM5_LOGE("d3d9ex", "E2b: CreateDeviceEx FAILED hr=%08X", (unsigned)hr);
    }
    return hr;
}

static void __attribute__((naked)) stub_e2b_create_device(void)
{
    __asm__ __volatile__(
        "push dword ptr [esi+0xF4]\n\t"
        "call %P[fn]\n\t"
        "jmp  dword ptr [%P[ret]]\n\t"
        : : [fn]"i"(on_create_device_ex),
            [ret]"i"(&g_e2b_resume_va)
    );
}

static HRESULT __attribute__((stdcall, used, noinline))
on_reset_ex(IDirect3DDevice9 *pDev, D3DPRESENT_PARAMETERS *pPP)
{
    IDirect3DDevice9Ex *pDevEx = NULL;
    D3DPRESENT_PARAMETERS pp;
    D3DDISPLAYMODEEX fs_mode;
    D3DDISPLAYMODEEX *p_fs_mode = NULL;
    int want_flipex = 0;
    HRESULT hr;

    if (!pDev || !pPP)
        return D3DERR_INVALIDCALL;

    if (!g_d3d_cfg.enable ||
        FAILED(IUnknown_QueryInterface((IUnknown *)pDev, &k_iid_d3ddev9ex, (void **)&pDevEx)) ||
        !pDevEx) {
        g_flipex_active = 0;
        return IDirect3DDevice9_Reset(pDev, pPP);
    }

    pp = *pPP;
    configure_flipex_pp(&pp, &want_flipex);
    if (!pp.Windowed) {
        IDirect3D9 *pD3D = NULL;
        IDirect3D9Ex *pD3DEx = NULL;
        D3DDEVICE_CREATION_PARAMETERS cp;
        memset(&cp, 0, sizeof(cp));
        IDirect3DDevice9_GetCreationParameters(pDev, &cp);
        if (SUCCEEDED(IDirect3DDevice9_GetDirect3D(pDev, &pD3D)) && pD3D) {
            IUnknown_QueryInterface((IUnknown *)pD3D, &k_iid_d3d9ex, (void **)&pD3DEx);
            IDirect3D9_Release(pD3D);
        }
        build_fullscreen_mode_ex(pD3DEx, cp.AdapterOrdinal, &pp, &fs_mode);
        if (pD3DEx) IDirect3D9Ex_Release(pD3DEx);
        p_fs_mode = &fs_mode;
    }

    hr = IDirect3DDevice9Ex_ResetEx(pDevEx, &pp, p_fs_mode);
    if (FAILED(hr) && want_flipex) {
        SM5_LOGW("d3d9ex", "E2c: ResetEx(FLIPEX %ux%u fmt=%d) failed hr=%08X, retrying DISCARD",
                 pp.BackBufferWidth, pp.BackBufferHeight, (int)pp.BackBufferFormat, (unsigned)hr);
        pp = *pPP;
        pp.MultiSampleType    = D3DMULTISAMPLE_NONE;
        pp.MultiSampleQuality = 0u;
        want_flipex = 0;
        hr = IDirect3DDevice9Ex_ResetEx(pDevEx, &pp, NULL);
    }

    if (SUCCEEDED(hr)) {
        UINT lat = (UINT)(g_d3d_cfg.flipex_max_latency < 1 ? 1 :
                          g_d3d_cfg.flipex_max_latency > 3 ? 3 : g_d3d_cfg.flipex_max_latency);
        HRESULT hr_lat = IDirect3DDevice9Ex_SetMaximumFrameLatency(pDevEx, lat);
        *pPP                = pp;
        g_d3d9ex_active     = 1;
        g_flipex_active     = want_flipex;
        g_active_dev        = pDev;
        if (pp.hDeviceWindow)
            g_flipex_hwnd   = pp.hDeviceWindow;
        g_wnd_destroyed     = 0;
        g_present_hwnd_dead = 0;
        g_skip_logged       = 0;
        hook_device_managed_pool_vtable(pDev);

        SM5_LOGI("d3d9ex", "E2c: ResetEx OK dev=%p %ux%u win=%d swap=%s fmt=%d cnt=%u maxLat=%u(hr=%08X) [vb=%ld ib=%ld t2d=%ld sysFreed=%ld upSurf=%ld upTex=%ld zeroed=%ld uninit=%ld]",
                 (void *)pDev, pp.BackBufferWidth, pp.BackBufferHeight, (int)pp.Windowed,
                 (pp.SwapEffect == D3DSWAPEFFECT_FLIPEX) ? "FLIPEX" : "OTHER",
                 (int)pp.BackBufferFormat, pp.BackBufferCount,
                 (unsigned)lat, (unsigned)hr_lat,
                 (long)g_stat_vb_remap, (long)g_stat_ib_remap,
                 (long)g_stat_tex2d_managed, (long)g_stat_sys_freed,
                 (long)g_stat_up_surface, (long)g_stat_up_texture,
                 (long)g_stat_uninit_zeroed, (long)g_d3d_ex_mtex_uninit);
    } else {
        SM5_LOGE("d3d9ex", "E2c: ResetEx FAILED hr=%08X", (unsigned)hr);
    }

    IDirect3DDevice9Ex_Release(pDevEx);
    return hr;
}

static void __attribute__((naked)) stub_e2c_reset(void)
{
    __asm__ __volatile__(
        "lea  edx, [esp+0x78]\n\t"
        "push edx\n\t"
        "push ecx\n\t"
        "call %P[fn]\n\t"
        "jmp  dword ptr [%P[ret]]\n\t"
        : : [fn]"i"(on_reset_ex),
            [ret]"i"(&g_e2c_resume_va)
    );
}

/* ---- E4: PresentEx + S_PRESENT_OCCLUDED + shutdown skip + RT0 re-bind ---- */
static int is_shutting_down_fast(void)
{
    if (g_wnd_destroyed || g_present_hwnd_dead)
        return 1;
    if (g_va.platform.dat_global_state) {
        const volatile uint8_t *gs = (const volatile uint8_t *)g_va.platform.dat_global_state;
        return gs[SM5_OFF_GS_EXIT_REQ] != 0u || gs[SM5_OFF_GS_WM_DESTROYED] != 0u;
    }
    return 0;
}

static HRESULT __attribute__((stdcall, used, noinline))
on_present_ex(IDirect3DDevice9 *pDev, const RECT *pSrc, const RECT *pDst,
              HWND hWnd, const RGNDATA *pDirty)
{
    HRESULT hr;
    DWORD flags;

    if (!pDev)
        return D3DERR_INVALIDCALL;

    if (!g_d3d9ex_active || pDev != g_active_dev)
        return IDirect3DDevice9_Present(pDev, pSrc, pDst, hWnd, pDirty);

    if (g_flipex_active && g_d3d_cfg.shutdown_skip && is_shutting_down_fast()) {
        if (!g_skip_logged++)
            SM5_LOGI("d3d9ex", "E4a: skipped PresentEx during shutdown (wndDest=%d dead=%d)",
                     g_wnd_destroyed, g_present_hwnd_dead);
        return D3D_OK;
    }

    flags = (g_flipex_active && !flipex_want_vsync_now()) ? D3DPRESENT_FORCEIMMEDIATE : 0u;
    if (g_flipex_active) {
        hr = IDirect3DDevice9Ex_PresentEx((IDirect3DDevice9Ex *)pDev,
                                          NULL, NULL, hWnd, NULL, flags);
    } else {
        hr = IDirect3DDevice9Ex_PresentEx((IDirect3DDevice9Ex *)pDev,
                                          pSrc, pDst, hWnd, pDirty, flags);
    }

    if (hr == HR_INVALID_WINDOW_HANDLE && g_flipex_active && g_d3d_cfg.shutdown_skip) {
        g_present_hwnd_dead = 1;
        if (!g_skip_logged++)
            SM5_LOGI("d3d9ex", "E4a: PresentEx returned 0x80070578 (dead HWND), latching shutdown skip");
        return D3D_OK;
    }
    if (hr == S_PRESENT_OCCLUDED || hr == S_PRESENT_MODE_CHANGED) {
        if (!g_occluded_logged++)
            SM5_LOGI("d3d9ex", "E4a: PresentEx non-fatal status 0x%08X handled", (unsigned)hr);
        return D3D_OK;
    }
    if (hr == D3DERR_DEVICEHUNG) {
        SM5_LOGW("d3d9ex", "E4a: PresentEx returned D3DERR_DEVICEHUNG");
        return D3DERR_DEVICELOST;
    }
    return hr;
}

static void __attribute__((naked)) stub_e4a_present(void)
{
    __asm__ __volatile__(
        "push eax\n\t"
        "push ecx\n\t"
        "call %P[fn]\n\t"
        "jmp  dword ptr [%P[ret]]\n\t"
        : : [fn]"i"(on_present_ex),
            [ret]"i"(&g_e4a_resume_va)
    );
}

static void __attribute__((stdcall, used, noinline))
on_post_present_rebind(void *dx9_dev)
{
    IDirect3DDevice9 *pDev;
    uint32_t *bb_set, *bb0_wrap, *bound_rt;
    IDirect3DSurface9 *bb0_surf;

    if (!dx9_dev) return;
    if (g_d3d_cfg.shutdown_skip && is_shutting_down_fast()) return;

    pDev   = *(IDirect3DDevice9 * const *)((const uint8_t *)dx9_dev + SM5_OFF_DX9DEV_ID3DDEV);
    bb_set = *(uint32_t * const *)((const uint8_t *)dx9_dev + SM5_OFF_DX9DEV_BB_SET);
    if (!pDev || !bb_set) return;

    bb0_wrap = (uint32_t *)(uintptr_t)bb_set[3];
    if (!bb0_wrap) return;
    bb0_surf = (IDirect3DSurface9 *)(uintptr_t)bb0_wrap[2];
    if (!bb0_surf) return;

    IDirect3DDevice9_SetRenderTarget(pDev, 0, bb0_surf);

    bound_rt = *(uint32_t * const *)((const uint8_t *)dx9_dev + SM5_OFF_DX9DEV_BOUND_RT);
    if (bound_rt)
        bound_rt[3] = (uint32_t)(uintptr_t)bb0_wrap;

    if (!g_rebind_logged++)
        SM5_LOGI("d3d9ex", "E4b: FLIPEX post-PresentEx RT0 re-bind active (bb0=%p)", (void *)bb0_surf);
}

/* Jumps directly to PresentFrame epilogue (0x6285C6); 0 live XMM locally or in callers. */
static void __attribute__((naked)) stub_e4b_post_present(void)
{
    __asm__ __volatile__(
        "cmp  dword ptr [%P[en]], 0\n\t"
        "jz   1f\n\t"
        "push esi\n\t"
        "call %P[fn]\n\t"
        "1:\n\t"
        "jmp  dword ptr [%P[tail]]\n\t"
        : : [en]"i"(&g_flipex_active),
            [fn]"i"(on_post_present_rebind),
            [tail]"i"(&g_e4b_tail_va)
    );
}

/* ---- Installation ---- */
static int apply_d3d9ex_patches(void)
{
    int count = 0;

    if (!g_d3d_cfg.enable)
        return 0;

    ensure_tex_cs();
    g_e2b_resume_va = g_va.d3d.va_e2b_resume;
    g_e2c_resume_va = g_va.d3d.va_e2c_resume;
    g_e4a_resume_va = g_va.d3d.va_e4a_resume;
    g_e4b_tail_va   = g_va.d3d.va_e4b_tail;

    /* Gate D3D9Ex upgrade on all core VAs (E1 + E2b + E2c + E4a) being populated.
     * Upgrading Direct3DCreate9 -> Direct3DCreate9Ex without E2b (MANAGED pool vtable
     * remap) causes every D3DPOOL_MANAGED resource creation to fail with D3DERR_INVALIDCALL. */
    if (!g_va.d3d.va_e1_create9_thunk ||
        !g_va.d3d.va_e2b_create_dev   || !g_e2b_resume_va ||
        !g_va.d3d.va_e2c_reset_dev    || !g_e2c_resume_va ||
        !g_va.d3d.va_e4a_present_call || !g_e4a_resume_va) {
        SM5_LOGW("d3d9ex", "Incomplete D3D9Ex VA profile (missing E1/E2b/E2c/E4a); staying on stock D3D9");
        return 0;
    }

    if (!(g_installed_mask & (1u << 0)) && g_va.d3d.va_e1_create9_thunk) {
        const uint8_t *p = (const uint8_t *)g_va.d3d.va_e1_create9_thunk;
        if (!sm5_is_user_ptr(g_va.d3d.va_e1_create9_thunk) || p[0] != 0xFFu || p[1] != 0x25u) {
            SM5_LOGE("d3d9ex", "[E1 Direct3DCreate9Ex] expected FF 25 jmp at 0x%08X",
                     (unsigned)g_va.d3d.va_e1_create9_thunk);
        } else if (sm5_hook_verify_iat_slot(g_va.d3d.va_e1_create9_thunk, 2u,
                                            g_va.d3d.iat_direct3d_create9, "E1 Direct3DCreate9Ex") &&
                   sm5_hook_install_replace(g_va.d3d.va_e1_create9_thunk,
                                            NULL, NULL, 0u,
                                            (void *)hook_direct3d_create9, "E1 Direct3DCreate9Ex")) {
            g_installed_mask |= (1u << 0);
            count++;
        }
    }
    if (!(g_installed_mask & (1u << 1)) && g_va.d3d.fn_recreate_dev_res) {
        if (sm5_hook_install_detour(g_va.d3d.fn_recreate_dev_res,
                                    k_exp_e2a_recreate, NULL, 6u,
                                    (void *)stub_e2a_recreate_entry, &g_tramp_recreate,
                                    "E2a PreRecreate")) {
            g_installed_mask |= (1u << 1);
            count++;
        }
    }
    if (!(g_installed_mask & (1u << 2)) && g_va.d3d.va_e2b_create_dev && g_e2b_resume_va) {
        if (sm5_hook_install_replace(g_va.d3d.va_e2b_create_dev,
                                     k_exp_e2b_createdev, NULL, 9u,
                                     (void *)stub_e2b_create_device, "E2b CreateDeviceEx")) {
            g_installed_mask |= (1u << 2);
            count++;
        }
    }
    if (!(g_installed_mask & (1u << 3)) && g_va.d3d.va_e2c_reset_dev && g_e2c_resume_va) {
        if (sm5_hook_install_replace(g_va.d3d.va_e2c_reset_dev,
                                     k_exp_e2c_reset, NULL, 13u,
                                     (void *)stub_e2c_reset, "E2c ResetEx")) {
            g_installed_mask |= (1u << 3);
            count++;
        }
    }
    if (!(g_installed_mask & (1u << 4)) && g_va.d3d.va_e4a_present_call && g_e4a_resume_va) {
        if (sm5_hook_install_replace(g_va.d3d.va_e4a_present_call,
                                     k_exp_e4a_present, NULL, 9u,
                                     (void *)stub_e4a_present, "E4a PresentEx")) {
            g_installed_mask |= (1u << 4);
            count++;
        }
    }
    if (!(g_installed_mask & (1u << 5)) && g_va.d3d.va_e4b_post_present && g_e4b_tail_va) {
        if (sm5_hook_verify_rel32_target(g_va.d3d.va_e4b_post_present, 0xE9u, g_e4b_tail_va) &&
            sm5_hook_install_replace(g_va.d3d.va_e4b_post_present,
                                     k_exp_e4b_postpres, k_msk_e4b_postpres, 5u,
                                     (void *)stub_e4b_post_present, "E4b PostPresentRT0")) {
            g_installed_mask |= (1u << 5);
            count++;
        }
    }

    return count;
}

int d3d_ex_early_init(void)
{
    if (!g_d3d_cfg.enable)
        return 0;
    return apply_d3d9ex_patches();
}

int d3d_ex_install(int need_present_hook)
{
    int total = 0, bit;

    if (g_d3d_cfg.enable) {
        apply_d3d9ex_patches();
        for (bit = 0; bit < 6; bit++) {
            if (g_installed_mask & (1u << bit))
                total++;
        }
        SM5_LOGI("d3d9ex", "Active: %d/6 patches (flipex=%d vsync=%s fmt=%s maxLat=%d)",
                 total, g_d3d_cfg.flipex,
                 ((unsigned)g_d3d_cfg.flipex_vsync < 3u) ? k_vsync_names[g_d3d_cfg.flipex_vsync] : "?",
                 ((unsigned)g_d3d_cfg.flipex_fmt < 3u)   ? k_fmt_names[g_d3d_cfg.flipex_fmt]     : "?",
                 g_d3d_cfg.flipex_max_latency);
    } else {
        SM5_LOGI("d3d9ex", "Disabled by config (D3D.D3D9Ex=0)");
    }

    /* Install unified PresentFrame entry hook (Screenshot / Overlay / Alt+Enter). */
    if (need_present_hook && !g_tramp_present && g_va.d3d.fn_present_frame) {
        if (sm5_hook_install_detour(g_va.d3d.fn_present_frame,
                                    k_exp_present_entry, NULL, 6u,
                                    (void *)stub_present_entry, &g_tramp_present,
                                    "D3D PresentFrameEntry")) {
            total++;
            SM5_LOGI("d3d9ex", "Unified PresentFrame entry hook active (Screenshot -> Overlay -> PresentEx)");
        }
    }

    return total;
}
