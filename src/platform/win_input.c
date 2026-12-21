/* ============================================================================
 * win_input.c - DirectInput8 Non-Exclusive (K1), Init Diag + Win32 Fallback
 *               (D1), Alt+Enter / Overlay Event Filter (A2) & Overlay Bridge
 * ============================================================================ */
#include "win_input.h"
#include "win_window.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"
#include <string.h>

#define DIK_RETURN_SC       0x1Cu
#define DIK_LMENU_SC        0x38u
#define DIK_NUMPADENTER_SC  0x9Cu
#define DIK_RMENU_SC        0xB8u

#define FB_RING_CAP         64u

typedef struct fb_key_event_s {
    uint8_t dik;
    int8_t  val; /* (int8_t)0x80 = down, 0 = up */
} fb_key_event_t;

typedef struct sm5_di_event_s {
    DWORD dwOfs;
    DWORD dwData;
    DWORD dwTimeStamp;
    DWORD dwSequence;
    DWORD uAppData;
} sm5_di_event_t;

static const uint8_t k_exp_k1_push5[2] = { 0x6A, 0x05 };
static const uint8_t k_pat_k1_push6[2] = { 0x6A, 0x06 };

/* RG_Input_UpdateAllPlayerStates_R126 (TW: 0x6181A5): jz +0A; call; call */
static const uint8_t k_exp_d1_poll_guard[12] = {
    0x74, 0x0A, 0xE8, 0x00, 0x00, 0x00, 0x00, 0xE8, 0x00, 0x00, 0x00, 0x00
};
static const uint8_t k_msk_d1_poll_guard[12] = {
    0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00, 0x00
};

/* RG_Input_PollKeyboardEvents_R196 (TW: 0x615831): mov edx, imm32 */
static const uint8_t k_exp_a2_mov_edx[5] = { 0xBA, 0x00, 0x00, 0x00, 0x00 };
static const uint8_t k_msk_a2_mov_edx[5] = { 0xFF, 0x00, 0x00, 0x00, 0x00 };

/* RG_Input_PollAllGamepads_S283 (TW: 0x615960 / EN: 0x614280): push ebp; mov ebp,esp; and esp,-8 */
static const uint8_t k_exp_poll_gamepads[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8 };

typedef int (__cdecl *pfn_poll_gamepads_t)(void);

#define WIN_PAD_MAX_DEVS 8u
#define WIN_PAD_MAX_BTNS 64u

typedef struct pad_dev_shadow_s {
    void    *state_obj;
    uint32_t btn_cnt;
    uint32_t pov_sz;
    float    btn_cur[WIN_PAD_MAX_BTNS];
    uint8_t  pov_cur[4];
} pad_dev_shadow_t;

/* ---- Parameters ---- */
static struct {
    int key_exclusive;    /* 0 = patch K1 to DISCL_NONEXCLUSIVE (default), 1 = keep vanilla exclusive */
    int kbd_fallback;     /* 1 = activate Win32 WM_KEY* fallback if DirectInput8 fails */
} g_in_cfg = { 0, 1 };

