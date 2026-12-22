/* ============================================================================
 * win_ime.c - 4-Layer IME / Windows 11 TSF Disable (Scoped to SM5 HWND)
 *
 *   I1: ImmDisableIME(-1) + ImmDisableTextFrameService(-1) before CreateWindowExW
 *   I2: IMM32 ImmAssociateContext(NULL) + COM ITfThreadMgr::AssociateFocus(NULL)
 *   I3: Swallow WM_IME_* / WM_CHAR / WM_DEADCHAR / WM_UNICHAR in WndProc
 *       (WM_CHAR/DEADCHAR/UNICHAR pass through when overlay text box is focused)
 *   I4: 1-byte conditional TranslateMessage gate at RG_MessagePump_Step_R126
 *       (TW: 0x407BFA & 0x407C27) controlled by (!DisableIME || overlay_want_text)
 *
 * Static IAT impact: ZERO (imm32.dll, msctf.dll, ole32.dll resolved lazily).
 * ============================================================================ */
#ifndef COBJMACROS
#define COBJMACROS
#endif

#include "win_ime.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include <msctf.h>
#include <string.h>

static const uint8_t k_exp_i4_transmsg[7] = {
    0x8D, 0x54, 0x24, 0x0C, 0x52, 0xFF, 0xD7
};

static int              g_ime_disable        = 1;
static volatile int     g_overlay_want_text  = 0;
static volatile uint8_t g_allow_translate    = 0u; /* 1 = run TranslateMessage */
static uint32_t         g_i4_installed_mask  = 0u; /* bit0=#1, bit1=#2 */

static void refresh_translate_gate(void)
{
    g_allow_translate = (uint8_t)((!g_ime_disable || g_overlay_want_text) ? 1u : 0u);
}

static void on_ime_param_changed(const sm5_param_t *p)
{
    (void)p;
    refresh_translate_gate();
}

static const sm5_param_t k_ime_params[] = {
    { "Platform", "DisableIME", "SM5RES_IME_DISABLE", "Disable IME / Win11 TSF",
      "Block CJK IME popups in-game (auto-allows typing when overlay text box is focused)",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_ime_disable,
      0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, on_ime_param_changed },
};

void win_ime_register_params(void)
{
    sm5_param_register_list(k_ime_params, SM5_ARRAY_LEN(k_ime_params));
}

int win_ime_is_enabled(void)
{
    return g_ime_disable != 0;
}

void win_ime_set_overlay_want_text(int want)
{
    g_overlay_want_text = want ? 1 : 0;
    refresh_translate_gate();
}

int win_ime_get_overlay_want_text(void)
{
    return g_overlay_want_text;
}

/* Conditional I4 TranslateMessage helper:
 * Replaces 7B `lea edx,[esp+0Ch]; push edx; call edi` with `call stub; nop; nop`.
 * Caller's [esp+0Ch] sits at [esp+10h] inside this stub. Zero XMM usage. */
static void __attribute__((naked)) stub_cond_translate_msg(void)
{
    __asm__ __volatile__(
        "cmp  byte ptr [%P[allow]], 0\n\t"
        "jz   1f\n\t"
        "lea  edx, [esp+0x10]\n\t"
        "push edx\n\t"
        "call edi\n\t"
        "1:\n\t"
        "ret\n\t"
        : : [allow]"i"(&g_allow_translate)
    );
}

static int patch_i4_site(uintptr_t va, uint32_t bit, const char *tag)
{
    uint8_t patch[7];
    int32_t rel;

    if (!va || (g_i4_installed_mask & bit))
        return (g_i4_installed_mask & bit) ? 1 : 0;

    patch[0] = 0xE8u;
    rel      = (int32_t)((intptr_t)stub_cond_translate_msg - (intptr_t)(va + 5u));
    memcpy(patch + 1, &rel, 4);
    patch[5] = 0x90u;
    patch[6] = 0x90u;

    if (sm5_hook_patch_masked(va, k_exp_i4_transmsg, NULL, patch, 7u, tag)) {
        g_i4_installed_mask |= bit;
        return 1;
    }
    return 0;
}

