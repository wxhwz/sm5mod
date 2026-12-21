/* ============================================================================
 * win_window.c - DPI Awareness, Multi-Codepage Unicode Window (W1-W8),
 *                Borderless Fullscreen (B1-B3) & Instant Alt+Enter Toggle
 * ============================================================================ */
#ifndef COBJMACROS
#define COBJMACROS
#endif

#include "win_window.h"
#include "win_ime.h"
#include "win_input.h"
#include "d3d/d3d_ex.h"
#include "d3d/d3d_screenshot.h"
#include "ui/ui_resolution.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"
#include "sm5_exe_detect.h"
#include <d3d9.h>
#include <string.h>

#ifndef WM_DEVICECHANGE
#define WM_DEVICECHANGE 0x0219u
#endif

static const uint8_t k_exp_b1_mov8c[6] = { 0x89, 0x8F, 0x8C, 0x00, 0x00, 0x00 };
/* RG_App_WndProc_R169 (TW: 0x407C50 / EN: 0x407C90): push ebx; mov ebx,[esp+8]; push esi */
static const uint8_t k_exp_wndproc[6]  = { 0x53, 0x8B, 0x5C, 0x24, 0x08, 0x56 };

typedef LRESULT (CALLBACK *pfn_wndproc_t)(HWND, UINT, WPARAM, LPARAM);

/* ---- Parameters ---- */
static struct {
    int unicode_window;
    int borderless;
    int alt_enter;
} g_win_cfg = { 1, 1, 1 };

static volatile int g_borderless_rt = 1;

static void on_borderless_changed(const sm5_param_t *p)
{
    (void)p;
    g_borderless_rt = g_win_cfg.borderless ? 1 : 0;
}

static void on_alt_enter_changed(const sm5_param_t *p)
{
    (void)p;
    win_input_set_alt_enter_filter(g_win_cfg.alt_enter);
}

static const sm5_param_t k_win_params[] = {
    { "Platform", "UnicodeWindow", "SM5RES_UNICODE", "Unicode Window & Dialogs",
      "Convert game ANSI strings (via EXE codepage) to UTF-16 for title & MessageBox",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_win_cfg.unicode_window,
      0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Platform", "Borderless", "SM5RES_BORDERLESS", "Borderless Fullscreen",
      "Keep D3D9 in windowed presentation for instant Alt+Tab, MPO & G-SYNC",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_win_cfg.borderless,
      0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, on_borderless_changed },
    { "Platform", "AltEnter", "SM5RES_ALT_ENTER", "Instant Alt+Enter Toggle",
      "Toggle borderless fullscreen <-> windowed with zero ResetEx",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_win_cfg.alt_enter,
      0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, on_alt_enter_changed },
};

/* ---- Runtime state ---- */
static int           g_dpi_aware_enabled = 1;
static int           g_dpi_method        = 0;
static int           g_wndproc_installed = 0;
static pfn_wndproc_t g_orig_wndproc      = NULL;
static int           g_uni_installed     = 0;
static int           g_uni_ok_count      = 0;
static int           g_defwnd_ok_count   = 0;
static volatile int  g_w1_regclass_called= 0;
static volatile int  g_win_title_fixed   = 0;
static int           g_b1_b3_installed   = 0;
static int           g_borderless_applied= 0;
static uintptr_t     g_b1_resume_va      = 0u;

static volatile LONG g_alt_enter_busy      = 0;
static volatile LONG g_wm_destroying       = 0;
static DWORD         g_alt_enter_last_tick = 0u;

void win_window_register_params(void)
{
    sm5_param_register_list(k_win_params, SM5_ARRAY_LEN(k_win_params));
}

int win_get_borderless(void)
{
    return g_borderless_rt ? 1 : 0;
}

int win_get_alt_enter_enabled(void)
{
    return g_win_cfg.alt_enter ? 1 : 0;
}

/* ---- Engine GlobalState helpers ---- */
void *win_get_global_state(void)
{
    typedef void *(__cdecl *pfn_get_gs_t)(void);
    if (g_va.platform.fn_global_state_get)
        return ((pfn_get_gs_t)g_va.platform.fn_global_state_get)();
    return (void *)g_va.platform.dat_global_state;
}

char win_call_toggle_fullscreen(void *gs)
{
    uintptr_t fn = g_va.platform.fn_toggle_fullscreen;
    unsigned char ret = 0;
    if (!fn || !gs)
        return 0;
    __asm__ __volatile__(
        "call %[fn]\n\t"
        : "=a"(ret)
        : [fn]"r"(fn), "D"(gs)
        : "ecx", "edx", "memory", "cc",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7"
    );
    return (char)ret;
}

char win_call_reset_video_mode(void *gs)
{
    typedef char (__stdcall *pfn_reset_t)(void *);
    if (!g_va.platform.fn_reset_video_mode || !gs)
        return 0;
    return ((pfn_reset_t)g_va.platform.fn_reset_video_mode)(gs);
}

void win_call_center_window(void *gs, int w, int h, UINT flags)
{
    typedef void (__stdcall *pfn_center_t)(void *, int, int, UINT);
    if (!g_va.platform.fn_center_window || !gs)
        return;
    ((pfn_center_t)g_va.platform.fn_center_window)(gs, w, h, flags);
}