static const sm5_param_t k_input_params[] = {
    { "Platform", "KeyboardExclusive", "SM5RES_KEYEXCL", "Keep Exclusive Keyboard",
      "0 (default) uses DISCL_NONEXCLUSIVE so Win key & hotkeys work; 1 restores vanilla exclusive lock",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_in_cfg.key_exclusive,
      0, 0, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Platform", "KeyboardFallback", "SM5RES_KBD_FALLBACK", "Win32 Keyboard Fallback",
      "Automatically route WM_KEYDOWN/UP to engine input arrays if DirectInput8 init fails",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_in_cfg.kbd_fallback,
      0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
};

/* ---- Runtime state ---- */
static int                 g_k1_installed            = 0;
static int                 g_d1_installed            = 0;
static int                 g_a2_installed            = 0;
static int                 g_pad_installed           = 0;
static int                 g_alt_enter_filter        = 1;

static uintptr_t           g_d1_orig_init_va         = 0u;
static uintptr_t           g_a2_resume_va            = 0u;
static uintptr_t           g_di_event_buf_va         = 0u;
static pfn_poll_gamepads_t g_orig_poll_gamepads      = NULL;

static volatile int        g_kbd_fallback_active     = 0;
static volatile DWORD      g_alt_enter_swallow_until = 0u;
static volatile uint32_t   g_dik_enter_swallowed     = 0u;
static volatile uint32_t   g_fb_enter_swallowed      = 0u;

/* Event-driven hotkey registry (WndProc WM_KEYDOWN / WM_SYSKEYDOWN) */
#define WIN_MAX_HOTKEYS 16u
typedef struct win_hotkey_slot_s {
    const char      *name;
    const uint32_t  *packed_key_ptr;
    win_hotkey_cb_t  cb;
    void            *user_ctx;
} win_hotkey_slot_t;

static win_hotkey_slot_t   g_hotkeys[WIN_MAX_HOTKEYS];
static volatile LONG       g_hotkey_count = 0;
static SRWLOCK             g_hotkey_lock  = SRWLOCK_INIT;

/* Overlay menu capture state */
static win_wndproc_cb_t        g_overlay_wndproc_cb      = NULL;
static win_overlay_toggle_cb_t g_overlay_toggle_cb       = NULL;
static win_overlay_sys_cb_t    g_overlay_sys_cb          = NULL;
static volatile int            g_overlay_exclusive       = 0;
static volatile int            g_overlay_block_kbd       = 0;
static volatile int            g_overlay_block_pad       = 0;
static volatile int            g_overlay_unlock_cursor   = 0;
static volatile LONG           g_device_change_gen       = 0;

/* Gamepad anti-passthrough shadow & 1P snapshot */
static int                     g_pad_was_blocked         = 0;
static int                     g_pad_release_latch       = 0;
static DWORD                   g_pad_latch_deadline      = 0u;
static pad_dev_shadow_t        g_pad_shadows[WIN_PAD_MAX_DEVS];
static uint32_t                g_pad_shadow_count        = 0u;
static win_dinput_pad_snap_t   g_dinput_pad_snap;
static SRWLOCK                 g_pad_snap_lock           = SRWLOCK_INIT;

/* Post-close keyboard anti-passthrough drain & release tracking */
static volatile int            g_kbd_close_drain_pending = 0;
static volatile DWORD          g_kbd_close_grace_until   = 0u;
static uint8_t                 g_dik_swallow_up[256];
static uint32_t                g_dik_swallow_up_cnt      = 0u;
static uint8_t                 g_fb_key_down[256];

/* Win32 fallback ring buffer */
static fb_key_event_t      g_fb_ring[FB_RING_CAP];
static uint32_t            g_fb_head                 = 0u;
static uint32_t            g_fb_tail                 = 0u;
static LARGE_INTEGER       g_fb_qpf                  = {{ 0, 0 }};
static LARGE_INTEGER       g_fb_qpc_prev             = {{ 0, 0 }};
static int                 g_fb_timer_ready          = 0;

void win_input_register_params(void)
{
    sm5_param_register_list(k_input_params, SM5_ARRAY_LEN(k_input_params));
}

int win_input_register_hotkey(const char *name, const uint32_t *packed_key_ptr,
                              win_hotkey_cb_t cb, void *user_ctx)
{
    uint32_t i;
    int added = 0;
    if (!packed_key_ptr || !cb)
        return 0;

    AcquireSRWLockExclusive(&g_hotkey_lock);
    /* Update in place if same (cb, user_ctx) already registered */
    for (i = 0u; i < WIN_MAX_HOTKEYS; i++) {
        if (g_hotkeys[i].cb == cb && g_hotkeys[i].user_ctx == user_ctx) {
            g_hotkeys[i].name           = name;
            g_hotkeys[i].packed_key_ptr = packed_key_ptr;
            added = 1;
            break;
        }
    }
    if (!added) {
        for (i = 0u; i < WIN_MAX_HOTKEYS; i++) {
            if (!g_hotkeys[i].cb) {
                g_hotkeys[i].name           = name;
                g_hotkeys[i].packed_key_ptr = packed_key_ptr;
                g_hotkeys[i].cb             = cb;
                g_hotkeys[i].user_ctx       = user_ctx;
                InterlockedIncrement(&g_hotkey_count);
                added = 1;
                break;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_hotkey_lock);
    return added;
}

void win_input_unregister_hotkey(win_hotkey_cb_t cb, void *user_ctx)
{
    uint32_t i;
    if (!cb)
        return;

    AcquireSRWLockExclusive(&g_hotkey_lock);
    for (i = 0u; i < WIN_MAX_HOTKEYS; i++) {
        if (g_hotkeys[i].cb == cb && g_hotkeys[i].user_ctx == user_ctx) {
            memset(&g_hotkeys[i], 0, sizeof(g_hotkeys[i]));
            InterlockedDecrement(&g_hotkey_count);
        }
    }
    ReleaseSRWLockExclusive(&g_hotkey_lock);
}

void win_input_dispatch_hotkeys(UINT msg, WPARAM wp, LPARAM lp)
{
    uint32_t vk, mods = 0u, i, fired = 0u;
    win_hotkey_slot_t hits[WIN_MAX_HOTKEYS];

    if (SM5_LIKELY(g_hotkey_count <= 0))
        return;
    if (msg != WM_KEYDOWN && msg != WM_SYSKEYDOWN)
        return;
    if ((lp & 0x40000000u) != 0u) /* ignore auto-repeat */
        return;
    if (g_overlay_block_kbd)
        return;

    vk = (uint32_t)(wp & 0xFFFFu);
    if (vk == 0u || vk == VK_CONTROL || vk == VK_MENU || vk == VK_SHIFT ||
        vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_LMENU || vk == VK_RMENU ||
        vk == VK_LSHIFT || vk == VK_RSHIFT)
        return;

    if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) mods |= WIN_MOD_CTRL;
    if ((GetKeyState(VK_MENU)    & 0x8000) != 0) mods |= WIN_MOD_ALT;
    if ((GetKeyState(VK_SHIFT)   & 0x8000) != 0) mods |= WIN_MOD_SHIFT;

    AcquireSRWLockShared(&g_hotkey_lock);
    for (i = 0u; i < WIN_MAX_HOTKEYS; i++) {
        if (g_hotkeys[i].cb && g_hotkeys[i].packed_key_ptr) {
            uint32_t packed = __atomic_load_n(g_hotkeys[i].packed_key_ptr, __ATOMIC_RELAXED);
            uint32_t want_vk   = packed & 0xFFFFu;
            uint32_t want_mods = (packed >> 16) & 0xFFFFu;
            if (want_vk != 0u && vk == want_vk && mods == want_mods)
                hits[fired++] = g_hotkeys[i];
        }
    }
    ReleaseSRWLockShared(&g_hotkey_lock);

    for (i = 0u; i < fired; i++)
        hits[i].cb(hits[i].user_ctx);
}

static void fb_clear_ring(void)
{
    g_fb_head = 0u;
    g_fb_tail = 0u;
    memset(g_fb_key_down, 0, sizeof(g_fb_key_down));
}

static void dik_clear_swallow_up(void)
{
    memset(g_dik_swallow_up, 0, sizeof(g_dik_swallow_up));
    g_dik_swallow_up_cnt = 0u;
}

static void dik_track_blocked_event(DWORD dik, int is_down)
{
    if (dik >= 256u)
        return;
    if (is_down) {
        if (!g_dik_swallow_up[dik]) {
            g_dik_swallow_up[dik] = 1u;
            g_dik_swallow_up_cnt++;
        }
    } else if (g_dik_swallow_up[dik]) {
        g_dik_swallow_up[dik] = 0u;
        if (g_dik_swallow_up_cnt > 0u)
            g_dik_swallow_up_cnt--;
    }
}

/* Drain any extra buffered DirectInput8 keyboard events beyond the game's 10-event cap
 * via IDirectInputDevice8A::GetDeviceData (vtable slot 10 / offset +0x28). */
static void drain_dinput_kbd_overflow(void)
{
    typedef HRESULT (WINAPI *pfn_get_dev_data_t)(void *, DWORD, sm5_di_event_t *, DWORD *, DWORD);
    void *di_kbd;
    uintptr_t *vtbl;
    pfn_get_dev_data_t pGetDeviceData;
    sm5_di_event_t extra[32];
    uint32_t iter, i;

    if (!g_va.platform.dat_di_kbd_ptr)
        return;
    di_kbd = *(void * const *)g_va.platform.dat_di_kbd_ptr;
    if (!sm5_is_valid_ptr(di_kbd))
        return;
    vtbl = *(uintptr_t * const *)di_kbd;
    if (!sm5_is_valid_ptr(vtbl))
        return;
    pGetDeviceData = (pfn_get_dev_data_t)(void *)vtbl[10];
    if (!sm5_is_valid_ptr((const void *)(uintptr_t)pGetDeviceData))
        return;

    for (iter = 0u; iter < 8u; iter++) {
        DWORD n = (DWORD)SM5_ARRAY_LEN(extra);
        HRESULT hr = pGetDeviceData(di_kbd, (DWORD)sizeof(sm5_di_event_t), extra, &n, 0u);
        if (hr < 0 || n == 0u)
            break;
        if (n > (DWORD)SM5_ARRAY_LEN(extra))
            n = (DWORD)SM5_ARRAY_LEN(extra);
        for (i = 0u; i < n; i++) {
            int is_down = ((int8_t)(extra[i].dwData & 0xFFu)) < 0;
            dik_track_blocked_event(extra[i].dwOfs, is_down);
        }
        if (n < (DWORD)SM5_ARRAY_LEN(extra))
            break;
    }
}

static void clear_engine_keyboard_state(void)
{
    if (g_va.platform.dat_input_key_state)
        memset((void *)g_va.platform.dat_input_key_state,  0, 0x100u);
    if (g_va.platform.dat_input_prev_state)
        memset((void *)g_va.platform.dat_input_prev_state, 0, 0x100u);
    if (g_va.platform.dat_input_down_edge)
        memset((void *)g_va.platform.dat_input_down_edge,  0, 0x100u);
    if (g_va.platform.dat_input_up_edge)
        memset((void *)g_va.platform.dat_input_up_edge,    0, 0x100u);
    if (g_va.platform.dat_input_repeat)
        memset((void *)g_va.platform.dat_input_repeat,     0, 0x100u);
    if (g_va.platform.dat_input_hold_tmr)
        memset((void *)g_va.platform.dat_input_hold_tmr,   0, 0x100u * sizeof(double));
    fb_clear_ring();
}

void win_input_set_overlay_wndproc(win_wndproc_cb_t cb)
{
    g_overlay_wndproc_cb = cb;
}

int win_input_dispatch_overlay_wndmsg(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT *out_res)
{
    win_wndproc_cb_t cb = g_overlay_wndproc_cb;
    if (cb)
        return cb(hWnd, msg, wp, lp, out_res);
    return 0;
}

void win_input_set_overlay_exclusive(int exclusive)
{
    g_overlay_exclusive = exclusive ? 1 : 0;
}

int win_input_is_overlay_exclusive(void)
{
    return g_overlay_exclusive;
}

void win_input_set_overlay_toggle_cb(win_overlay_toggle_cb_t cb)
{
    g_overlay_toggle_cb = cb;
}

int win_input_dispatch_overlay_toggle(UINT msg, WPARAM wp, LPARAM lp)
{
    win_overlay_toggle_cb_t cb = g_overlay_toggle_cb;
    if (cb)
        return cb(msg, wp, lp);
    return 0;
}

void win_input_set_overlay_sys_cb(win_overlay_sys_cb_t cb)
{
    g_overlay_sys_cb = cb;
}

void win_input_notify_overlay_sys(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp)
{
    win_overlay_sys_cb_t cb = g_overlay_sys_cb;
    if (cb)
        cb(hWnd, msg, wp, lp);
}

void win_input_on_device_change(void)
{
    InterlockedIncrement(&g_device_change_gen);
}

uint32_t win_input_get_device_change_gen(void)
{
    return (uint32_t)__atomic_load_n(&g_device_change_gen, __ATOMIC_RELAXED);
}

void win_input_set_overlay_capture(int block_kbd, int block_pad, int unlock_cursor)
{
    int new_kbd    = block_kbd ? 1 : 0;
    int new_pad    = block_pad ? 1 : 0;
    int new_unlock = unlock_cursor ? 1 : 0;
    int prev_kbd   = g_overlay_block_kbd;
    int prev_unlock= g_overlay_unlock_cursor;

    if (!prev_kbd && new_kbd) {
        __atomic_store_n(&g_kbd_close_drain_pending, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_kbd_close_grace_until, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&g_overlay_block_kbd, 1, __ATOMIC_RELEASE);
        clear_engine_keyboard_state();
    } else if (prev_kbd && !new_kbd) {
        /* Arm post-close drain + 40ms grace window BEFORE clearing g_overlay_block_kbd
         * so no concurrent or delayed PollKeyboardEvents tick can observe both 0 and
         * leak the closing key (e.g. DIK_ESCAPE / ToggleHotkey) into the game. */
        DWORD deadline = GetTickCount() + 40u;
        if (deadline == 0u) deadline = 1u;
        __atomic_store_n(&g_kbd_close_drain_pending, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&g_kbd_close_grace_until, deadline, __ATOMIC_RELEASE);
        __atomic_store_n(&g_overlay_block_kbd, 0, __ATOMIC_RELEASE);
        clear_engine_keyboard_state();
    } else {
        __atomic_store_n(&g_overlay_block_kbd, new_kbd, __ATOMIC_RELEASE);
    }
    g_overlay_block_pad     = new_pad;
    g_overlay_unlock_cursor = new_unlock;
    if (prev_unlock != new_unlock)
        win_window_on_cursor_unlock_changed(new_unlock);
}

int win_input_is_kbd_blocked(void)      { return g_overlay_block_kbd; }
int win_input_is_pad_blocked(void)      { return g_overlay_block_pad; }
int win_input_is_cursor_unlocked(void)  { return g_overlay_unlock_cursor; }
int win_input_is_fallback_active(void)  { return g_kbd_fallback_active; }

int win_input_get_dinput_pad_snap(win_dinput_pad_snap_t *out)
{
    if (!out)
        return 0;
    AcquireSRWLockShared(&g_pad_snap_lock);
    *out = g_dinput_pad_snap;
    ReleaseSRWLockShared(&g_pad_snap_lock);
    return out->valid ? 1 : 0;
}

void win_input_on_focus_lost(void)
{
    g_dik_enter_swallowed     = 0u;
    g_fb_enter_swallowed      = 0u;
    g_alt_enter_swallow_until = 0u;
    __atomic_store_n(&g_kbd_close_drain_pending, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_kbd_close_grace_until, 0u, __ATOMIC_RELEASE);
    dik_clear_swallow_up();
    if (g_kbd_fallback_active)
        fb_clear_ring();
}

void win_input_note_alt_enter_swallow(unsigned int bit, DWORD deadline_ms)
{
    g_fb_enter_swallowed     |= bit;
    g_alt_enter_swallow_until = deadline_ms;
}

int win_input_consume_fb_enter_up(unsigned int bit)
{
    if ((g_fb_enter_swallowed & bit) != 0u) {
        g_fb_enter_swallowed &= ~bit;
        return 1;
    }
    return 0;
}

static int is_valid_sm5_dik(uint32_t dik)
{
    if (dik == 0u || dik >= 0xDBu) return 0;
    switch (dik) {
    case 58u: case 112u: case 148u: case 197u: case 69u:
    case 70u: case 121u: case 123u: case 183u: case 115u:
        return 0;
    default:
        return 1;
    }
}

void win_input_on_wnd_key(UINT msg, WPARAM wp, LPARAM lp)
{
    int is_down;
    uint32_t sc, dik, next;
    (void)wp;

    if (!g_kbd_fallback_active || g_overlay_block_kbd)
        return;

    is_down = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
    if (is_down && (lp & 0x40000000u) != 0u)
        return;

    sc  = ((uint32_t)lp >> 16) & 0x7Fu;
    dik = sc | ((lp & 0x01000000u) ? 0x80u : 0u);
    if (!is_valid_sm5_dik(dik))
        return;

    /* Drop orphan WM_KEYUP events from keys pressed while the overlay was open
     * (including Esc / ToggleHotkey used to close the menu). */
    if (is_down) {
        g_fb_key_down[dik] = 1u;
    } else {
        if (!g_fb_key_down[dik])
            return;
        g_fb_key_down[dik] = 0u;
    }

    next = (g_fb_tail + 1u) & (FB_RING_CAP - 1u);
    if (next == g_fb_head)
        g_fb_head = (g_fb_head + 1u) & (FB_RING_CAP - 1u);
    g_fb_ring[g_fb_tail].dik = (uint8_t)dik;
    g_fb_ring[g_fb_tail].val = is_down ? (int8_t)0x80 : (int8_t)0;
    g_fb_tail = next;
}

/* ---- D1: DirectInput8 init diagnostic & Win32 keyboard fallback ---- */
static DWORD query_process_integrity_rid(void)
{
    typedef BOOL   (WINAPI *pfn_open_proc_tok_t)(HANDLE, DWORD, PHANDLE);
    typedef BOOL   (WINAPI *pfn_get_tok_info_t)(HANDLE, TOKEN_INFORMATION_CLASS, LPVOID, DWORD, PDWORD);
    typedef PUCHAR (WINAPI *pfn_get_sid_cnt_t)(PSID);
    typedef PDWORD (WINAPI *pfn_get_sid_sub_t)(PSID, DWORD);

    HMODULE h_adv = GetModuleHandleA("advapi32.dll");
    pfn_open_proc_tok_t pOpen;
    pfn_get_tok_info_t  pInfo;
    pfn_get_sid_cnt_t   pCnt;
    pfn_get_sid_sub_t   pSub;
    HANDLE htok = NULL;
    uint8_t buf[128];
    DWORD rl = 0, rid = 0;

    if (!h_adv)
        h_adv = LoadLibraryA("advapi32.dll");
    if (!h_adv)
        return 0;

    pOpen = (pfn_open_proc_tok_t)(void *)GetProcAddress(h_adv, "OpenProcessToken");
    pInfo = (pfn_get_tok_info_t)(void *)GetProcAddress(h_adv, "GetTokenInformation");
    pCnt  = (pfn_get_sid_cnt_t)(void *)GetProcAddress(h_adv, "GetSidSubAuthorityCount");
    pSub  = (pfn_get_sid_sub_t)(void *)GetProcAddress(h_adv, "GetSidSubAuthority");
    if (!pOpen || !pInfo || !pCnt || !pSub)
        return 0;

    if (!pOpen(GetCurrentProcess(), TOKEN_QUERY, &htok))
        return 0;
    if (pInfo(htok, TokenIntegrityLevel, buf, (DWORD)sizeof(buf), &rl)) {
        TOKEN_MANDATORY_LABEL *tml = (TOKEN_MANDATORY_LABEL *)buf;
        if (tml->Label.Sid) {
            PUCHAR cnt = pCnt(tml->Label.Sid);
            if (cnt && *cnt > 0)
                rid = *pSub(tml->Label.Sid, (DWORD)(*cnt - 1));
        }
    }
    CloseHandle(htok);
    return rid;
}

static const char *integrity_rid_name(DWORD rid)
{
    if (rid == 0)      return "UNKNOWN";
    if (rid < 0x1000u) return "UNTRUSTED";
    if (rid < 0x2000u) return "LOW_INTEGRITY";
    if (rid < 0x3000u) return "MEDIUM";
    if (rid < 0x4000u) return "HIGH";
    return "SYSTEM";
}

/* Zero-lock idle fast path: returns 1 while overlay blocks keyboard or during
 * the post-close drain + 40ms grace window; 0 with zero atomics/syscalls when idle. */
static int kbd_should_drain_now(void)
{
    DWORD grace;
    if (SM5_UNLIKELY(__atomic_load_n(&g_overlay_block_kbd, __ATOMIC_ACQUIRE)))
        return 1;
    if (SM5_UNLIKELY(__atomic_load_n(&g_kbd_close_drain_pending, __ATOMIC_ACQUIRE))) {
        __atomic_store_n(&g_kbd_close_drain_pending, 0, __ATOMIC_RELEASE);
        return 1;
    }
    grace = __atomic_load_n(&g_kbd_close_grace_until, __ATOMIC_ACQUIRE);
    if (SM5_UNLIKELY(grace != 0u)) {
        if ((int32_t)(grace - GetTickCount()) > 0)
            return 1;
        __atomic_store_n(&g_kbd_close_grace_until, 0u, __ATOMIC_RELEASE);
    }
    return 0;
}

static void __attribute__((stdcall, used, noinline))
poll_keyboard_fallback(void)
{
    int8_t  *action   = (int8_t  *)g_va.platform.dat_input_key_state;
    int8_t  *prev     = (int8_t  *)g_va.platform.dat_input_prev_state;
    uint8_t *dn_edge  = (uint8_t *)g_va.platform.dat_input_down_edge;
    uint8_t *up_edge  = (uint8_t *)g_va.platform.dat_input_up_edge;
    uint8_t *repeat   = (uint8_t *)g_va.platform.dat_input_repeat;
    double  *timers   = (double  *)g_va.platform.dat_input_hold_tmr;
    double   elapsed  = 0.0;
    uint32_t i;

    if (!action || !prev || !dn_edge || !up_edge || !repeat || !timers)
        return;

    if (SM5_UNLIKELY(kbd_should_drain_now())) {
        clear_engine_keyboard_state();
        return;
    }

    memcpy(prev, action, 0x100u);
    memset(dn_edge, 0, 0x100u);
    memset(up_edge, 0, 0x100u);

    while (g_fb_head != g_fb_tail) {
        fb_key_event_t ev = g_fb_ring[g_fb_head];
        g_fb_head = (g_fb_head + 1u) & (FB_RING_CAP - 1u);
        action[ev.dik] = ev.val;
        if (ev.val < 0)
            dn_edge[ev.dik] = 1u;
        else
            up_edge[ev.dik] = 1u;
    }

    if (!g_fb_timer_ready) {
        QueryPerformanceFrequency(&g_fb_qpf);
        QueryPerformanceCounter(&g_fb_qpc_prev);
        g_fb_timer_ready = 1;
    } else if (g_fb_qpf.QuadPart > 0) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        elapsed = (double)(now.QuadPart - g_fb_qpc_prev.QuadPart) / (double)g_fb_qpf.QuadPart;
        g_fb_qpc_prev = now;
        if (elapsed < 0.0 || elapsed > 0.25)
            elapsed = 0.0;
    }

    /* Matches repeat cadence of RG_Input_PollKeyboardEvents_R196 (TW: 0x615730). */
    for (i = 0u; i < 0x100u; i++) {
        if (action[i] < 0) {
            double t = timers[i];
            if (t == 0.0) {
                repeat[i] = 1u;
                timers[i] = elapsed;
            } else {
                double nt = t + elapsed;
                timers[i] = nt;
                if (t >= 0.26666) {
                    if (nt >= 0.33332) {
                        repeat[i] = 1u;
                        timers[i] = 0.26666;
                    } else {
                        repeat[i] = 0u;
                    }
                } else {
                    repeat[i] = (nt >= 0.26666) ? 1u : 0u;
                }
            }
        } else {
            timers[i] = 0.0;
            repeat[i] = 0u;
        }
    }
}

/* Replaces DirectInput poll calls at UpdateAllPlayerStates+0x15; 0 live XMM locally or in callers. */
static void __attribute__((naked)) stub_d1_poll_kbd_fallback(void)
{
    __asm__ __volatile__(
        "pushad\n\t"
        "call %P[fn]\n\t"
        "popad\n\t"
        "ret\n\t"
        : : [fn]"i"(poll_keyboard_fallback)
    );
}

static void __attribute__((stdcall, used, noinline))
on_post_init_dinput(int init_ret)
{
    uint8_t ok_flag = g_va.platform.dat_di8_init_ok  ? *(const uint8_t  *)g_va.platform.dat_di8_init_ok  : 0u;
    uint32_t di8    = g_va.platform.dat_di8_ptr      ? *(const uint32_t *)g_va.platform.dat_di8_ptr      : 0u;
    uint32_t kbd    = g_va.platform.dat_di_kbd_ptr   ? *(const uint32_t *)g_va.platform.dat_di_kbd_ptr   : 0u;
    uint32_t mouse  = g_va.platform.dat_di_mouse_ptr ? *(const uint32_t *)g_va.platform.dat_di_mouse_ptr : 0u;
    DWORD il_rid    = query_process_integrity_rid();

    if (ok_flag != 0u && di8 != 0u && kbd != 0u) {
        SM5_LOGI("input", "D1: DirectInput8 init OK (di8=%08X kbd=%08X mouse=%08X il=0x%04X %s)",
                 di8, kbd, mouse, (unsigned)il_rid, integrity_rid_name(il_rid));
        return;
    }

    SM5_LOGW("input", "D1: DirectInput8 init FAILED (ret=%d flag=%u di8=%08X kbd=%08X mouse=%08X il=0x%04X %s)%s",
             init_ret & 0xFF, (unsigned)ok_flag, di8, kbd, mouse,
             (unsigned)il_rid, integrity_rid_name(il_rid),
             (il_rid != 0u && il_rid < 0x2000u)
                 ? " [Low Integrity blocked from DirectInput global mutex]" : "");

    if (g_in_cfg.kbd_fallback && g_va.platform.va_d1_poll_guard) {
        uint8_t pat[12];
        int32_t rel = (int32_t)((intptr_t)stub_d1_poll_kbd_fallback -
                                (intptr_t)(g_va.platform.va_d1_poll_guard + 5u));
        pat[0] = 0xE8u;
        memcpy(pat + 1, &rel, 4);
        memset(pat + 5, 0x90, 7);
        if (sm5_hook_patch_masked(g_va.platform.va_d1_poll_guard,
                                  k_exp_d1_poll_guard, k_msk_d1_poll_guard,
                                  pat, 12u, "D1 Win32KbdFallback")) {
            fb_clear_ring();
            g_kbd_fallback_active = 1;
            SM5_LOGI("input", "D1: Win32 WM_KEY* keyboard fallback ACTIVATED");
        }
    }
}

/* Wraps startup-only InitDirectInput call inside App_CreateDevice; 0 live XMM locally or in callers. */
static void __attribute__((naked)) stub_d1_init_dinput(void)
{
    __asm__ __volatile__(
        "push dword ptr [esp+4]\n\t"
        "call dword ptr [%P[orig]]\n\t"
        "add  esp, 4\n\t"
        "pushad\n\t"
        "push eax\n\t"
        "call %P[fn]\n\t"
        "popad\n\t"
        "ret\n\t"
        : : [orig]"i"(&g_d1_orig_init_va),
            [fn]"i"(on_post_init_dinput)
    );
}

/* ---- A2: DirectInput8 buffered event filter (Alt+Enter & Overlay capture) ---- */
static void __attribute__((stdcall, used, noinline))
filter_dinput_events(DWORD count)
{
    const int8_t *action;
    sm5_di_event_t *evs;
    uint32_t alt_held = 0u;
    DWORD i;
    int drain_now;

    /* When overlay menu blocks keyboard—or during the post-close drain + 40ms grace
     * window—clear all 6 engine keyboard arrays + fallback ring BEFORE the count==0
     * early return, neutralize every buffered DirectInput event, track pressed DIKs
     * so their later key-up is also swallowed, and drain any overflow (>10 events). */
    drain_now = kbd_should_drain_now();
    if (SM5_UNLIKELY(drain_now)) {
        clear_engine_keyboard_state();
        if (count > 0u && g_di_event_buf_va) {
            DWORD capped = (count > 10u) ? 10u : count;
            evs = (sm5_di_event_t *)g_di_event_buf_va;
            for (i = 0u; i < capped; i++) {
                int is_down = ((int8_t)(evs[i].dwData & 0xFFu)) < 0;
                dik_track_blocked_event(evs[i].dwOfs, is_down);
                evs[i].dwOfs  = 0xFFu;
                evs[i].dwData = 0u;
            }
            if (count >= 10u)
                drain_dinput_kbd_overflow();
        }
        return;
    }

    if (count == 0u || !g_di_event_buf_va)
        return;
    if (count > 10u)
        count = 10u;

    evs = (sm5_di_event_t *)g_di_event_buf_va;

    /* Swallow matching key-up events for keys that were pressed while the overlay
     * was open (including Esc / ToggleHotkey / Alt), while letting fresh key-downs through. */
    if (SM5_UNLIKELY(g_dik_swallow_up_cnt > 0u)) {
        for (i = 0u; i < count; i++) {
            DWORD dik = evs[i].dwOfs;
            if (dik < 256u && g_dik_swallow_up[dik]) {
                int is_down = ((int8_t)(evs[i].dwData & 0xFFu)) < 0;
                g_dik_swallow_up[dik] = 0u;
                if (g_dik_swallow_up_cnt > 0u)
                    g_dik_swallow_up_cnt--;
                if (!is_down) {
                    evs[i].dwOfs  = 0xFFu;
                    evs[i].dwData = 0u;
                }
            }
        }
    }

    if (!g_alt_enter_filter || !g_va.platform.dat_input_key_state)
        return;

    action = (const int8_t *)g_va.platform.dat_input_key_state;
    if (action[DIK_LMENU_SC] < 0) alt_held |= 1u;
    if (action[DIK_RMENU_SC] < 0) alt_held |= 2u;

    for (i = 0u; i < count; i++) {
        DWORD dik = evs[i].dwOfs;
        int is_down = ((int8_t)(evs[i].dwData & 0xFFu)) < 0;

        if (dik == DIK_LMENU_SC) {
            if (is_down) alt_held |= 1u; else alt_held &= ~1u;
        } else if (dik == DIK_RMENU_SC) {
            if (is_down) alt_held |= 2u; else alt_held &= ~2u;
        } else if (dik == DIK_RETURN_SC || dik == DIK_NUMPADENTER_SC) {
            uint32_t bit = (dik == DIK_RETURN_SC) ? 1u : 2u;
            if (is_down) {
                int with_alt = (alt_held != 0u) || ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0);
                if (!with_alt) {
                    DWORD deadline = g_alt_enter_swallow_until;
                    if (deadline != 0u && (int)(deadline - GetTickCount()) > 0)
                        with_alt = 1;
                }
                if (with_alt) {
                    g_dik_enter_swallowed |= bit;
                    evs[i].dwOfs  = 0xFFu;
                    evs[i].dwData = 0u;
                }
            } else if ((g_dik_enter_swallowed & bit) != 0u) {
                g_dik_enter_swallowed &= ~bit;
                evs[i].dwOfs  = 0xFFu;
                evs[i].dwData = 0u;
            }
        }
    }
}