int win_ime_early_init(void)
{
    int ok = 0;
    refresh_translate_gate();
    if (!g_ime_disable)
        return 0;
    ok += patch_i4_site(g_va.platform.va_i4_transmsg_1, 1u, "I4a CondTranslateMsg#1");
    ok += patch_i4_site(g_va.platform.va_i4_transmsg_2, 2u, "I4b CondTranslateMsg#2");
    return ok;
}

int win_ime_install(void)
{
    int ok = 0;
    refresh_translate_gate();
    if (!g_ime_disable) {
        SM5_LOGI("ime", "Disabled by config (Platform.DisableIME=0)");
        return 0;
    }
    win_ime_before_create_window();
    ok += patch_i4_site(g_va.platform.va_i4_transmsg_1, 1u, "I4a CondTranslateMsg#1");
    ok += patch_i4_site(g_va.platform.va_i4_transmsg_2, 2u, "I4b CondTranslateMsg#2");
    SM5_LOGI("ime", "4-layer IME/TSF disable active (I4=%d/2 conditional gate)", ok);
    return ok;
}

/* ---- Lazy IMM32 & COM TSF helpers (never called inside DllMain) ---- */
typedef BOOL    (WINAPI *pfn_imm_disable_ime_t)(DWORD);
typedef BOOL    (WINAPI *pfn_imm_disable_tsf_t)(DWORD);
typedef HIMC    (WINAPI *pfn_imm_assoc_ctx_t)(HWND, HIMC);
typedef BOOL    (WINAPI *pfn_imm_assoc_ctx_ex_t)(HWND, HIMC, DWORD);
typedef HWND    (WINAPI *pfn_imm_get_def_wnd_t)(HWND);
typedef HRESULT (WINAPI *pfn_tf_get_tmgr_t)(ITfThreadMgr **);
typedef HRESULT (WINAPI *pfn_tf_create_tmgr_t)(ITfThreadMgr **);
typedef HRESULT (WINAPI *pfn_co_create_inst_t)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID *);

static const GUID k_clsid_tf_thread_mgr =
    { 0x529A9E6Bu, 0x6587u, 0x4F23u, { 0xAB, 0x9E, 0x9C, 0x7D, 0x68, 0x3E, 0x3C, 0x50 } };
static const GUID k_iid_tf_thread_mgr =
    { 0xAA80E801u, 0x2021u, 0x11D2u, { 0x93, 0xE0, 0x00, 0x60, 0xB0, 0x67, 0xB8, 0x6E } };

static volatile LONG          g_imm32_loaded     = 0;
static pfn_imm_disable_ime_t  pImmDisableIME     = NULL;
static pfn_imm_disable_tsf_t  pImmDisableTSF     = NULL;
static pfn_imm_assoc_ctx_t    pImmAssocCtx       = NULL;
static pfn_imm_assoc_ctx_ex_t pImmAssocCtxEx     = NULL;
static pfn_imm_get_def_wnd_t  pImmGetDefIMEWnd   = NULL;

static volatile LONG          g_ime_l1_done      = 0;
static HWND                   g_ime_attached_wnd = NULL;
static ITfThreadMgr          *g_tsf_mgr          = NULL;
static DWORD                  g_tsf_tid          = 0;
static int                    g_ime_swallow_log  = 0;