/* ---- DPI awareness ---- */
typedef BOOL    (WINAPI *pfn_set_dpi_ctx_t)(HANDLE);
typedef HRESULT (WINAPI *pfn_get_dpi_aw_t)(HANDLE, int *);

void win_set_dpi_aware_enabled(int enabled)
{
    g_dpi_aware_enabled = enabled ? 1 : 0;
}

int win_enable_dpi_aware(void)
{
    char env_buf[16];
    HMODULE u32;

    if (!g_dpi_aware_enabled)
        return 0;
    if (g_dpi_method > 0)
        return g_dpi_method;
    if (GetEnvironmentVariableA("SM5RES_DPI", env_buf, sizeof(env_buf)) > 0 && env_buf[0] == '0')
        return 0;

    u32 = GetModuleHandleA("user32.dll");
    if (u32) {
        pfn_set_dpi_ctx_t pSetCtx =
            (pfn_set_dpi_ctx_t)(void *)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (pSetCtx) {
            if (pSetCtx((HANDLE)(INT_PTR)-4)) { g_dpi_method = 4; return 4; }
            if (GetLastError() == ERROR_ACCESS_DENIED) { g_dpi_method = 2; return 2; }
            if (pSetCtx((HANDLE)(INT_PTR)-3)) { g_dpi_method = 3; return 3; }
        }
    }
    if (SetProcessDPIAware()) {
        g_dpi_method = 1;
        return 1;
    }
    g_dpi_method = -1;
    return -1;
}

static int query_dpi_awareness(void)
{
    HMODULE shcore = LoadLibraryA("shcore.dll");
    int aw = -1;
    if (shcore) {
        pfn_get_dpi_aw_t pGet =
            (pfn_get_dpi_aw_t)(void *)GetProcAddress(shcore, "GetProcessDpiAwareness");
        if (pGet)
            pGet(GetCurrentProcess(), &aw);
        FreeLibrary(shcore);
    }
    return aw;
}

/* ---- Codepage-aware ANSI -> UTF-16 ---- */
static UINT get_exe_codepage(void)
{
    const sm5_exe_info_t *exe = sm5_exe_get_info();
    if (exe && exe->profile && exe->profile->ansi_codepage != 0u)
        return (UINT)exe->profile->ansi_codepage;
    return 950u;
}

static int exe_ansi_to_wide(const char *src, WCHAR *dst, int cap)
{
    int n;
    if (!dst || cap <= 0) return 0;
    dst[0] = 0;
    if (!src) return 0;
    n = MultiByteToWideChar(get_exe_codepage(), 0, src, -1, dst, cap);
    if (n <= 0)
        n = MultiByteToWideChar(CP_ACP, 0, src, -1, dst, cap);
    dst[cap - 1] = 0;
    return n;
}

/* ---- Cursor unlock <-> ClipCursor sync (called from win_input_set_overlay_capture) ---- */
void win_window_on_cursor_unlock_changed(int unlocked)
{
    if (unlocked || InterlockedCompareExchange(&g_wm_destroying, 0, 0) != 0) {
        ClipCursor(NULL);
        return;
    }
    if (g_borderless_rt && g_va.platform.dat_global_state) {
        const uint8_t *gs = (const uint8_t *)g_va.platform.dat_global_state;
        HWND hWnd = *(HWND *)(g_va.platform.dat_global_state + SM5_OFF_GS_HWND);
        if (gs[SM5_OFF_GS_EXIT_REQ] == 0u && gs[SM5_OFF_GS_WM_DESTROYED] == 0u &&
            hWnd && IsWindow(hWnd) && GetForegroundWindow() == hWnd &&
            gs[SM5_OFF_GS_WINDOWED_LOGICAL] == 0u && gs[SM5_OFF_GS_CLIP_CURSOR] != 0u) {
            RECT rc;
            if (GetWindowRect(hWnd, &rc))
                ClipCursor(&rc);
        }
    }
}