/* Mid-function hook after R_memset in PollKeyboardEvents; 0 live XMM locally or in callers. */
static void __attribute__((naked)) hook_a2_filter_dinput_events(void)
{
    __asm__ __volatile__(
        "pushfd\n\t"
        "pushad\n\t"
        "push ebp\n\t"
        "call %P[fn]\n\t"
        "popad\n\t"
        "popfd\n\t"
        "mov  edx, dword ptr [%P[buf]]\n\t"
        "jmp  dword ptr [%P[ret]]\n\t"
        : : [fn]"i"(filter_dinput_events),
            [buf]"i"(&g_di_event_buf_va),
            [ret]"i"(&g_a2_resume_va)
    );
}

/* ---- P7A: DirectInput8 Gamepad Anti-Passthrough & 1P Snapshot Detour ---- */
static uint32_t pad_get_device_entries(uintptr_t **out_entries)
{
    uintptr_t begin, end;
    size_t span;
    uint32_t count;

    if (!g_va.platform.dat_input_vec_begin || !g_va.platform.dat_input_vec_end)
        return 0u;
    begin = *(const volatile uintptr_t *)g_va.platform.dat_input_vec_begin;
    end   = *(const volatile uintptr_t *)g_va.platform.dat_input_vec_end;
    if (!sm5_is_user_ptr(begin) || !sm5_is_user_ptr(end) || end <= begin)
        return 0u;
    span = (size_t)(end - begin);
    if ((span & 7u) != 0u)
        return 0u;
    count = (uint32_t)(span / 8u);
    if (count > 16u)
        count = 16u;
    *out_entries = (uintptr_t *)begin;
    return count;
}