static void load_imm32_once(void)
{
    HMODULE hm;
    if (g_imm32_loaded == 2)
        return;
    if (InterlockedCompareExchange(&g_imm32_loaded, 1, 0) != 0) {
        while (g_imm32_loaded != 2)
            Sleep(0);
        return;
    }
    hm = GetModuleHandleA("imm32.dll");
    if (!hm)
        hm = LoadLibraryA("imm32.dll");
    if (hm) {
        pImmDisableIME   = (pfn_imm_disable_ime_t)(void *)GetProcAddress(hm, "ImmDisableIME");
        pImmDisableTSF   = (pfn_imm_disable_tsf_t)(void *)GetProcAddress(hm, "ImmDisableTextFrameService");
        pImmAssocCtx     = (pfn_imm_assoc_ctx_t)(void *)GetProcAddress(hm, "ImmAssociateContext");
        pImmAssocCtxEx   = (pfn_imm_assoc_ctx_ex_t)(void *)GetProcAddress(hm, "ImmAssociateContextEx");
        pImmGetDefIMEWnd = (pfn_imm_get_def_wnd_t)(void *)GetProcAddress(hm, "ImmGetDefaultIMEWnd");
    }
    __asm__ __volatile__("" ::: "memory");
    InterlockedExchange(&g_imm32_loaded, 2);
}

void win_ime_before_create_window(void)
{
    BOOL r_imm = FALSE, r_tsf = FALSE;
    if (!g_ime_disable)
        return;
    if (InterlockedCompareExchange(&g_ime_l1_done, 1, 0) != 0)
        return;

    load_imm32_once();
    if (pImmDisableIME)
        r_imm = pImmDisableIME((DWORD)-1);
    if (pImmDisableTSF)
        r_tsf = pImmDisableTSF((DWORD)-1);
    SM5_LOGI("ime", "I1: ImmDisableIME(-1)=%d ImmDisableTextFrameService(-1)=%d",
             (int)r_imm, (int)r_tsf);
}

static ITfThreadMgr *acquire_tsf_mgr_on_ui_thread(void)
{
    DWORD tid = GetCurrentThreadId();
    ITfThreadMgr *mgr = NULL;
    HMODULE hctf;

    if (g_tsf_mgr && g_tsf_tid == tid)
        return g_tsf_mgr;
    if (g_tsf_mgr && g_tsf_tid != tid)
        return NULL;

    hctf = GetModuleHandleA("msctf.dll");
    if (!hctf)
        hctf = LoadLibraryA("msctf.dll");
    if (hctf) {
        pfn_tf_get_tmgr_t pGet = (pfn_tf_get_tmgr_t)(void *)GetProcAddress(hctf, "TF_GetThreadMgr");
        pfn_tf_create_tmgr_t pCreate = (pfn_tf_create_tmgr_t)(void *)GetProcAddress(hctf, "TF_CreateThreadMgr");
        if (pGet && FAILED(pGet(&mgr)))
            mgr = NULL;
        if (!mgr && pCreate && FAILED(pCreate(&mgr)))
            mgr = NULL;
    }
    if (!mgr) {
        HMODULE hole = GetModuleHandleA("ole32.dll");
        if (!hole)
            hole = LoadLibraryA("ole32.dll");
        if (hole) {
            pfn_co_create_inst_t pCoCreate =
                (pfn_co_create_inst_t)(void *)GetProcAddress(hole, "CoCreateInstance");
            if (pCoCreate) {
                if (FAILED(pCoCreate(&k_clsid_tf_thread_mgr, NULL, CLSCTX_INPROC_SERVER,
                                     &k_iid_tf_thread_mgr, (void **)&mgr)))
                    mgr = NULL;
            }
        }
    }
    if (mgr) {
        g_tsf_mgr = mgr;
        g_tsf_tid = tid;
    }
    return mgr;
}

void win_ime_on_window_destroy(void)
{
    if (g_tsf_mgr && g_tsf_tid == GetCurrentThreadId()) {
        g_tsf_mgr->lpVtbl->Release(g_tsf_mgr);
        g_tsf_mgr = NULL;
        g_tsf_tid = 0;
    }
    g_ime_attached_wnd = NULL;
}