/* ---- Unified WndProc 5-level dispatcher (Phase 7A) ---- */
static int dispatch_wndmsg(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT *out_res)
{
    /* Level 1: System lifecycle & focus hygiene (always runs, never intercepted by overlay) */
    if (msg == WM_DESTROY) {
        InterlockedExchange(&g_wm_destroying, 1);
        ClipCursor(NULL);
        if (hWnd && GetCapture() == hWnd)
            ReleaseCapture();
        d3d_ex_on_window_destroy(hWnd);
        win_ime_on_window_destroy();
        win_input_notify_overlay_sys(hWnd, msg, wp, lp);
        return 0;
    }

    if (msg == WM_CLOSE) {
        ClipCursor(NULL);
        if (hWnd && GetCapture() == hWnd)
            ReleaseCapture();
        win_input_notify_overlay_sys(hWnd, msg, wp, lp);
        return 0;
    }

    if (msg == WM_KILLFOCUS ||
        (msg == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE)) {
        win_input_on_focus_lost();
    }

    if (msg == WM_ACTIVATE && g_borderless_rt) {
        if (LOWORD(wp) == WA_INACTIVE || win_input_is_cursor_unlocked() ||
            InterlockedCompareExchange(&g_wm_destroying, 0, 0) != 0) {
            ClipCursor(NULL);
        } else if (hWnd && IsWindow(hWnd) && g_va.platform.dat_global_state) {
            const uint8_t *gs = (const uint8_t *)g_va.platform.dat_global_state;
            if (gs[SM5_OFF_GS_EXIT_REQ] == 0u && gs[SM5_OFF_GS_WM_DESTROYED] == 0u &&
                gs[SM5_OFF_GS_WINDOWED_LOGICAL] == 0u && gs[SM5_OFF_GS_CLIP_CURSOR] != 0u) {
                RECT rc;
                if (GetWindowRect(hWnd, &rc))
                    ClipCursor(&rc);
            }
        }
    }

    if (msg == WM_DEVICECHANGE) {
        win_input_on_device_change();
    }

    if (msg == WM_KILLFOCUS || msg == WM_ACTIVATE || msg == WM_DEVICECHANGE) {
        win_input_notify_overlay_sys(hWnd, msg, wp, lp);
    }

    if (win_ime_on_wndmsg(hWnd, msg, wp, lp, out_res))
        return 1;

    /* Level 2: Cursor unlock (keep standard arrow cursor visible over client area) */
    if (msg == WM_SETCURSOR && LOWORD(lp) == HTCLIENT && win_input_is_cursor_unlocked()) {
        SetCursor(LoadCursorW(NULL, MAKEINTRESOURCEW(32512))); /* IDC_ARROW */
        if (out_res) *out_res = TRUE;
        return 1;
    }

    /* Always let system close (Alt+F4 / SC_CLOSE) pass to orig WndProc -> DefWindowProcW -> WM_CLOSE,
     * even when overlay is open, hovered, text-focused, in StageTable, or recording a hotkey. */
    if ((msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) &&
        wp == VK_F4 && (lp & 0x20000000u) != 0u &&
        (GetKeyState(VK_CONTROL) & 0x8000) == 0) {
        if (msg == WM_SYSKEYDOWN && (lp & 0x40000000u) == 0u &&
            hWnd && GetCapture() == hWnd) {
            ReleaseCapture();
        }
        return 0;
    }
    if (msg == WM_SYSCOMMAND && (wp & 0xFFF0u) == SC_CLOSE) {
        ClipCursor(NULL);
        if (hWnd && GetCapture() == hWnd)
            ReleaseCapture();
        return 0;
    }

    /* Level 3: Overlay exclusive state (e.g. hotkey capture modal; preempts global hotkeys) */
    if (win_input_is_overlay_exclusive()) {
        if (win_input_dispatch_overlay_wndmsg(hWnd, msg, wp, lp, out_res))
            return 1;
    }

    /* Level 4: Global always-active system hotkeys (Overlay toggle -> Alt+Enter -> Screenshot) */
    if (win_input_dispatch_overlay_toggle(msg, wp, lp)) {
        if (out_res) *out_res = 0;
        return 1;
    }

    if (g_win_cfg.alt_enter && d3d_ex_is_present_hooked()) {
        if (msg == WM_SYSKEYDOWN && wp == VK_RETURN && (lp & 0x20000000u) != 0u) {
            DWORD now = GetTickCount();
            unsigned int bit = (lp & 0x01000000u) ? 2u : 1u;
            win_input_note_alt_enter_swallow(bit, now + 120u);
            if ((lp & 0x40000000u) == 0u && (now - g_alt_enter_last_tick >= 250u)) {
                g_alt_enter_last_tick = now;
                d3d_ex_request_present_work(D3D_PRESENT_WORK_ALT_ENTER);
            }
            if (out_res) *out_res = 0;
            return 1;
        }
        if ((msg == WM_KEYUP || msg == WM_SYSKEYUP) && wp == VK_RETURN) {
            unsigned int bit = (lp & 0x01000000u) ? 2u : 1u;
            if (win_input_consume_fb_enter_up(bit)) {
                if (out_res) *out_res = 0;
                return 1;
            }
        }
        if (msg == WM_SYSCHAR && wp == VK_RETURN) {
            if (out_res) *out_res = 0;
            return 1;
        }
        if (msg == WM_SYSCOMMAND && (wp & 0xFFF0u) == SC_KEYMENU && lp == VK_RETURN) {
            if (out_res) *out_res = 0;
            return 1;
        }
    }

    d3d_screenshot_on_wndmsg(msg, wp, lp);

    /* Level 5: Overlay regular mouse/key consume; else module hotkeys + D1 fallback + game */
    if (!win_input_is_overlay_exclusive() &&
        win_input_dispatch_overlay_wndmsg(hWnd, msg, wp, lp, out_res)) {
        return 1;
    }

    win_input_dispatch_hotkeys(msg, wp, lp);

    if (win_input_is_fallback_active()) {
        if (msg == WM_KEYDOWN || msg == WM_KEYUP ||
            msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) {
            win_input_on_wnd_key(msg, wp, lp);
        }
    }

    return 0;
}

static LRESULT CALLBACK hook_app_wndproc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp)
{
    LRESULT res = 0;
    if (dispatch_wndmsg(hWnd, msg, wp, lp, &res))
        return res;
    if (g_orig_wndproc)
        return g_orig_wndproc(hWnd, msg, wp, lp);
    return DefWindowProcW(hWnd, msg, wp, lp);
}