static void pad_restore_shadows(void)
{
    uintptr_t *entries = NULL;
    uint32_t dev_cnt, i, s;

    if (g_pad_shadow_count == 0u)
        return;
    dev_cnt = pad_get_device_entries(&entries);
    for (i = 0u; i < dev_cnt; i++) {
        uint8_t *so = (uint8_t *)entries[i * 2u + 1u];
        if (!sm5_is_valid_ptr(so))
            continue;
        for (s = 0u; s < g_pad_shadow_count; s++) {
            if (g_pad_shadows[s].state_obj == (void *)so) {
                uint32_t btn_cnt = *(const uint32_t *)(so + SM5_OFF_PAD_BTN_CNT);
                uint32_t pov_sz  = *(const uint32_t *)(so + SM5_OFF_PAD_POV_SZ);
                float   *btn_cur = *(float * const *)(so + SM5_OFF_PAD_BTN_CUR);
                uint32_t n_btn   = g_pad_shadows[s].btn_cnt;
                uint32_t n_pov   = g_pad_shadows[s].pov_sz;

                if (btn_cnt > WIN_PAD_MAX_BTNS) btn_cnt = WIN_PAD_MAX_BTNS;
                if (n_btn > btn_cnt) n_btn = btn_cnt;
                if (n_btn > 0u && sm5_is_valid_ptr(btn_cur))
                    memcpy(btn_cur, g_pad_shadows[s].btn_cur, n_btn * sizeof(float));

                if (pov_sz > 4u) pov_sz = 4u;
                if (n_pov > pov_sz) n_pov = pov_sz;
                if (n_pov > 0u)
                    memcpy(so + SM5_OFF_PAD_POV_CUR, g_pad_shadows[s].pov_cur, n_pov);
                break;
            }
        }
    }
}