void win_ime_attach_window(HWND hWnd, const char *reason)
{
    BOOL assoc_ex = FALSE;
    HWND def_ime = NULL;
    HRESULT hr_assoc = E_NOTIMPL;
    HRESULT hr_focus = E_NOTIMPL;
    ITfThreadMgr *mgr = NULL;
    int first_for_hwnd;

    if (!g_ime_disable || !hWnd || !IsWindow(hWnd))
        return;

    load_imm32_once();
    if (pImmAssocCtx)
        pImmAssocCtx(hWnd, NULL);
    if (pImmAssocCtxEx)
        assoc_ex = pImmAssocCtxEx(hWnd, NULL, 0);
    if (pImmGetDefIMEWnd)
        def_ime = pImmGetDefIMEWnd(hWnd);

    if (GetWindowThreadProcessId(hWnd, NULL) == GetCurrentThreadId()) {
        mgr = acquire_tsf_mgr_on_ui_thread();
        if (mgr) {
            ITfDocumentMgr *prev = NULL;
            hr_assoc = mgr->lpVtbl->AssociateFocus(mgr, hWnd, NULL, &prev);
            if (prev)
                prev->lpVtbl->Release(prev);
            hr_focus = mgr->lpVtbl->SetFocus(mgr, NULL);
        }
    }

    first_for_hwnd = (g_ime_attached_wnd != hWnd);
    g_ime_attached_wnd = hWnd;

    if (first_for_hwnd || (reason && strcmp(reason, "WM_INPUTLANGCHANGE") == 0)) {
        SM5_LOGI("ime", "I2(%s): HWND=%08X defImeWnd=%08X assocEx=%d tsf=%p hrAssoc=%08X hrFocus=%08X",
                 reason ? reason : "?",
                 (unsigned)(uintptr_t)hWnd, (unsigned)(uintptr_t)def_ime, (int)assoc_ex,
                 (void *)mgr, (unsigned)hr_assoc, (unsigned)hr_focus);
    }
}

int win_ime_on_wndmsg(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT *out_res)
{
    (void)lp;
    if (!g_ime_disable)
        return 0;

    if (msg == WM_ACTIVATE) {
        if (LOWORD(wp) != WA_INACTIVE)
            win_ime_attach_window(hWnd, "WM_ACTIVATE");
    } else if (msg == WM_SETFOCUS) {
        win_ime_attach_window(hWnd, "WM_SETFOCUS");
    } else if (msg == WM_INPUTLANGCHANGE) {
        win_ime_attach_window(hWnd, "WM_INPUTLANGCHANGE");
    } else if (hWnd && g_ime_attached_wnd != hWnd &&
               msg != WM_GETMINMAXINFO && msg != WM_NCCREATE &&
               msg != WM_NCCALCSIZE && msg != WM_CREATE &&
               msg != WM_NCDESTROY) {
        win_ime_attach_window(hWnd, "late-wndmsg");
    }

    /* Layer 3: swallow IME composition messages; allow WM_CHAR when overlay wants text. */
    switch (msg) {
    case WM_CHAR:
    case WM_DEADCHAR:
    case WM_UNICHAR:
        if (g_overlay_want_text)
            return 0;
        /* fall through */
    case WM_IME_SETCONTEXT:
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
    case WM_IME_ENDCOMPOSITION:
    case WM_IME_NOTIFY:
    case WM_IME_REQUEST:
    case WM_IME_CHAR:
    case WM_IME_COMPOSITIONFULL:
    case WM_IME_SELECT:
    case WM_IME_KEYDOWN:
    case WM_IME_KEYUP:
        if (!g_ime_swallow_log++) {
            SM5_LOGI("ime", "I3: swallowed IME/char msg=0x%04X HWND=%08X (further suppressed)",
                     msg, (unsigned)(uintptr_t)hWnd);
        }
        if (out_res)
            *out_res = 0;
        return 1;
    default:
        break;
    }

    return 0;
}