static int install_wndproc_hook(void)
{
    if (g_wndproc_installed)
        return 1;
    if (!g_va.platform.fn_wndproc)
        return 0;
    if (sm5_hook_install_detour(g_va.platform.fn_wndproc,
                                k_exp_wndproc, NULL, 6u,
                                (void *)hook_app_wndproc,
                                (void **)&g_orig_wndproc,
                                "WndProc EntryDetour")) {
        g_wndproc_installed = 1;
        return 1;
    }
    return 0;
}

/* ---- W1-W8 Win32 Unicode Window Hooks ---- */
static ATOM WINAPI hook_register_class_ex_a(const WNDCLASSEXA *a)
{
    WNDCLASSEXW w;
    WCHAR wcls[256], wmenu[256];

    g_w1_regclass_called = 1;
    win_enable_dpi_aware();
    win_ime_before_create_window();
    if (!a) return 0;

    memset(&w, 0, sizeof(w));
    w.cbSize        = sizeof(w);
    w.style         = a->style;
    w.lpfnWndProc   = a->lpfnWndProc;
    w.cbClsExtra    = a->cbClsExtra;
    w.cbWndExtra    = a->cbWndExtra;
    w.hInstance     = a->hInstance;
    w.hIcon         = a->hIcon;
    w.hCursor       = a->hCursor;
    w.hbrBackground = a->hbrBackground;
    w.hIconSm       = a->hIconSm;

    if (a->lpszMenuName && ((ULONG_PTR)a->lpszMenuName >> 16) != 0) {
        exe_ansi_to_wide(a->lpszMenuName, wmenu, (int)SM5_ARRAY_LEN(wmenu));
        w.lpszMenuName = wmenu;
    } else {
        w.lpszMenuName = (LPCWSTR)a->lpszMenuName;
    }

    if (a->lpszClassName && ((ULONG_PTR)a->lpszClassName >> 16) != 0) {
        exe_ansi_to_wide(a->lpszClassName, wcls, (int)SM5_ARRAY_LEN(wcls));
        w.lpszClassName = wcls;
    } else {
        w.lpszClassName = (LPCWSTR)a->lpszClassName;
    }
    return RegisterClassExW(&w);
}

static HWND WINAPI hook_create_window_ex_a(
    DWORD dwExStyle, LPCSTR lpClassName, LPCSTR lpWindowName, DWORD dwStyle,
    int X, int Y, int nWidth, int nHeight,
    HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, LPVOID lpParam)
{
    WCHAR wcls[256], wtitle[256];
    LPCWSTR pcls = NULL, ptitle = NULL;
    HWND hwnd;

    win_enable_dpi_aware();
    win_ime_before_create_window();
    if (lpClassName) {
        if (((ULONG_PTR)lpClassName >> 16) != 0) {
            exe_ansi_to_wide(lpClassName, wcls, (int)SM5_ARRAY_LEN(wcls));
            pcls = wcls;
        } else {
            pcls = (LPCWSTR)lpClassName;
        }
    }
    if (lpWindowName) {
        exe_ansi_to_wide(lpWindowName, wtitle, (int)SM5_ARRAY_LEN(wtitle));
        ptitle = wtitle;
    }
    hwnd = CreateWindowExW(dwExStyle, pcls, ptitle, dwStyle,
                           X, Y, nWidth, nHeight,
                           hWndParent, hMenu, hInstance, lpParam);
    if (!hwnd && !g_w1_regclass_called && lpClassName &&
        ((ULONG_PTR)lpClassName >> 16) != 0) {
        /* Defensive fallback for packed-EXE startup race where RegisterClassExA
         * executed before W1 was installed and registered a non-ASCII class under CP_ACP. */
        hwnd = CreateWindowExA(dwExStyle, lpClassName, lpWindowName, dwStyle,
                               X, Y, nWidth, nHeight,
                               hWndParent, hMenu, hInstance, lpParam);
    }
    if (hwnd && !IsWindowUnicode(hwnd)) {
        /* If RegisterClassExA ran before W1 was installed on an ASCII class name
         * (e.g. "SangokuMusou5PC"), CreateWindowExW still creates an ANSI HWND.
         * Upgrade WndProc and title immediately so W5-W8 DefWindowProcW matches. */
        if (g_va.platform.fn_wndproc &&
            (uintptr_t)GetWindowLongA(hwnd, GWL_WNDPROC) == g_va.platform.fn_wndproc) {
            SetWindowLongW(hwnd, GWL_WNDPROC, (LONG)(LONG_PTR)g_va.platform.fn_wndproc);
        }
        if (ptitle)
            SetWindowTextW(hwnd, ptitle);
        g_win_title_fixed = 1;
        SM5_LOGW("window", "W2: ANSI class race -> upgraded HWND=%08X to Unicode (isUni=%d)",
                 (unsigned)(uintptr_t)hwnd, (int)IsWindowUnicode(hwnd));
    }
    if (hwnd) {
        InterlockedExchange(&g_wm_destroying, 0);
        win_ime_attach_window(hwnd, "CreateWindow");
    }
    return hwnd;
}