static void pad_capture_and_zero_all(void)
{
    uintptr_t *entries = NULL;
    uint32_t dev_cnt, i, b;
    win_dinput_pad_snap_t snap;

    memset(&snap, 0, sizeof(snap));
    g_pad_shadow_count = 0u;

    dev_cnt = pad_get_device_entries(&entries);
    for (i = 0u; i < dev_cnt; i++) {
        uint8_t  *so = (uint8_t *)entries[i * 2u + 1u];
        uint32_t  axis_cnt, btn_cnt, pov_sz;
        float    *axes_cur, *axes_prev, *axes_rep;
        double   *axes_tmr;
        float    *btn_cur, *btn_down, *btn_up, *btn_prev, *btn_rep;
        double   *btn_tmr;

        if (!sm5_is_valid_ptr(so))
            continue;

        axis_cnt = *(const uint32_t *)(so + SM5_OFF_PAD_AXIS_CNT);
        btn_cnt  = *(const uint32_t *)(so + SM5_OFF_PAD_BTN_CNT);
        pov_sz   = *(const uint32_t *)(so + SM5_OFF_PAD_POV_SZ);
        if (axis_cnt > 32u)  axis_cnt = 32u;
        if (btn_cnt  > 128u) btn_cnt  = 128u;
        if (pov_sz   > 4u)   pov_sz   = 4u;

        axes_cur  = *(float  * const *)(so + SM5_OFF_PAD_AXES_CUR);
        axes_prev = *(float  * const *)(so + SM5_OFF_PAD_AXES_PREV);
        axes_rep  = *(float  * const *)(so + SM5_OFF_PAD_AXES_REPEAT);
        axes_tmr  = *(double * const *)(so + SM5_OFF_PAD_AXES_TIMERS);
        btn_cur   = *(float  * const *)(so + SM5_OFF_PAD_BTN_CUR);
        btn_down  = *(float  * const *)(so + SM5_OFF_PAD_BTN_DOWN);
        btn_up    = *(float  * const *)(so + SM5_OFF_PAD_BTN_UP);
        btn_prev  = *(float  * const *)(so + SM5_OFF_PAD_BTN_PREV);
        btn_rep   = *(float  * const *)(so + SM5_OFF_PAD_BTN_REPEAT);
        btn_tmr   = *(double * const *)(so + SM5_OFF_PAD_BTN_TIMERS);

        /* 1) Save stateful btn_cur + inline pov_cur shadow for next poll's edge detection */
        if (g_pad_shadow_count < WIN_PAD_MAX_DEVS) {
            pad_dev_shadow_t *sh = &g_pad_shadows[g_pad_shadow_count++];
            uint32_t n_btn = (btn_cnt > WIN_PAD_MAX_BTNS) ? WIN_PAD_MAX_BTNS : btn_cnt;
            sh->state_obj = (void *)so;
            sh->btn_cnt   = n_btn;
            sh->pov_sz    = pov_sz;
            if (n_btn > 0u && sm5_is_valid_ptr(btn_cur))
                memcpy(sh->btn_cur, btn_cur, n_btn * sizeof(float));
            else
                sh->btn_cnt = 0u;
            if (pov_sz > 0u)
                memcpy(sh->pov_cur, so + SM5_OFF_PAD_POV_CUR, pov_sz);
        }

        /* 2) Snapshot 1P (index 0) for Phase 7 overlay DirectInput navigation */
        if (i == 0u) {
            uint32_t n_mask = (btn_cnt > 32u) ? 32u : btn_cnt;
            snap.valid = 1u;
            if (n_mask > 0u && sm5_is_valid_ptr(btn_cur)) {
                for (b = 0u; b < n_mask; b++) {
                    if (btn_cur[b] != 0.0f)
                        snap.btn_mask |= (1u << b);
                }
            }
            if (pov_sz > 0u)
                snap.pov_bits = *(const uint8_t *)(so + SM5_OFF_PAD_POV_CUR);
            if (sm5_is_valid_ptr(axes_cur)) {
                if (axis_cnt > 0u) snap.lx = axes_cur[0];
                if (axis_cnt > 1u) snap.ly = axes_cur[1];
                if (axis_cnt > 2u) snap.rx = axes_cur[2];
                if (axis_cnt > 3u) snap.ry = axes_cur[3];
            }
        }

        /* 3) Zero all 12 game-visible gamepad fields (axes_timers is 2 * axis_cnt doubles) */
        if (axis_cnt > 0u) {
            if (sm5_is_valid_ptr(axes_cur))  memset(axes_cur,  0, axis_cnt * sizeof(float));
            if (sm5_is_valid_ptr(axes_prev)) memset(axes_prev, 0, axis_cnt * sizeof(float));
            if (sm5_is_valid_ptr(axes_rep))  memset(axes_rep,  0, axis_cnt * sizeof(float));
            if (sm5_is_valid_ptr(axes_tmr))  memset(axes_tmr,  0, 2u * axis_cnt * sizeof(double));
        }
        if (pov_sz > 0u) {
            memset(so + SM5_OFF_PAD_POV_CUR,  0, pov_sz);
            memset(so + SM5_OFF_PAD_POV_PREV, 0, pov_sz);
        }
        if (btn_cnt > 0u) {
            if (sm5_is_valid_ptr(btn_cur))  memset(btn_cur,  0, btn_cnt * sizeof(float));
            if (sm5_is_valid_ptr(btn_down)) memset(btn_down, 0, btn_cnt * sizeof(float));
            if (sm5_is_valid_ptr(btn_up))   memset(btn_up,   0, btn_cnt * sizeof(float));
            if (sm5_is_valid_ptr(btn_prev)) memset(btn_prev, 0, btn_cnt * sizeof(float));
            if (sm5_is_valid_ptr(btn_rep))  memset(btn_rep,  0, btn_cnt * sizeof(float));
            if (sm5_is_valid_ptr(btn_tmr))  memset(btn_tmr,  0, btn_cnt * sizeof(double));
        }
    }

    AcquireSRWLockExclusive(&g_pad_snap_lock);
    g_dinput_pad_snap = snap;
    ReleaseSRWLockExclusive(&g_pad_snap_lock);
}

static int pad_any_button_or_pov_held(void)
{
    uintptr_t *entries = NULL;
    uint32_t dev_cnt, i, b, p;

    dev_cnt = pad_get_device_entries(&entries);
    for (i = 0u; i < dev_cnt; i++) {
        uint8_t *so = (uint8_t *)entries[i * 2u + 1u];
        uint32_t btn_cnt, pov_sz;
        const float *btn_cur;

        if (!sm5_is_valid_ptr(so))
            continue;
        btn_cnt = *(const uint32_t *)(so + SM5_OFF_PAD_BTN_CNT);
        pov_sz  = *(const uint32_t *)(so + SM5_OFF_PAD_POV_SZ);
        if (btn_cnt > 128u) btn_cnt = 128u;
        if (pov_sz  > 4u)   pov_sz  = 4u;

        btn_cur = *(float * const *)(so + SM5_OFF_PAD_BTN_CUR);
        if (btn_cnt > 0u && sm5_is_valid_ptr(btn_cur)) {
            for (b = 0u; b < btn_cnt; b++) {
                if (btn_cur[b] != 0.0f)
                    return 1;
            }
        }
        for (p = 0u; p < pov_sz; p++) {
            if (*(const uint8_t *)(so + SM5_OFF_PAD_POV_CUR + p) != 0u)
                return 1;
        }
    }
    return 0;
}