static int WINAPI hook_message_box_a(HWND hWnd, LPCSTR lpText, LPCSTR lpCaption, UINT uType)
{
    WCHAR wtext[1024], wcap[256];
    LPCWSTR pt = NULL, pc = NULL;

    if (lpText) {
        exe_ansi_to_wide(lpText, wtext, (int)SM5_ARRAY_LEN(wtext));
        pt = wtext;
    }
    if (lpCaption) {
        exe_ansi_to_wide(lpCaption, wcap, (int)SM5_ARRAY_LEN(wcap));
        pc = wcap;
    }
    return MessageBoxW(hWnd, pt, pc, uType);
}

static LRESULT CALLBACK hook_def_window_proc_w(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (SM5_UNLIKELY(!g_wndproc_installed)) {
        LRESULT res = 0;
        if (dispatch_wndmsg(hWnd, msg, wp, lp, &res))
            return res;
    }
    return DefWindowProcW(hWnd, msg, wp, lp);
}

static int install_unicode_hooks(void)
{
    int ok = 0, dw_ok = 0;

    if (g_uni_installed)
        return g_uni_ok_count;
    if (!g_win_cfg.unicode_window)
        return 0;

    if (g_va.platform.va_call_defwnd_1)
        dw_ok += sm5_hook_patch_iat_call6(g_va.platform.va_call_defwnd_1, (void *)hook_def_window_proc_w,
                                          g_va.platform.iat_defwnd_a, "W5 DefWindowProcW#1");
    if (g_va.platform.va_call_defwnd_2)
        dw_ok += sm5_hook_patch_iat_call6(g_va.platform.va_call_defwnd_2, (void *)hook_def_window_proc_w,
                                          g_va.platform.iat_defwnd_a, "W6 DefWindowProcW#2");
    if (g_va.platform.va_call_defwnd_3)
        dw_ok += sm5_hook_patch_iat_call6(g_va.platform.va_call_defwnd_3, (void *)hook_def_window_proc_w,
                                          g_va.platform.iat_defwnd_a, "W7 DefWindowProcW#3");
    if (g_va.platform.va_call_defwnd_4)
        dw_ok += sm5_hook_patch_iat_call6(g_va.platform.va_call_defwnd_4, (void *)hook_def_window_proc_w,
                                          g_va.platform.iat_defwnd_a, "W8 DefWindowProcW#4");
    g_defwnd_ok_count = dw_ok;

    if (dw_ok == 4) {
        if (g_va.platform.va_call_regclass)
            ok += sm5_hook_patch_iat_call6(g_va.platform.va_call_regclass, (void *)hook_register_class_ex_a,
                                           g_va.platform.iat_regclass_a, "W1 RegisterClassExW");
        if (g_va.platform.va_call_createwnd)
            ok += sm5_hook_patch_iat_call6(g_va.platform.va_call_createwnd, (void *)hook_create_window_ex_a,
                                           g_va.platform.iat_createwnd_a, "W2 CreateWindowExW");
    }
    if (g_va.platform.va_call_msgbox_snd)
        ok += sm5_hook_patch_iat_call6(g_va.platform.va_call_msgbox_snd, (void *)hook_message_box_a,
                                       g_va.platform.iat_msgbox_a, "W3 MessageBoxW(audio)");
    if (g_va.platform.va_call_msgbox_ext)
        ok += sm5_hook_patch_iat_call6(g_va.platform.va_call_msgbox_ext, (void *)hook_message_box_a,
                                       g_va.platform.iat_msgbox_a, "W4 MessageBoxW(exit)");
    ok += dw_ok;

    g_uni_ok_count  = ok;
    g_uni_installed = 1;
    return ok;
}

void win_fixup_existing_window(int use_timeout)
{
    HWND hwnd;
    WCHAR wtitle[256];

    if (g_win_title_fixed || !g_win_cfg.unicode_window || g_defwnd_ok_count != 4)
        return;
    if (!g_va.platform.dat_global_state)
        return;

    hwnd = *(HWND *)(g_va.platform.dat_global_state + SM5_OFF_GS_HWND);
    if (!hwnd || !IsWindow(hwnd))
        return;
    if (IsWindowUnicode(hwnd)) {
        g_win_title_fixed = 1;
        return;
    }
    if (g_va.platform.fn_wndproc &&
        (uintptr_t)GetWindowLongA(hwnd, GWL_WNDPROC) == g_va.platform.fn_wndproc) {
        SetWindowLongW(hwnd, GWL_WNDPROC, (LONG)(LONG_PTR)g_va.platform.fn_wndproc);
    }
    if (g_va.platform.dat_app_title) {
        exe_ansi_to_wide((const char *)g_va.platform.dat_app_title, wtitle,
                         (int)SM5_ARRAY_LEN(wtitle));
        if (use_timeout) {
            DWORD_PTR res = 0;
            SendMessageTimeoutW(hwnd, WM_SETTEXT, 0, (LPARAM)wtitle,
                                SMTO_ABORTIFHUNG, 2000, &res);
        } else {
            SetWindowTextW(hwnd, wtitle);
        }
    }
    g_win_title_fixed = 1;
    SM5_LOGI("window", "Upgraded existing HWND=%08X to Unicode (isUni=%d)",
             (unsigned)(uintptr_t)hwnd, (int)IsWindowUnicode(hwnd));
}