/* Direct C __cdecl detour on RG_Input_PollAllGamepads_S283 (0 live XMM at sole callsite). */
static int __cdecl hook_poll_all_gamepads(void)
{
    int blocked = g_overlay_block_pad;
    int ret;

    if (SM5_LIKELY(!blocked && !g_pad_was_blocked))
        return g_orig_poll_gamepads ? g_orig_poll_gamepads() : 0;

    if (g_pad_was_blocked)
        pad_restore_shadows();

    ret = g_orig_poll_gamepads ? g_orig_poll_gamepads() : 0;

    if (blocked) {
        g_pad_was_blocked    = 1;
        g_pad_release_latch  = 0;
        g_pad_latch_deadline = 0u;
        pad_capture_and_zero_all();
    } else {
        /* Post-close release latch: keep zeroing game-visible gamepad state until
         * any closing button (B / LB+RB+Back) is released (capped at 1500ms) so
         * neither the press nor the release leaks into the game. */
        DWORD now = GetTickCount();
        if (!g_pad_release_latch) {
            g_pad_release_latch  = 1;
            g_pad_latch_deadline = now + 1500u;
        }
        if (pad_any_button_or_pov_held() && (int32_t)(g_pad_latch_deadline - now) > 0) {
            pad_capture_and_zero_all();
        } else {
            /* Zero the final transition frame to swallow any btn_up edge, then unblock. */
            pad_capture_and_zero_all();
            g_pad_was_blocked    = 0;
            g_pad_release_latch  = 0;
            g_pad_latch_deadline = 0u;
            g_pad_shadow_count   = 0u;
            AcquireSRWLockExclusive(&g_pad_snap_lock);
            memset(&g_dinput_pad_snap, 0, sizeof(g_dinput_pad_snap));
            ReleaseSRWLockExclusive(&g_pad_snap_lock);
        }
    }

    return ret;
}