/* ---- B1-B3: Borderless Fullscreen & Fast Zero-ResetEx Toggle ---- */
static void __attribute__((naked)) hook_b1_present_windowed(void)
{
    __asm__ __volatile__(
        "cmp  dword ptr [%P[en]], 0\n\t"
        "jz   1f\n\t"
        "mov  dword ptr [edi+0x8C], 1\n\t"
        "jmp  dword ptr [%P[ret]]\n\t"
        "1:\n\t"
        "mov  dword ptr [edi+0x8C], ecx\n\t"
        "jmp  dword ptr [%P[ret]]\n\t"
        : : [en]"i"(&g_borderless_rt),
            [ret]"i"(&g_b1_resume_va)
    );
}

static void get_target_monitor_rect(HWND hWnd, RECT *out)
{
    HMONITOR hmon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (hmon && GetMonitorInfoW(hmon, &mi) &&
        mi.rcMonitor.right > mi.rcMonitor.left &&
        mi.rcMonitor.bottom > mi.rcMonitor.top) {
        *out = mi.rcMonitor;
        return;
    }
    out->left   = 0;
    out->top    = 0;
    out->right  = GetSystemMetrics(SM_CXSCREEN);
    out->bottom = GetSystemMetrics(SM_CYSCREEN);
}

static LONG WINAPI hook_b2_set_style_fullscreen(HWND hWnd, int nIndex, LONG dwNewLong)
{
    LONG style_to_set = dwNewLong;
    LONG prev;
    if (g_borderless_rt && nIndex == GWL_STYLE)
        style_to_set &= ~(LONG)WS_SYSMENU; /* pure WS_POPUP|WS_VISIBLE for Win11 MPO/Independent Flip */

    prev = SetWindowLongW(hWnd, nIndex, style_to_set);
    if (g_borderless_rt && nIndex == GWL_STYLE && hWnd && IsWindow(hWnd)) {
        LONG ex = GetWindowLongW(hWnd, GWL_EXSTYLE);
        LONG new_ex = (ex & ~(WS_EX_CLIENTEDGE | WS_EX_WINDOWEDGE |
                              WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE))
                      | WS_EX_APPWINDOW;
        RECT rc;
        if (new_ex != ex)
            SetWindowLongW(hWnd, GWL_EXSTYLE, new_ex);
        get_target_monitor_rect(hWnd, &rc);
        SetWindowPos(hWnd, HWND_NOTOPMOST,
                     rc.left, rc.top,
                     rc.right - rc.left, rc.bottom - rc.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        g_borderless_applied = 1;
        SM5_LOGI("window", "B2: borderless fullscreen HWND=%08X rect=(%ld,%ld)-(%ld,%ld) style=%08lX ex=%08lX",
                 (unsigned)(uintptr_t)hWnd, rc.left, rc.top, rc.right, rc.bottom,
                 (unsigned long)style_to_set, (unsigned long)new_ex);
    }
    return prev;
}

static LONG WINAPI hook_b3_set_style_windowed(HWND hWnd, int nIndex, LONG dwNewLong)
{
    LONG prev;
    if (g_borderless_applied && nIndex == GWL_STYLE && hWnd && IsWindow(hWnd)) {
        LONG ex = GetWindowLongW(hWnd, GWL_EXSTYLE);
        LONG new_ex = ex | WS_EX_CLIENTEDGE;
        if (new_ex != ex)
            SetWindowLongW(hWnd, GWL_EXSTYLE, new_ex);
        prev = SetWindowLongW(hWnd, nIndex, dwNewLong);
        SetWindowPos(hWnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE |
                     SWP_NOZORDER | SWP_NOACTIVATE);
        g_borderless_applied = 0;
        SM5_LOGI("window", "B3: restored windowed style HWND=%08X style=%08lX ex=%08lX",
                 (unsigned)(uintptr_t)hWnd, (unsigned long)dwNewLong, (unsigned long)new_ex);
        return prev;
    }
    return SetWindowLongW(hWnd, nIndex, dwNewLong);
}

int win_try_fast_toggle_borderless(int target_windowed)
{
    uint8_t *gs;
    HWND hWnd;
    RECT mon;
    int mon_w, mon_h;
    int want_win = target_windowed ? 1 : 0;
    LARGE_INTEGER qpf, t0, t1;
    double elapsed_ms = 0.0;

    if (!g_borderless_rt || !g_va.platform.dat_global_state)
        return 0;
    gs = (uint8_t *)g_va.platform.dat_global_state;
    if (*(const uint32_t *)(gs + SM5_OFF_GS_PRESENT_WINDOWED) == 0u)
        return 0;

    hWnd = *(HWND *)(gs + SM5_OFF_GS_HWND);
    if (!hWnd || !IsWindow(hWnd))
        return 0;

    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&t0);

    get_target_monitor_rect(hWnd, &mon);
    mon_w = (int)(mon.right - mon.left);
    mon_h = (int)(mon.bottom - mon.top);

    gs[SM5_OFF_GS_WINDOWED_LOGICAL] = (uint8_t)want_win;

    if (!want_win) {
        HMENU *p_saved_menu = (HMENU *)(gs + SM5_OFF_GS_SAVED_MENU);
        LONG style = (LONG)(WS_POPUP | WS_VISIBLE);
        LONG cur_ex = GetWindowLongW(hWnd, GWL_EXSTYLE);
        LONG new_ex = (cur_ex & ~(WS_EX_CLIENTEDGE | WS_EX_WINDOWEDGE |
                                  WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE))
                      | WS_EX_APPWINDOW;
        uintptr_t dx9dev = g_va.d3d.dat_dx9dev_ptr ? *(const uintptr_t *)g_va.d3d.dat_dx9dev_ptr : 0u;

        if (*p_saved_menu == NULL) {
            HMENU hm = GetMenu(hWnd);
            if (hm != NULL) {
                *p_saved_menu = hm;
                SetMenu(hWnd, NULL);
            }
        }

        SetWindowLongW(hWnd, GWL_STYLE, style);
        if (new_ex != cur_ex)
            SetWindowLongW(hWnd, GWL_EXSTYLE, new_ex);
        SetWindowPos(hWnd, HWND_NOTOPMOST,
                     mon.left, mon.top, mon_w, mon_h,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        g_borderless_applied = 1;

        if (gs[SM5_OFF_GS_SHOW_D3D_CURSOR] != 0u && sm5_is_user_ptr(dx9dev)) {
            IDirect3DDevice9 *d3ddev = *(IDirect3DDevice9 * const *)(dx9dev + SM5_OFF_DX9DEV_ID3DDEV);
            if (sm5_is_user_ptr((uintptr_t)d3ddev))
                IDirect3DDevice9_ShowCursor(d3ddev, TRUE);
        }
        if (gs[SM5_OFF_GS_CLIP_CURSOR] != 0u && !win_input_is_cursor_unlocked()) {
            RECT wrc;
            if (GetWindowRect(hWnd, &wrc))
                ClipCursor(&wrc);
        } else {
            ClipCursor(NULL);
        }
        if (!win_input_is_cursor_unlocked())
            SetCursor(NULL);

        QueryPerformanceCounter(&t1);
        if (qpf.QuadPart > 0)
            elapsed_ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)qpf.QuadPart;
        SM5_LOGI("window", "A1: fast -> borderless fullscreen HWND=%08X rect=(%ld,%ld)-(%ld,%ld) (%.2fms, 0 ResetEx)",
                 (unsigned)(uintptr_t)hWnd, mon.left, mon.top, mon.right, mon.bottom, elapsed_ms);
    } else {
        HMENU *p_saved_menu = (HMENU *)(gs + SM5_OFF_GS_SAVED_MENU);
        LONG win_style = *(const LONG *)(gs + SM5_OFF_GS_WINDOWED_STYLE);
        LONG cur_ex, new_ex;
        int target_w = 0, target_h = 0;
        RECT rc;
        int win_w, win_h, x, y;
        BOOL has_menu;

        ClipCursor(NULL);

        if (win_style == 0)
            win_style = (LONG)(WS_VISIBLE | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX);
        win_style |= (LONG)WS_VISIBLE;

        cur_ex = GetWindowLongW(hWnd, GWL_EXSTYLE);
        new_ex = cur_ex | WS_EX_CLIENTEDGE;
        if (new_ex != cur_ex)
            SetWindowLongW(hWnd, GWL_EXSTYLE, new_ex);
        SetWindowLongW(hWnd, GWL_STYLE, win_style);

        if (*p_saved_menu != NULL) {
            SetMenu(hWnd, *p_saved_menu);
            *p_saved_menu = NULL;
        }
        has_menu = (GetMenu(hWnd) != NULL) ? TRUE : FALSE;
        g_borderless_applied = 0;

        ui_res_get_applied_size(&target_w, &target_h);
        if (target_w <= 0 || target_h <= 0) {
            target_w = *(const int *)(gs + SM5_OFF_GS_BACKBUF_WIDTH);
            target_h = *(const int *)(gs + SM5_OFF_GS_BACKBUF_HEIGHT);
        }
        if (target_w <= 0 || target_h <= 0) {
            target_w = mon_w;
            target_h = mon_h;
        }

        SetRect(&rc, 0, 0, target_w, target_h);
        AdjustWindowRectEx(&rc, (DWORD)win_style, has_menu, (DWORD)new_ex);
        win_w = (int)(rc.right - rc.left);
        win_h = (int)(rc.bottom - rc.top);

        if (mon_w > 0 && win_w > mon_w) win_w = mon_w;
        if (mon_h > 0 && win_h > mon_h) win_h = mon_h;
        x = (int)mon.left + (mon_w - win_w) / 2;
        y = (int)mon.top  + (mon_h - win_h) / 2;
        if (x < (int)mon.left) x = (int)mon.left;
        if (y < (int)mon.top)  y = (int)mon.top;

        SetWindowPos(hWnd, HWND_NOTOPMOST, x, y, win_w, win_h,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);

        {
            POINT pt;
            RECT wrc;
            if (GetCursorPos(&pt) && GetWindowRect(hWnd, &wrc) && PtInRect(&wrc, pt))
                SetCursor(LoadCursorW(NULL, MAKEINTRESOURCEW(32512)));
        }

        QueryPerformanceCounter(&t1);
        if (qpf.QuadPart > 0)
            elapsed_ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)qpf.QuadPart;
        SM5_LOGI("window", "A1: fast -> windowed HWND=%08X pos=(%d,%d) %dx%d client=%dx%d (%.2fms, 0 ResetEx)",
                 (unsigned)(uintptr_t)hWnd, x, y, win_w, win_h, target_w, target_h, elapsed_ms);
    }

    return 1;
}

void win_run_deferred_alt_enter(void)
{
    const uint8_t *gs;
    int prev_win, want_win, new_win, ok;

    if (!g_va.platform.dat_global_state || !g_va.d3d.dat_dx9dev_ptr)
        return;
    gs = (const uint8_t *)g_va.platform.dat_global_state;
    if (gs[SM5_OFF_GS_EXIT_REQ] != 0u || gs[SM5_OFF_GS_WM_DESTROYED] != 0u)
        return;
    if (*(const uintptr_t *)g_va.d3d.dat_dx9dev_ptr == 0u)
        return;
    if (InterlockedCompareExchange(&g_alt_enter_busy, 1, 0) != 0)
        return;

    prev_win = (gs[SM5_OFF_GS_WINDOWED_LOGICAL] != 0u) ? 1 : 0;
    want_win = !prev_win;

    if (win_try_fast_toggle_borderless(want_win)) {
        new_win = (gs[SM5_OFF_GS_WINDOWED_LOGICAL] != 0u) ? 1 : 0;
        ui_res_sync_windowed_setting(new_win);
        InterlockedExchange(&g_alt_enter_busy, 0);
        return;
    }

    ok = win_call_toggle_fullscreen((void *)g_va.platform.dat_global_state);
    new_win = (gs[SM5_OFF_GS_WINDOWED_LOGICAL] != 0u) ? 1 : 0;
    if (ok) {
        if (new_win) {
            int cur_w = 0, cur_h = 0;
            ui_res_get_applied_size(&cur_w, &cur_h);
            if (cur_w > 0 && cur_h > 0)
                win_call_center_window((void *)g_va.platform.dat_global_state, cur_w, cur_h, SWP_SHOWWINDOW);
        }
        ui_res_sync_windowed_setting(new_win);
        SM5_LOGI("window", "A1: Alt+Enter toggled %s -> %s (borderless=%d, full Reset)",
                 prev_win ? "windowed" : "fullscreen",
                 new_win ? "windowed" : "fullscreen",
                 g_borderless_rt);
    } else {
        SM5_LOGW("window", "A1: Alt+Enter ToggleFullscreen failed (prev=%d cur=%d)", prev_win, new_win);
    }
    InterlockedExchange(&g_alt_enter_busy, 0);
}