/* ---- Lifecycle ---- */
static int install_k1_and_d1(void)
{
    int ok = 0;

    if (!g_in_cfg.key_exclusive && !g_k1_installed && g_va.platform.va_k1_di_kbd_coop) {
        if (sm5_hook_patch_masked(g_va.platform.va_k1_di_kbd_coop,
                                  k_exp_k1_push5, NULL, k_pat_k1_push6, 2u,
                                  "K1 DInputKbdNonExcl")) {
            g_k1_installed = 1;
            ok++;
        }
    }

    if (!g_d1_installed && g_va.platform.va_d1_call_init_di && g_va.platform.fn_init_dinput) {
        g_d1_orig_init_va = g_va.platform.fn_init_dinput;
        if (sm5_hook_patch_rel_call(g_va.platform.va_d1_call_init_di,
                                    (void *)stub_d1_init_dinput,
                                    g_va.platform.fn_init_dinput,
                                    NULL, "D1 DInputInitDiag")) {
            g_d1_installed = 1;
            ok++;
        }
    }
    return ok;
}

int win_input_early_init(void)
{
    return install_k1_and_d1();
}

void win_input_set_alt_enter_filter(int enabled)
{
    g_alt_enter_filter = enabled ? 1 : 0;
}

int win_input_install(int alt_enter_enabled)
{
    int ok = install_k1_and_d1();

    g_alt_enter_filter = alt_enter_enabled ? 1 : 0;

    if (!g_in_cfg.key_exclusive && g_va.platform.dat_di_kbd_ptr) {
        uint32_t kbd = *(const uint32_t *)g_va.platform.dat_di_kbd_ptr;
        if (kbd != 0u)
            SM5_LOGW("input", "K1: DInput keyboard device already initialized (0x%08X)", kbd);
    }

    /* Install A2 unconditionally so both Alt+Enter filtering and future overlay
     * keyboard blocking work with 0 idle-frame overhead. */
    if (!g_a2_installed && g_va.platform.va_a2_di_event_loop &&
        g_va.platform.va_a2_di_event_resume && g_va.platform.dat_di_event_buf) {
        g_a2_resume_va    = g_va.platform.va_a2_di_event_resume;
        g_di_event_buf_va = g_va.platform.dat_di_event_buf;
        if (sm5_hook_verify_abs32_operand(g_va.platform.va_a2_di_event_loop, 1u, g_di_event_buf_va) &&
            sm5_hook_install_replace(g_va.platform.va_a2_di_event_loop,
                                     k_exp_a2_mov_edx, k_msk_a2_mov_edx, 5u,
                                     (void *)hook_a2_filter_dinput_events,
                                     "A2 DInputEventFilter")) {
            g_a2_installed = 1;
            ok++;
        }
    }

    if (!g_pad_installed && g_va.platform.fn_poll_all_gamepads &&
        g_va.platform.dat_input_vec_begin && g_va.platform.dat_input_vec_end) {
        if (sm5_hook_install_detour(g_va.platform.fn_poll_all_gamepads,
                                    k_exp_poll_gamepads, NULL, 6u,
                                    (void *)hook_poll_all_gamepads,
                                    (void **)&g_orig_poll_gamepads,
                                    "P7A PollAllGamepads")) {
            g_pad_installed = 1;
            ok++;
        }
    }

    SM5_LOGI("input", "Active: K1=%d(excl=%d) D1=%d(fb=%d) A2=%d Pad=%d",
             g_k1_installed, g_in_cfg.key_exclusive, g_d1_installed,
             g_in_cfg.kbd_fallback, g_a2_installed, g_pad_installed);
    return ok;
}