/* ---- Lifecycle ---- */
int win_window_early_init(void)
{
    int ok = 0;
    g_borderless_rt = g_win_cfg.borderless ? 1 : 0;
    win_enable_dpi_aware();
    ok += install_wndproc_hook();
    ok += install_unicode_hooks();
    return ok;
}

int win_window_install(void)
{
    int ok = 0;

    g_borderless_rt = g_win_cfg.borderless ? 1 : 0;
    win_enable_dpi_aware();

    /* Install pure .text hooks (WndProc entry detour, W1-W8, B1-B3) BEFORE
     * query_dpi_awareness() (LoadLibraryA("shcore.dll")) so packed EXEs never
     * stall code patching behind DLL loading. */
    ok += install_wndproc_hook();

    if (g_win_cfg.unicode_window) {
        int uok = install_unicode_hooks();
        SM5_LOGI("window", "Unicode W1-W8: %d/8 active (defwnd=%d/4)", uok, g_defwnd_ok_count);
        ok += uok;
    }

    /* B1-B3: always install stubs so borderless toggle can be switched dynamically. */
    if (!g_b1_b3_installed) {
        int bok = 0;
        if (g_va.platform.va_b1_present_win && g_va.platform.va_b1_resume) {
            g_b1_resume_va = g_va.platform.va_b1_resume;
            bok += sm5_hook_install_replace(g_va.platform.va_b1_present_win,
                                            k_exp_b1_mov8c, NULL, 6u,
                                            (void *)hook_b1_present_windowed,
                                            "B1 BorderlessPresentWin");
        }
        if (g_va.platform.va_b2_setwndlong_fs) {
            bok += sm5_hook_patch_iat_call6(g_va.platform.va_b2_setwndlong_fs,
                                            (void *)hook_b2_set_style_fullscreen,
                                            g_va.platform.iat_setwndlong_a,
                                            "B2 BorderlessStyleFS");
        }
        if (g_va.platform.va_b3_setwndlong_win) {
            bok += sm5_hook_patch_iat_call6(g_va.platform.va_b3_setwndlong_win,
                                            (void *)hook_b3_set_style_windowed,
                                            g_va.platform.iat_setwndlong_a,
                                            "B3 RestoreStyleWin");
        }
        g_b1_b3_installed = (bok == 3);
        ok += bok;
    }

    SM5_LOGI("window", "DPI: method=%d awareness=%d GetSystemMetrics=%dx%d CP=%u",
             g_dpi_method, query_dpi_awareness(),
             GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
             (unsigned)get_exe_codepage());
    SM5_LOGI("window", "Active: wndproc=%d borderless=%d altEnter=%d B1-B3=%d",
             g_wndproc_installed, g_borderless_rt, g_win_cfg.alt_enter, g_b1_b3_installed);
    return ok;
}
