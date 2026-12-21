/* ============================================================================
 * ui_overlay_input.c - Phase 7C Overlay Input Subsystem
 *
 * Implements:
 *   - 128-slot SRWLOCK ring buffer for WndProc discrete events (with sticky
 *     focus/capture-loss flags and release-event priority on overflow)
 *   - In-place WM_MOUSEMOVE coalescing (immune to 1000-8000 Hz mice)
 *   - Client-rect -> BackBuffer coordinate mapping
 *   - I4 text-box focus gate + UTF-16 surrogate assembly + Ctrl+V UTF-8 paste
 *   - Hotkey recorder with Level-3 exclusive preemption, full-frame suppression,
 *     gamepad B cancel, and UTF-8 keycap formatter
 *   - Lazily loaded XInput (connected-only per frame, WM_DEVICECHANGE + 1 Hz
 *     offline sweep) with strictly mutually exclusive DirectInput shadow fallback
 *   - Automatic KBM <-> Gamepad mode switching, deadzone, repeat acceleration
 * ============================================================================ */
#include "ui/ui_overlay_input.h"
#include "ui/ui_overlay_font.h"
#include "platform/win_input.h"
#include "platform/win_ime.h"
#include "core/sm5_log.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* ---- Constants ---- */
#define UI_EV_RING_CAP          128u
#define UI_PAD_STICK_DEADZONE   0.45f
#define UI_PAD_TRIGGER_THRESH   80u
#define UI_PAD_REP_DELAY_SEC    0.36f
#define UI_PAD_REP_SLOW_SEC     0.110f
#define UI_PAD_REP_FAST_SEC     0.055f
#define UI_PAD_REP_ACCEL_SEC    1.10f
#define UI_XINPUT_PROBE_MS      1000u

#ifndef WM_MOUSEHWHEEL
#define WM_MOUSEHWHEEL          0x020E
#endif
#ifndef WM_UNICHAR
#define WM_UNICHAR              0x0109
#endif
#ifndef UNICODE_NOCHAR
#define UNICODE_NOCHAR          0xFFFF
#endif
#ifndef WM_XBUTTONDOWN
#define WM_XBUTTONDOWN          0x020B
#endif
#ifndef WM_XBUTTONUP
#define WM_XBUTTONUP            0x020C
#endif
#ifndef WM_XBUTTONDBLCLK
#define WM_XBUTTONDBLCLK        0x020D
#endif
#ifndef WM_CAPTURECHANGED
#define WM_CAPTURECHANGED       0x0215
#endif

/* ---- Minimal XInput ABI (zero static IAT dependency) ---- */
typedef struct sm5_xinput_gamepad_s {
    WORD  wButtons;
    BYTE  bLeftTrigger;
    BYTE  bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
} sm5_xinput_gamepad_t;

typedef struct sm5_xinput_state_s {
    DWORD                dwPacketNumber;
    sm5_xinput_gamepad_t Gamepad;
} sm5_xinput_state_t;

typedef DWORD (WINAPI *pfn_xinput_get_state_t)(DWORD dwUserIndex, sm5_xinput_state_t *pState);

#define SM5_XINPUT_DPAD_UP      0x0001u
#define SM5_XINPUT_DPAD_DOWN    0x0002u
#define SM5_XINPUT_DPAD_LEFT    0x0004u
#define SM5_XINPUT_DPAD_RIGHT   0x0008u
#define SM5_XINPUT_START        0x0010u
#define SM5_XINPUT_BACK         0x0020u
#define SM5_XINPUT_LTHUMB       0x0040u
#define SM5_XINPUT_RTHUMB       0x0080u
#define SM5_XINPUT_LSHOULDER    0x0100u
#define SM5_XINPUT_RSHOULDER    0x0200u
#define SM5_XINPUT_A            0x1000u
#define SM5_XINPUT_B            0x2000u
#define SM5_XINPUT_X            0x4000u
#define SM5_XINPUT_Y            0x8000u

/* ---- Queued Discrete WndProc Events ---- */
typedef enum ui_ev_type_e {
    UI_EV_MOUSE_BTN   = 1,
    UI_EV_MOUSE_WHEEL = 2,
    UI_EV_KEY         = 3,
    UI_EV_CHAR        = 4
} ui_ev_type_t;

typedef struct ui_ev_s {
    uint8_t  type;
    uint8_t  sub;       /* mouse btn idx / wheel axis (0=Y,1=X) / key flags (bit0=down, bit1=rep) */
    uint8_t  btn_act;   /* 0=up, 1=down, 2=dblclk */
    uint8_t  pad0;
    uint32_t a;         /* vk / codepoint */
    uint32_t b;         /* mods sampled at event time */
    int32_t  x;         /* client X or wheel delta */
    int32_t  y;         /* client Y */
    int32_t  cw;        /* client width at event time */
    int32_t  ch;        /* client height at event time */
} ui_ev_t;

/* ---- Module State ---- */
static struct {
    int            initialized;
    volatile LONG  overlay_open;
    volatile LONG  text_focus;
    volatile LONG  hk_capturing;

    /* Serializes exclusive/IME gate transitions across UI & render threads */
    SRWLOCK        gate_lock;

    /* Ring buffer, coalesced WM_MOUSEMOVE & sticky flags (protected by q_lock) */
    SRWLOCK        q_lock;
    ui_ev_t        ring[UI_EV_RING_CAP];
    uint32_t       q_head;
    uint32_t       q_tail;
    uint32_t       q_count;
    uint32_t       q_high_water;
    uint32_t       q_dropped;

    int            pending_move_valid;
    int32_t        pending_move_x;
    int32_t        pending_move_y;
    int32_t        pending_move_cw;
    int32_t        pending_move_ch;
    uint32_t       mousemove_coalesced;

    int            pending_focus_lost;
    int            pending_capture_lost;
    int            pending_open_reset;

    HWND           last_hwnd;
    uint16_t       utf16_high_surrogate;

    /* Render-thread persistent KBM & timing state */
    LARGE_INTEGER  qpf;
    LARGE_INTEGER  last_frame_qpc;
    int            has_last_qpc;
    ui_input_mode_t active_mode;
    float          mouse_x;
    float          mouse_y;
    int            has_mouse_pos;
    uint8_t        mouse_down[UI_MOUSE_BTN_COUNT];
    uint8_t        key_down[256];

    /* Hotkey recorder state (render thread) */
    uint32_t       hk_owner_id;
    uint32_t       hk_initial_packed;
    uint32_t       hk_result_packed;
    uint32_t       hk_preview_mods;
    ui_hk_status_t hk_status;

    /* Lazy XInput state (render thread) */
    int                    xinput_load_attempted;
    HMODULE                xinput_mod;
    pfn_xinput_get_state_t pXInputGetState;
    uint32_t               xinput_connected_mask;
    uint32_t               last_devchange_gen;
    DWORD                  last_offline_probe_ms;
    uint32_t               offline_probe_cursor;
    int                    initial_probe_done;
    uint32_t               xinput_probes_total;
    uint32_t               xinput_last_us;
    int                    dinput_fallback_active;

    /* Unified gamepad persistent state (render thread) */
    uint32_t       prev_pad_down;
    int            prev_toggle_combo;
    float          dir_hold_sec[4];
    float          dir_next_rep[4];
} g_in;

/* ---- Helpers ---- */
static uint32_t sample_current_mods(void)
{
    uint32_t m = 0u;
    if (GetKeyState(VK_CONTROL) & 0x8000) m |= WIN_MOD_CTRL;
    if (GetKeyState(VK_MENU)    & 0x8000) m |= WIN_MOD_ALT;
    if (GetKeyState(VK_SHIFT)   & 0x8000) m |= WIN_MOD_SHIFT;
    return m;
}

static void sync_exclusive_gate_locked(void)
{
    int tf = (InterlockedCompareExchange(&g_in.text_focus, 0, 0) != 0);
    int hk = (InterlockedCompareExchange(&g_in.hk_capturing, 0, 0) != 0);
    int op = (InterlockedCompareExchange(&g_in.overlay_open, 0, 0) != 0);
    win_ime_set_overlay_want_text((op && tf && !hk) ? 1 : 0);
    win_input_set_overlay_exclusive((op && (tf || hk)) ? 1 : 0);
}

static HWND get_last_hwnd_safe(void)
{
    HWND hw;
    AcquireSRWLockShared(&g_in.q_lock);
    hw = g_in.last_hwnd;
    ReleaseSRWLockShared(&g_in.q_lock);
    return hw;
}

static void get_client_size(HWND hWnd, int32_t *out_w, int32_t *out_h)
{
    RECT rc;
    if (hWnd && GetClientRect(hWnd, &rc) && rc.right > rc.left && rc.bottom > rc.top) {
        *out_w = (int32_t)(rc.right - rc.left);
        *out_h = (int32_t)(rc.bottom - rc.top);
    } else {
        *out_w = 0;
        *out_h = 0;
    }
}

static void map_client_to_bb(int32_t cx, int32_t cy, int32_t cw, int32_t ch,
                             uint32_t bb_w, uint32_t bb_h, float *ox, float *oy)
{
    float fx = (float)cx;
    float fy = (float)cy;
    if (cw > 0 && ch > 0 && bb_w > 0u && bb_h > 0u) {
        fx = fx * ((float)bb_w / (float)cw);
        fy = fy * ((float)bb_h / (float)ch);
    }
    if (bb_w > 0u) {
        if (fx < 0.0f) fx = 0.0f;
        if (fx > (float)(bb_w - 1u)) fx = (float)(bb_w - 1u);
    }
    if (bb_h > 0u) {
        if (fy < 0.0f) fy = 0.0f;
        if (fy > (float)(bb_h - 1u)) fy = (float)(bb_h - 1u);
    }
    *ox = fx;
    *oy = fy;
}

static int is_release_event(const ui_ev_t *ev)
{
    if (ev->type == UI_EV_MOUSE_BTN && ev->btn_act == 0u)
        return 1;
    if (ev->type == UI_EV_KEY && (ev->sub & 1u) == 0u)
        return 1;
    return 0;
}

static void ring_push_locked(const ui_ev_t *ev)
{
    if (g_in.q_count >= UI_EV_RING_CAP) {
        /* Never drop release events if a lower-priority wheel/repeat event can be evicted */
        if (is_release_event(ev)) {
            uint32_t k;
            for (k = 0u; k < g_in.q_count; k++) {
                uint32_t idx = (g_in.q_head + g_in.q_count - 1u - k) & (UI_EV_RING_CAP - 1u);
                const ui_ev_t *cand = &g_in.ring[idx];
                if (cand->type == UI_EV_MOUSE_WHEEL ||
                    (cand->type == UI_EV_KEY && (cand->sub & 2u) != 0u)) {
                    g_in.ring[idx] = *ev;
                    g_in.q_dropped++;
                    return;
                }
            }
        }
        g_in.q_dropped++;
        return;
    }
    g_in.ring[g_in.q_tail] = *ev;
    g_in.q_tail = (g_in.q_tail + 1u) & (UI_EV_RING_CAP - 1u);
    g_in.q_count++;
    if (g_in.q_count > g_in.q_high_water)
        g_in.q_high_water = g_in.q_count;
}

static int is_modifier_vk(uint32_t vk)
{
    switch (vk) {
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
    case VK_LWIN:
    case VK_RWIN:
        return 1;
    default:
        return 0;
    }
}

static size_t encode_utf8_cp(uint32_t cp, char out[4])
{
    if (cp < 0x80u) {
        out[0] = (char)cp;
        return 1;
    } else if (cp < 0x800u) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    } else if (cp < 0x10000u) {
        if (cp >= 0xD800u && cp <= 0xDFFFu)
            return 0;
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3;
    } else if (cp <= 0x10FFFFu) {
        out[0] = (char)(0xF0u | (cp >> 18));
        out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[3] = (char)(0x80u | (cp & 0x3Fu));
        return 4;
    }
    return 0;
}

/* ---- Lazy XInput Loading & Stall-Free Probing ---- */
static void xinput_ensure_loaded(void)
{
    static const char *const k_dlls[] = {
        "xinput1_4.dll",
        "xinput9_1_0.dll",
        "xinput1_3.dll"
    };
    size_t i;

    if (g_in.xinput_load_attempted)
        return;
    g_in.xinput_load_attempted = 1;

    for (i = 0; i < SM5_ARRAY_LEN(k_dlls); i++) {
        HMODULE mod = LoadLibraryA(k_dlls[i]);
        if (!mod)
            continue;
        g_in.pXInputGetState = (pfn_xinput_get_state_t)(void *)GetProcAddress(mod, "XInputGetState");
        if (g_in.pXInputGetState) {
            g_in.xinput_mod = mod;
            SM5_LOGI("ui_in", "Lazy-loaded %s for overlay gamepad navigation", k_dlls[i]);
            return;
        }
        FreeLibrary(mod);
    }
    SM5_LOGI("ui_in", "XInput DLL unavailable; using DirectInput shadow fallback only");
}

static float norm_xinput_stick(SHORT v)
{
    float f = (v < 0) ? ((float)v / 32768.0f) : ((float)v / 32767.0f);
    if (f < -1.0f) f = -1.0f;
    if (f >  1.0f) f =  1.0f;
    return f;
}

/* Polls connected XInput slots every frame and offline slots only on
 * WM_DEVICECHANGE or 1 Hz rotating single-slot sweep (zero stall).
 * Returns 1 if an XInput controller is active (fills out_mask & axes), 0 otherwise. */
static int poll_xinput_primary(uint32_t *out_mask, int *out_slot,
                               float *olx, float *oly, float *orx, float *ory)
{
    LARGE_INTEGER t0, t1;
    DWORD now_ms;
    uint32_t dev_gen;
    int probe_all_offline = 0;
    int probe_one_slot = -1;
    uint32_t s;
    int found = 0;
    sm5_xinput_state_t best_state;
    int best_slot = -1;

    *out_mask = 0u;
    *out_slot = -1;
    *olx = *oly = *orx = *ory = 0.0f;

    xinput_ensure_loaded();
    if (!g_in.pXInputGetState)
        return 0;

    QueryPerformanceCounter(&t0);
    now_ms  = GetTickCount();
    dev_gen = win_input_get_device_change_gen();

    if (!g_in.initial_probe_done || dev_gen != g_in.last_devchange_gen) {
        g_in.initial_probe_done    = 1;
        g_in.last_devchange_gen    = dev_gen;
        g_in.last_offline_probe_ms = now_ms;
        probe_all_offline = 1;
    } else if ((DWORD)(now_ms - g_in.last_offline_probe_ms) >= UI_XINPUT_PROBE_MS) {
        g_in.last_offline_probe_ms = now_ms;
        for (s = 0u; s < 4u; s++) {
            uint32_t cand = (g_in.offline_probe_cursor + s) & 3u;
            if ((g_in.xinput_connected_mask & (1u << cand)) == 0u) {
                probe_one_slot = (int)cand;
                g_in.offline_probe_cursor = (cand + 1u) & 3u;
                break;
            }
        }
    }

    memset(&best_state, 0, sizeof(best_state));
    for (s = 0u; s < 4u; s++) {
        int connected = ((g_in.xinput_connected_mask & (1u << s)) != 0u);
        int do_poll   = connected || probe_all_offline || ((int)s == probe_one_slot);
        sm5_xinput_state_t st;
        DWORD err;

        if (!do_poll)
            continue;

        g_in.xinput_probes_total++;
        memset(&st, 0, sizeof(st));
        err = g_in.pXInputGetState(s, &st);
        if (err == ERROR_SUCCESS) {
            g_in.xinput_connected_mask |= (1u << s);
            if (!found) {
                found      = 1;
                best_state = st;
                best_slot  = (int)s;
            }
        } else {
            g_in.xinput_connected_mask &= ~(1u << s);
        }
    }

    QueryPerformanceCounter(&t1);
    if (g_in.qpf.QuadPart > 0) {
        g_in.xinput_last_us = (uint32_t)(((t1.QuadPart - t0.QuadPart) * 1000000LL) / g_in.qpf.QuadPart);
    }

    if (!found)
        return 0;

    {
        WORD w = best_state.Gamepad.wButtons;
        uint32_t mask = 0u;
        float lx = norm_xinput_stick(best_state.Gamepad.sThumbLX);
        float ly = -norm_xinput_stick(best_state.Gamepad.sThumbLY); /* +Y = down */
        float rx = norm_xinput_stick(best_state.Gamepad.sThumbRX);
        float ry = -norm_xinput_stick(best_state.Gamepad.sThumbRY);

        if (w & SM5_XINPUT_DPAD_UP)    mask |= UI_PAD_UP;
        if (w & SM5_XINPUT_DPAD_DOWN)  mask |= UI_PAD_DOWN;
        if (w & SM5_XINPUT_DPAD_LEFT)  mask |= UI_PAD_LEFT;
        if (w & SM5_XINPUT_DPAD_RIGHT) mask |= UI_PAD_RIGHT;
        if (w & SM5_XINPUT_A)          mask |= UI_PAD_A;
        if (w & SM5_XINPUT_B)          mask |= UI_PAD_B;
        if (w & SM5_XINPUT_X)          mask |= UI_PAD_X;
        if (w & SM5_XINPUT_Y)          mask |= UI_PAD_Y;
        if (w & SM5_XINPUT_LSHOULDER)  mask |= UI_PAD_LB;
        if (w & SM5_XINPUT_RSHOULDER)  mask |= UI_PAD_RB;
        if (w & SM5_XINPUT_BACK)       mask |= UI_PAD_BACK;
        if (w & SM5_XINPUT_START)      mask |= UI_PAD_START;
        if (w & SM5_XINPUT_LTHUMB)     mask |= UI_PAD_L3;
        if (w & SM5_XINPUT_RTHUMB)     mask |= UI_PAD_R3;

        if (best_state.Gamepad.bLeftTrigger  >= UI_PAD_TRIGGER_THRESH) mask |= UI_PAD_LT;
        if (best_state.Gamepad.bRightTrigger >= UI_PAD_TRIGGER_THRESH) mask |= UI_PAD_RT;

        if (ly < -UI_PAD_STICK_DEADZONE) mask |= UI_PAD_UP;
        if (ly >  UI_PAD_STICK_DEADZONE) mask |= UI_PAD_DOWN;
        if (lx < -UI_PAD_STICK_DEADZONE) mask |= UI_PAD_LEFT;
        if (lx >  UI_PAD_STICK_DEADZONE) mask |= UI_PAD_RIGHT;

        *out_mask = mask;
        *out_slot = best_slot;
        *olx = lx;
        *oly = ly;
        *orx = rx;
        *ory = ry;
    }
    return 1;
}

static int poll_dinput_fallback(uint32_t *out_mask,
                                float *olx, float *oly, float *orx, float *ory)
{
    win_dinput_pad_snap_t snap;
    uint32_t mask = 0u;

    *out_mask = 0u;
    *olx = *oly = *orx = *ory = 0.0f;

    if (!win_input_get_dinput_pad_snap(&snap) || !snap.valid)
        return 0;

    if (snap.pov_bits & 1u) mask |= UI_PAD_UP;
    if (snap.pov_bits & 2u) mask |= UI_PAD_DOWN;
    if (snap.pov_bits & 4u) mask |= UI_PAD_LEFT;
    if (snap.pov_bits & 8u) mask |= UI_PAD_RIGHT;

    if (snap.ly < -UI_PAD_STICK_DEADZONE) mask |= UI_PAD_UP;
    if (snap.ly >  UI_PAD_STICK_DEADZONE) mask |= UI_PAD_DOWN;
    if (snap.lx < -UI_PAD_STICK_DEADZONE) mask |= UI_PAD_LEFT;
    if (snap.lx >  UI_PAD_STICK_DEADZONE) mask |= UI_PAD_RIGHT;

    if (snap.btn_mask & (1u << 0))  mask |= UI_PAD_A;
    if (snap.btn_mask & (1u << 1))  mask |= UI_PAD_B;
    if (snap.btn_mask & (1u << 2))  mask |= UI_PAD_X;
    if (snap.btn_mask & (1u << 3))  mask |= UI_PAD_Y;
    if (snap.btn_mask & (1u << 4))  mask |= UI_PAD_LB;
    if (snap.btn_mask & (1u << 5))  mask |= UI_PAD_RB;
    if (snap.btn_mask & (1u << 6))  mask |= UI_PAD_BACK;
    if (snap.btn_mask & (1u << 7))  mask |= UI_PAD_START;
    if (snap.btn_mask & (1u << 8))  mask |= UI_PAD_L3;
    if (snap.btn_mask & (1u << 9))  mask |= UI_PAD_R3;
    if (snap.btn_mask & (1u << 10)) mask |= UI_PAD_LT;
    if (snap.btn_mask & (1u << 11)) mask |= UI_PAD_RT;

    *out_mask = mask;
    *olx = snap.lx;
    *oly = snap.ly;
    *orx = snap.rx;
    *ory = snap.ry;
    return 1;
}

/* ---- Lifecycle ---- */
int ui_input_init(void)
{
    if (g_in.initialized)
        return 1;
    memset(&g_in, 0, sizeof(g_in));
    InitializeSRWLock(&g_in.gate_lock);
    InitializeSRWLock(&g_in.q_lock);
    QueryPerformanceFrequency(&g_in.qpf);
    g_in.last_devchange_gen = win_input_get_device_change_gen();
    g_in.initialized = 1;
    return 1;
}

void ui_input_shutdown(int proc_term)
{
    if (!g_in.initialized)
        return;

    AcquireSRWLockExclusive(&g_in.gate_lock);
    InterlockedExchange(&g_in.overlay_open, 0);
    InterlockedExchange(&g_in.text_focus, 0);
    InterlockedExchange(&g_in.hk_capturing, 0);
    win_ime_set_overlay_want_text(0);
    win_input_set_overlay_exclusive(0);
    ReleaseSRWLockExclusive(&g_in.gate_lock);

    if (!proc_term && g_in.xinput_mod) {
        FreeLibrary(g_in.xinput_mod);
        g_in.xinput_mod = NULL;
        g_in.pXInputGetState = NULL;
    }
    g_in.initialized = 0;
}

static void clear_queue_locked(void)
{
    g_in.q_head = 0u;
    g_in.q_tail = 0u;
    g_in.q_count = 0u;
    g_in.pending_move_valid = 0;
    g_in.utf16_high_surrogate = 0u;
}

void ui_input_on_overlay_open_changed(int is_open)
{
    HWND hw;
    if (!g_in.initialized)
        return;

    /* Atomically update gate flags under gate_lock */
    AcquireSRWLockExclusive(&g_in.gate_lock);
    InterlockedExchange(&g_in.overlay_open, is_open ? 1 : 0);
    InterlockedExchange(&g_in.text_focus, 0);
    InterlockedExchange(&g_in.hk_capturing, 0);
    sync_exclusive_gate_locked();
    ReleaseSRWLockExclusive(&g_in.gate_lock);

    /* Clear queue and signal render thread to reset its thread-local KBM/pad/HK state */
    AcquireSRWLockExclusive(&g_in.q_lock);
    clear_queue_locked();
    g_in.pending_open_reset = 1;
    hw = g_in.last_hwnd;
    ReleaseSRWLockExclusive(&g_in.q_lock);

    if (is_open) {
        POINT pt;
        if (!hw)
            hw = GetForegroundWindow();
        if (hw && GetCursorPos(&pt) && ScreenToClient(hw, &pt)) {
            int32_t cw = 0, ch = 0;
            get_client_size(hw, &cw, &ch);
            AcquireSRWLockExclusive(&g_in.q_lock);
            g_in.pending_move_x     = pt.x;
            g_in.pending_move_y     = pt.y;
            g_in.pending_move_cw    = cw;
            g_in.pending_move_ch    = ch;
            g_in.pending_move_valid = 1;
            ReleaseSRWLockExclusive(&g_in.q_lock);
        }
    } else if (hw && GetCapture() == hw) {
        /* ReleaseCapture succeeds if called on the window's thread (WndProc toggle);
         * if called from another thread, WM_CAPTURECHANGED / next WndProc cleans up. */
        ReleaseCapture();
    }
}

/* ---- WndProc Producer (UI thread) ---- */
int ui_input_on_wndmsg(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT *out_res)
{
    ui_ev_t ev;
    int32_t cx, cy, cw, ch;

    if (!g_in.initialized)
        return 0;

    if (hWnd) {
        AcquireSRWLockExclusive(&g_in.q_lock);
        g_in.last_hwnd = hWnd;
        ReleaseSRWLockExclusive(&g_in.q_lock);
    }

    if (!InterlockedCompareExchange(&g_in.overlay_open, 0, 0))
        return 0;

    switch (msg) {
    case WM_CAPTURECHANGED:
        AcquireSRWLockExclusive(&g_in.q_lock);
        g_in.pending_capture_lost = 1;
        ReleaseSRWLockExclusive(&g_in.q_lock);
        if (out_res) *out_res = 0;
        return 1;

    case WM_MOUSEMOVE:
        cx = (int32_t)(int16_t)(lp & 0xFFFFu);
        cy = (int32_t)(int16_t)((lp >> 16) & 0xFFFFu);
        get_client_size(hWnd, &cw, &ch);
        AcquireSRWLockExclusive(&g_in.q_lock);
        if (g_in.pending_move_valid)
            g_in.mousemove_coalesced++;
        g_in.pending_move_x     = cx;
        g_in.pending_move_y     = cy;
        g_in.pending_move_cw    = cw;
        g_in.pending_move_ch    = ch;
        g_in.pending_move_valid = 1;
        ReleaseSRWLockExclusive(&g_in.q_lock);
        if (out_res) *out_res = 0;
        return 1;

    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK: {
        uint8_t btn = UI_MOUSE_LEFT;
        uint8_t act = 1u;
        if (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP || msg == WM_RBUTTONDBLCLK)
            btn = UI_MOUSE_RIGHT;
        else if (msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP || msg == WM_MBUTTONDBLCLK)
            btn = UI_MOUSE_MIDDLE;

        if (msg == WM_LBUTTONUP || msg == WM_RBUTTONUP || msg == WM_MBUTTONUP)
            act = 0u;
        else if (msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONDBLCLK || msg == WM_MBUTTONDBLCLK)
            act = 2u;

        if (msg == WM_LBUTTONDOWN && hWnd && GetCapture() != hWnd)
            SetCapture(hWnd);
        else if (msg == WM_LBUTTONUP && hWnd && GetCapture() == hWnd)
            ReleaseCapture();

        cx = (int32_t)(int16_t)(lp & 0xFFFFu);
        cy = (int32_t)(int16_t)((lp >> 16) & 0xFFFFu);
        get_client_size(hWnd, &cw, &ch);

        memset(&ev, 0, sizeof(ev));
        ev.type    = UI_EV_MOUSE_BTN;
        ev.sub     = btn;
        ev.btn_act = act;
        ev.x       = cx;
        ev.y       = cy;
        ev.cw      = cw;
        ev.ch      = ch;

        AcquireSRWLockExclusive(&g_in.q_lock);
        ring_push_locked(&ev);
        ReleaseSRWLockExclusive(&g_in.q_lock);

        if (out_res) *out_res = 0;
        return 1;
    }

    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
        memset(&ev, 0, sizeof(ev));
        ev.type = UI_EV_MOUSE_WHEEL;
        ev.sub  = (msg == WM_MOUSEHWHEEL) ? 1u : 0u;
        ev.x    = (int32_t)(int16_t)HIWORD(wp);
        AcquireSRWLockExclusive(&g_in.q_lock);
        ring_push_locked(&ev);
        ReleaseSRWLockExclusive(&g_in.q_lock);
        if (out_res) *out_res = 0;
        return 1;

    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_XBUTTONDBLCLK:
        if (out_res) *out_res = TRUE;
        return 1;

    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP: {
        int is_down = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
        int is_rep  = is_down && ((lp & 0x40000000u) != 0u);
        uint32_t vk = (uint32_t)(wp & 0xFFu);

        /* Always let Alt+F4 pass through to DefWindowProc -> SC_CLOSE -> WM_CLOSE,
         * never queueing or consuming it in any overlay state (including text focus
         * and hotkey capture). Ctrl+Alt+F4 stays recordable as a hotkey. */
        if ((msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) &&
            vk == VK_F4 && (lp & 0x20000000u) != 0u &&
            !(GetKeyState(VK_CONTROL) & 0x8000)) {
            return 0;
        }

        memset(&ev, 0, sizeof(ev));
        ev.type = UI_EV_KEY;
        ev.sub  = (uint8_t)((is_down ? 1u : 0u) | (is_rep ? 2u : 0u));
        ev.a    = vk;
        ev.b    = sample_current_mods();

        AcquireSRWLockExclusive(&g_in.q_lock);
        ring_push_locked(&ev);
        ReleaseSRWLockExclusive(&g_in.q_lock);

        if (out_res) *out_res = 0;
        return 1;
    }

    case WM_CHAR: {
        uint32_t ch16 = (uint32_t)(wp & 0xFFFFu);
        if (InterlockedCompareExchange(&g_in.text_focus, 0, 0) != 0 &&
            InterlockedCompareExchange(&g_in.hk_capturing, 0, 0) == 0) {
            uint32_t cp = 0u;
            AcquireSRWLockExclusive(&g_in.q_lock);
            if (ch16 >= 0xD800u && ch16 <= 0xDBFFu) {
                g_in.utf16_high_surrogate = (uint16_t)ch16;
            } else if (ch16 >= 0xDC00u && ch16 <= 0xDFFFu) {
                if (g_in.utf16_high_surrogate >= 0xD800u && g_in.utf16_high_surrogate <= 0xDBFFu) {
                    cp = 0x10000u +
                         (((uint32_t)(g_in.utf16_high_surrogate - 0xD800u)) << 10) +
                         (ch16 - 0xDC00u);
                }
                g_in.utf16_high_surrogate = 0u;
            } else {
                g_in.utf16_high_surrogate = 0u;
                cp = ch16;
            }
            if (cp >= 0x20u && cp != 0x7Fu && cp <= 0x10FFFFu) {
                memset(&ev, 0, sizeof(ev));
                ev.type = UI_EV_CHAR;
                ev.a    = cp;
                ring_push_locked(&ev);
            }
            ReleaseSRWLockExclusive(&g_in.q_lock);
        }
        if (out_res) *out_res = 0;
        return 1;
    }

    case WM_UNICHAR:
        if (wp == UNICODE_NOCHAR) {
            if (out_res) *out_res = TRUE;
            return 1;
        }
        if (InterlockedCompareExchange(&g_in.text_focus, 0, 0) != 0 &&
            InterlockedCompareExchange(&g_in.hk_capturing, 0, 0) == 0) {
            uint32_t cp = (uint32_t)wp;
            if (cp >= 0x20u && cp != 0x7Fu && cp <= 0x10FFFFu &&
                !(cp >= 0xD800u && cp <= 0xDFFFu)) {
                memset(&ev, 0, sizeof(ev));
                ev.type = UI_EV_CHAR;
                ev.a    = cp;
                AcquireSRWLockExclusive(&g_in.q_lock);
                g_in.utf16_high_surrogate = 0u;
                ring_push_locked(&ev);
                ReleaseSRWLockExclusive(&g_in.q_lock);
            }
        }
        if (out_res) *out_res = 0;
        return 1;

    case WM_DEADCHAR:
    case WM_SYSCHAR:
    case WM_SYSDEADCHAR:
        if (out_res) *out_res = 0;
        return 1;

    default:
        return 0;
    }
}

void ui_input_on_sys_msg(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)lp;
    if (!g_in.initialized)
        return;

    if (hWnd) {
        AcquireSRWLockExclusive(&g_in.q_lock);
        g_in.last_hwnd = hWnd;
        ReleaseSRWLockExclusive(&g_in.q_lock);
    }

    if (msg == WM_KILLFOCUS ||
        (msg == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE) ||
        msg == WM_CLOSE ||
        msg == WM_DESTROY) {
        if (GetCapture() && hWnd && GetCapture() == hWnd)
            ReleaseCapture();

        AcquireSRWLockExclusive(&g_in.gate_lock);
        InterlockedExchange(&g_in.text_focus, 0);
        InterlockedExchange(&g_in.hk_capturing, 0);
        sync_exclusive_gate_locked();
        ReleaseSRWLockExclusive(&g_in.gate_lock);

        /* Sticky flag guarantees focus-loss is never dropped even if ring is full */
        AcquireSRWLockExclusive(&g_in.q_lock);
        g_in.utf16_high_surrogate = 0u;
        g_in.pending_focus_lost   = 1;
        ReleaseSRWLockExclusive(&g_in.q_lock);
    }
}

/* ---- Render-Thread Per-Frame Drain & Dual-Mode Gamepad Poll ---- */
void ui_input_begin_frame(uint32_t bb_w, uint32_t bb_h, ui_input_frame_t *out)
{
    ui_ev_t local_evs[UI_EV_RING_CAP];
    uint32_t ev_cnt = 0u;
    int move_valid = 0;
    int32_t move_x = 0, move_y = 0, move_cw = 0, move_ch = 0;
    int focus_lost = 0;
    int capture_lost = 0;
    int open_reset = 0;
    float prev_mx, prev_my;
    uint32_t i;
    int kbm_activity = 0;
    int pad_activity = 0;
    int hk_active_this_frame;
    int hk_suppressed_this_frame;

    memset(out, 0, sizeof(*out));
    out->pad_slot  = -1;
    out->step_mult = 1.0f;

    if (!g_in.initialized)
        return;

    /* 1. Atomically drain ring buffer, coalesced mouse move & sticky flags */
    AcquireSRWLockExclusive(&g_in.q_lock);
    open_reset   = g_in.pending_open_reset;   g_in.pending_open_reset   = 0;
    focus_lost   = g_in.pending_focus_lost;   g_in.pending_focus_lost   = 0;
    capture_lost = g_in.pending_capture_lost; g_in.pending_capture_lost = 0;

    while (g_in.q_count > 0u && ev_cnt < UI_EV_RING_CAP) {
        local_evs[ev_cnt++] = g_in.ring[g_in.q_head];
        g_in.q_head = (g_in.q_head + 1u) & (UI_EV_RING_CAP - 1u);
        g_in.q_count--;
    }
    if (g_in.pending_move_valid) {
        move_valid = 1;
        move_x     = g_in.pending_move_x;
        move_y     = g_in.pending_move_y;
        move_cw    = g_in.pending_move_cw;
        move_ch    = g_in.pending_move_ch;
        g_in.pending_move_valid = 0;
    }
    ReleaseSRWLockExclusive(&g_in.q_lock);

    /* Apply render-thread-owned reset on overlay open/close edge */
    if (open_reset) {
        memset(g_in.mouse_down, 0, sizeof(g_in.mouse_down));
        memset(g_in.key_down, 0, sizeof(g_in.key_down));
        memset(g_in.dir_hold_sec, 0, sizeof(g_in.dir_hold_sec));
        memset(g_in.dir_next_rep, 0, sizeof(g_in.dir_next_rep));
        g_in.hk_status       = UI_HK_IDLE;
        g_in.hk_owner_id     = 0u;
        g_in.hk_preview_mods = 0u;
        g_in.has_last_qpc    = 0;
    }

    if (capture_lost)
        g_in.mouse_down[UI_MOUSE_LEFT] = 0u;

    /* 2. Compute clamped frame dt */
    {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        if (g_in.has_last_qpc && g_in.qpf.QuadPart > 0) {
            double dt = (double)(now.QuadPart - g_in.last_frame_qpc.QuadPart) / (double)g_in.qpf.QuadPart;
            if (dt < 0.0001) dt = 0.0001;
            if (dt > 0.10)   dt = 0.10;
            out->dt = (float)dt;
        } else {
            out->dt = 1.0f / 60.0f;
            g_in.has_last_qpc = 1;
        }
        g_in.last_frame_qpc = now;
    }

    prev_mx = g_in.mouse_x;
    prev_my = g_in.mouse_y;

    hk_active_this_frame     = (InterlockedCompareExchange(&g_in.hk_capturing, 0, 0) != 0);
    hk_suppressed_this_frame = hk_active_this_frame || (g_in.hk_status == UI_HK_RECORDING);

    if (focus_lost) {
        memset(g_in.mouse_down, 0, sizeof(g_in.mouse_down));
        memset(g_in.key_down, 0, sizeof(g_in.key_down));
        if (g_in.hk_status == UI_HK_RECORDING)
            g_in.hk_status = UI_HK_CANCELLED;
        hk_active_this_frame = 0;
        /* Discard stale pre-focus-loss discrete events cleanly */
        ev_cnt = 0u;
    }

    if (hk_active_this_frame)
        g_in.hk_preview_mods = sample_current_mods();

    /* 3. Process drained discrete events first (preserving exact click press coordinates) */
    for (i = 0u; i < ev_cnt; i++) {
        const ui_ev_t *ev = &local_evs[i];
        switch (ev->type) {
        case UI_EV_MOUSE_BTN: {
            uint8_t b = ev->sub;
            float bx, by;
            if (b >= UI_MOUSE_BTN_COUNT) break;
            map_client_to_bb(ev->x, ev->y, ev->cw, ev->ch, bb_w, bb_h, &bx, &by);
            if (!move_valid) {
                g_in.mouse_x = bx;
                g_in.mouse_y = by;
                g_in.has_mouse_pos = 1;
            }
            kbm_activity = 1;

            if (ev->btn_act == 0u) {
                if (g_in.mouse_down[b])
                    out->mouse_released[b] = 1u;
                g_in.mouse_down[b] = 0u;
            } else if (ev->btn_act == 1u) {
                if (!g_in.mouse_down[b]) {
                    out->mouse_pressed[b] = 1u;
                    out->mouse_press_x[b] = bx;
                    out->mouse_press_y[b] = by;
                }
                g_in.mouse_down[b] = 1u;
            } else if (ev->btn_act == 2u) {
                out->mouse_dblclk[b]  = 1u;
                out->mouse_pressed[b] = 1u;
                out->mouse_press_x[b] = bx;
                out->mouse_press_y[b] = by;
                g_in.mouse_down[b]    = 1u;
            }
            break;
        }

        case UI_EV_MOUSE_WHEEL:
            if (ev->sub == 0u)
                out->wheel_y += (float)ev->x / 120.0f;
            else
                out->wheel_x += (float)ev->x / 120.0f;
            kbm_activity = 1;
            break;

        case UI_EV_KEY: {
            uint32_t vk = ev->a & 0xFFu;
            int is_down = ((ev->sub & 1u) != 0u);
            int is_rep  = ((ev->sub & 2u) != 0u);

            if (is_down) {
                g_in.key_down[vk] = 1u;
                kbm_activity = 1;
            } else {
                g_in.key_down[vk] = 0u;
            }

            /* Hotkey recorder consumes keyboard events exclusively for the whole frame */
            if (hk_suppressed_this_frame) {
                if (hk_active_this_frame) {
                    g_in.hk_preview_mods = ev->b;
                    if (is_down && !is_rep) {
                        if (vk == VK_ESCAPE) {
                            g_in.hk_status = UI_HK_CANCELLED;
                            AcquireSRWLockExclusive(&g_in.gate_lock);
                            InterlockedExchange(&g_in.hk_capturing, 0);
                            sync_exclusive_gate_locked();
                            ReleaseSRWLockExclusive(&g_in.gate_lock);
                            hk_active_this_frame = 0;
                        } else if ((vk == VK_DELETE || vk == VK_BACK) && ev->b == 0u) {
                            g_in.hk_result_packed = 0u;
                            g_in.hk_status = UI_HK_CLEARED;
                            AcquireSRWLockExclusive(&g_in.gate_lock);
                            InterlockedExchange(&g_in.hk_capturing, 0);
                            sync_exclusive_gate_locked();
                            ReleaseSRWLockExclusive(&g_in.gate_lock);
                            hk_active_this_frame = 0;
                        } else if (vk != 0u && vk != 0xFFu && !is_modifier_vk(vk)) {
                            g_in.hk_result_packed = WIN_HOTKEY_PACK(ev->b & 0x7u, vk);
                            g_in.hk_status = UI_HK_CAPTURED;
                            AcquireSRWLockExclusive(&g_in.gate_lock);
                            InterlockedExchange(&g_in.hk_capturing, 0);
                            sync_exclusive_gate_locked();
                            ReleaseSRWLockExclusive(&g_in.gate_lock);
                            hk_active_this_frame = 0;
                        }
                    }
                }
                break;
            }

            if (is_down) {
                if (!is_rep) {
                    out->key_pressed[vk]    = 1u;
                    out->key_press_mods[vk] = (uint8_t)(ev->b & 0x7u);
                }
                out->key_repeat[vk] = 1u;
            }
            break;
        }

        case UI_EV_CHAR:
            if (!hk_suppressed_this_frame && out->char_count < UI_INPUT_MAX_CHARS_PER_FRAME) {
                out->chars[out->char_count++] = ev->a;
                kbm_activity = 1;
            }
            break;

        default:
            break;
        }
    }

    /* 4. Apply latest coalesced WM_MOUSEMOVE AFTER button events (prevents drag snap-back) */
    if (move_valid) {
        float nx, ny;
        map_client_to_bb(move_x, move_y, move_cw, move_ch, bb_w, bb_h, &nx, &ny);
        if (!g_in.has_mouse_pos) {
            g_in.mouse_x = nx;
            g_in.mouse_y = ny;
            prev_mx = nx;
            prev_my = ny;
            g_in.has_mouse_pos = 1;
        } else {
            float dx = nx - g_in.mouse_x;
            float dy = ny - g_in.mouse_y;
            if (dx * dx + dy * dy > 9.0f) /* > 3px movement wakes KBM mode */
                kbm_activity = 1;
            g_in.mouse_x = nx;
            g_in.mouse_y = ny;
        }
    }

    out->mouse_x  = g_in.mouse_x;
    out->mouse_y  = g_in.mouse_y;
    out->mouse_dx = g_in.mouse_x - prev_mx;
    out->mouse_dy = g_in.mouse_y - prev_my;
    memcpy(out->mouse_down, g_in.mouse_down, sizeof(out->mouse_down));
    memcpy(out->key_down,   g_in.key_down,   sizeof(out->key_down));
    out->mods = sample_current_mods();

    /* 5. Dual-mode gamepad poll (XInput primary; strict mutual exclusion vs DirectInput) */
    {
        uint32_t pad_mask = 0u;
        int pad_slot = -1;
        float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f;

        if (poll_xinput_primary(&pad_mask, &pad_slot, &lx, &ly, &rx, &ry)) {
            out->pad_backend = UI_PAD_BACKEND_XINPUT;
            out->pad_slot    = pad_slot;
            g_in.dinput_fallback_active = 0;
        } else if (g_in.xinput_connected_mask == 0u &&
                   poll_dinput_fallback(&pad_mask, &lx, &ly, &rx, &ry)) {
            out->pad_backend = UI_PAD_BACKEND_DINPUT;
            out->pad_slot    = 0;
            g_in.dinput_fallback_active = 1;
        } else {
            out->pad_backend = UI_PAD_BACKEND_NONE;
            out->pad_slot    = -1;
            g_in.dinput_fallback_active = 0;
        }

        /* On the very first frame after opening, synchronize prev_pad_down so
         * already-held buttons (e.g. holding B while pressing Insert) do not fire edges. */
        if (open_reset) {
            g_in.prev_pad_down     = pad_mask;
            g_in.prev_toggle_combo = ((pad_mask & (UI_PAD_LB | UI_PAD_RB | UI_PAD_BACK)) ==
                                      (UI_PAD_LB | UI_PAD_RB | UI_PAD_BACK));
        }

        out->pad_down     = pad_mask;
        out->pad_pressed  = pad_mask & ~g_in.prev_pad_down;
        out->pad_released = (~pad_mask) & g_in.prev_pad_down;
        out->pad_lx       = lx;
        out->pad_ly       = ly;
        out->pad_rx       = rx;
        out->pad_ry       = ry;
        g_in.prev_pad_down = pad_mask;

        /* Allow gamepad B to cancel active hotkey capture so pad-only users are never trapped */
        if (hk_active_this_frame && (out->pad_pressed & UI_PAD_B)) {
            g_in.hk_status = UI_HK_CANCELLED;
            AcquireSRWLockExclusive(&g_in.gate_lock);
            InterlockedExchange(&g_in.hk_capturing, 0);
            sync_exclusive_gate_locked();
            ReleaseSRWLockExclusive(&g_in.gate_lock);
            hk_active_this_frame = 0;
        }

        /* Directional accelerated auto-repeat for UP/DOWN/LEFT/RIGHT */
        {
            static const uint32_t k_dirs[4] = {
                UI_PAD_UP, UI_PAD_DOWN, UI_PAD_LEFT, UI_PAD_RIGHT
            };
            uint32_t rep_mask = 0u;
            int d;
            for (d = 0; d < 4; d++) {
                uint32_t bit = k_dirs[d];
                if (out->pad_pressed & bit) {
                    rep_mask |= bit;
                    g_in.dir_hold_sec[d] = 0.0f;
                    g_in.dir_next_rep[d] = UI_PAD_REP_DELAY_SEC;
                } else if (out->pad_down & bit) {
                    g_in.dir_hold_sec[d] += out->dt;
                    if (g_in.dir_hold_sec[d] >= g_in.dir_next_rep[d]) {
                        rep_mask |= bit;
                        g_in.dir_next_rep[d] += (g_in.dir_hold_sec[d] >= UI_PAD_REP_ACCEL_SEC)
                                                ? UI_PAD_REP_FAST_SEC
                                                : UI_PAD_REP_SLOW_SEC;
                    }
                } else {
                    g_in.dir_hold_sec[d] = 0.0f;
                    g_in.dir_next_rep[d] = 0.0f;
                }
            }
            out->pad_repeat = rep_mask;
        }

        /* LB+RB+Back toggle combo edge */
        {
            int combo = ((pad_mask & (UI_PAD_LB | UI_PAD_RB | UI_PAD_BACK)) ==
                         (UI_PAD_LB | UI_PAD_RB | UI_PAD_BACK));
            if (combo && !g_in.prev_toggle_combo)
                out->gamepad_toggle_triggered = 1;
            g_in.prev_toggle_combo = combo;
        }

        if (out->pad_pressed != 0u ||
            fabsf(lx) > UI_PAD_STICK_DEADZONE || fabsf(ly) > UI_PAD_STICK_DEADZONE) {
            pad_activity = 1;
        }
    }

    /* 6. Update active input device mode */
    if (pad_activity && !kbm_activity)
        g_in.active_mode = UI_INPUT_MODE_PAD;
    else if (kbm_activity)
        g_in.active_mode = UI_INPUT_MODE_KBM;
    out->active_mode = g_in.active_mode;

    /* 7. Synthesize unified high-level navigation & modifier actions */
    {
        int text_focused = (InterlockedCompareExchange(&g_in.text_focus, 0, 0) != 0);

        if (!hk_suppressed_this_frame) {
            out->nav_up    = (out->pad_repeat & UI_PAD_UP)    ? 1 : (!text_focused && out->key_repeat[VK_UP]);
            out->nav_down  = (out->pad_repeat & UI_PAD_DOWN)  ? 1 : (!text_focused && out->key_repeat[VK_DOWN]);
            out->nav_left  = (out->pad_repeat & UI_PAD_LEFT)  ? 1 : (!text_focused && out->key_repeat[VK_LEFT]);
            out->nav_right = (out->pad_repeat & UI_PAD_RIGHT) ? 1 : (!text_focused && out->key_repeat[VK_RIGHT]);

            out->nav_confirm = ((out->pad_pressed & UI_PAD_A) != 0u) ||
                               (!text_focused && (out->key_pressed[VK_RETURN] || out->key_pressed[VK_SPACE]));
            out->nav_cancel  = ((out->pad_pressed & UI_PAD_B) != 0u) ||
                               (!text_focused && out->key_pressed[VK_ESCAPE]);
            out->nav_reset   = ((out->pad_pressed & UI_PAD_X) != 0u);
            out->nav_search  = ((out->pad_pressed & UI_PAD_Y) != 0u) ||
                               (!text_focused && out->key_pressed['F'] &&
                                out->key_press_mods['F'] == WIN_MOD_CTRL);

            out->nav_tab_prev = ((out->pad_pressed & UI_PAD_LB) != 0u) ||
                                (!text_focused && out->key_pressed[VK_TAB] &&
                                 out->key_press_mods[VK_TAB] == (WIN_MOD_CTRL | WIN_MOD_SHIFT));
            out->nav_tab_next = ((out->pad_pressed & UI_PAD_RB) != 0u) ||
                                (!text_focused && out->key_pressed[VK_TAB] &&
                                 out->key_press_mods[VK_TAB] == WIN_MOD_CTRL);

            if ((out->mods & WIN_MOD_SHIFT) || (out->pad_down & UI_PAD_RT))
                out->step_mult = 10.0f;
            else if ((out->mods & WIN_MOD_CTRL) || (out->pad_down & UI_PAD_LT))
                out->step_mult = 0.1f;

            out->preview_fade_held = !focus_lost &&
                                     ((!text_focused && ((out->mods & WIN_MOD_ALT) != 0u) &&
                                       !(GetKeyState(VK_F4) & 0x8000)) ||
                                      ((out->pad_down & UI_PAD_L3) != 0u));
        }
    }
}

/* Optional closed-state gamepad toggle poll (zero D3D9 calls) */
int ui_input_poll_closed_gamepad_toggle(void)
{
    uint32_t pad_mask = 0u;
    int pad_slot = -1;
    float lx, ly, rx, ry;
    int combo;

    if (!g_in.initialized)
        return 0;

    if (!poll_xinput_primary(&pad_mask, &pad_slot, &lx, &ly, &rx, &ry)) {
        g_in.prev_toggle_combo = 0;
        return 0;
    }

    combo = ((pad_mask & (UI_PAD_LB | UI_PAD_RB | UI_PAD_BACK)) ==
             (UI_PAD_LB | UI_PAD_RB | UI_PAD_BACK));
    if (combo && !g_in.prev_toggle_combo) {
        g_in.prev_toggle_combo = 1;
        g_in.prev_pad_down     = pad_mask;
        g_in.active_mode       = UI_INPUT_MODE_PAD;
        return 1;
    }
    g_in.prev_toggle_combo = combo;
    g_in.prev_pad_down     = pad_mask;
    return 0;
}

/* ---- Text-Box Focus Gate ---- */
void ui_input_set_text_focus(int focused)
{
    LONG want = focused ? 1 : 0;
    if (!g_in.initialized)
        return;

    AcquireSRWLockExclusive(&g_in.gate_lock);
    if (InterlockedExchange(&g_in.text_focus, want) != want) {
        if (want && InterlockedExchange(&g_in.hk_capturing, 0) != 0)
            g_in.hk_status = UI_HK_CANCELLED;
        sync_exclusive_gate_locked();
        ReleaseSRWLockExclusive(&g_in.gate_lock);

        AcquireSRWLockExclusive(&g_in.q_lock);
        g_in.utf16_high_surrogate = 0u;
        ReleaseSRWLockExclusive(&g_in.q_lock);
        return;
    }
    ReleaseSRWLockExclusive(&g_in.gate_lock);
}

int ui_input_is_text_focus(void)
{
    return (InterlockedCompareExchange(&g_in.text_focus, 0, 0) != 0);
}

/* ---- Hotkey Recorder ---- */
void ui_input_begin_hotkey_capture(uint32_t owner_id, uint32_t initial_packed)
{
    if (!g_in.initialized || owner_id == 0u)
        return;

    AcquireSRWLockExclusive(&g_in.gate_lock);
    InterlockedExchange(&g_in.text_focus, 0);
    g_in.hk_owner_id       = owner_id;
    g_in.hk_initial_packed = initial_packed;
    g_in.hk_result_packed  = initial_packed;
    g_in.hk_preview_mods   = sample_current_mods();
    g_in.hk_status         = UI_HK_RECORDING;
    InterlockedExchange(&g_in.hk_capturing, 1);
    sync_exclusive_gate_locked();
    ReleaseSRWLockExclusive(&g_in.gate_lock);
}

void ui_input_cancel_hotkey_capture(void)
{
    if (!g_in.initialized)
        return;

    AcquireSRWLockExclusive(&g_in.gate_lock);
    if (InterlockedExchange(&g_in.hk_capturing, 0) != 0) {
        g_in.hk_status = UI_HK_CANCELLED;
        sync_exclusive_gate_locked();
    }
    ReleaseSRWLockExclusive(&g_in.gate_lock);
}

int ui_input_is_hotkey_capturing(void)
{
    return (InterlockedCompareExchange(&g_in.hk_capturing, 0, 0) != 0);
}

uint32_t ui_input_hotkey_capture_owner(void)
{
    return g_in.hk_owner_id;
}

uint32_t ui_input_hotkey_capture_preview_mods(void)
{
    return g_in.hk_preview_mods;
}

ui_hk_status_t ui_input_poll_hotkey_result(uint32_t owner_id, uint32_t *out_packed)
{
    ui_hk_status_t st;
    if (!g_in.initialized || owner_id == 0u || g_in.hk_owner_id != owner_id)
        return UI_HK_IDLE;

    st = g_in.hk_status;
    if (st == UI_HK_CAPTURED || st == UI_HK_CLEARED || st == UI_HK_CANCELLED) {
        if (out_packed) {
            if (st == UI_HK_CAPTURED)      *out_packed = g_in.hk_result_packed;
            else if (st == UI_HK_CLEARED)  *out_packed = 0u;
            else                           *out_packed = g_in.hk_initial_packed;
        }
        g_in.hk_status   = UI_HK_IDLE;
        g_in.hk_owner_id = 0u;
    }
    return st;
}

/* ---- Hotkey Formatter (UTF-8 safe) ---- */
static const char *vk_short_name(uint32_t vk, char *tmp, size_t tmp_cap)
{
    if (vk >= 'A' && vk <= 'Z') {
        tmp[0] = (char)vk; tmp[1] = '\0';
        return tmp;
    }
    if (vk >= '0' && vk <= '9') {
        tmp[0] = (char)vk; tmp[1] = '\0';
        return tmp;
    }
    if (vk >= VK_F1 && vk <= VK_F24) {
        _snprintf(tmp, tmp_cap, "F%u", (unsigned)(vk - VK_F1 + 1u));
        tmp[tmp_cap - 1] = '\0';
        return tmp;
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        _snprintf(tmp, tmp_cap, "Num%u", (unsigned)(vk - VK_NUMPAD0));
        tmp[tmp_cap - 1] = '\0';
        return tmp;
    }

    switch (vk) {
    case VK_INSERT:     return "Insert";
    case VK_DELETE:     return "Delete";
    case VK_HOME:       return "Home";
    case VK_END:        return "End";
    case VK_PRIOR:      return "PgUp";
    case VK_NEXT:       return "PgDn";
    case VK_SNAPSHOT:   return "PrtScr";
    case VK_PAUSE:      return "Pause";
    case VK_SCROLL:     return "ScrLk";
    case VK_TAB:        return "Tab";
    case VK_SPACE:      return "Space";
    case VK_RETURN:     return "Enter";
    case VK_BACK:       return "Backspace";
    case VK_ESCAPE:     return "Esc";
    case VK_LEFT:       return "Left";
    case VK_RIGHT:      return "Right";
    case VK_UP:         return "Up";
    case VK_DOWN:       return "Down";
    case VK_OEM_3:      return "`";
    case VK_OEM_MINUS:  return "-";
    case VK_OEM_PLUS:   return "=";
    case VK_OEM_4:      return "[";
    case VK_OEM_6:      return "]";
    case VK_OEM_5:      return "\\";
    case VK_OEM_1:      return ";";
    case VK_OEM_7:      return "'";
    case VK_OEM_COMMA:  return ",";
    case VK_OEM_PERIOD: return ".";
    case VK_OEM_2:      return "/";
    case VK_MULTIPLY:   return "Num*";
    case VK_ADD:        return "Num+";
    case VK_SUBTRACT:   return "Num-";
    case VK_DECIMAL:    return "Num.";
    case VK_DIVIDE:     return "Num/";
    default:
        break;
    }

    {
        UINT sc = MapVirtualKeyW(vk, 0u);
        WCHAR wname[32];
        if (sc != 0u && GetKeyNameTextW((LONG)(sc << 16), wname, (int)SM5_ARRAY_LEN(wname)) > 0) {
            int n = WideCharToMultiByte(CP_UTF8, 0, wname, -1, tmp, (int)tmp_cap, NULL, NULL);
            if (n > 0) {
                tmp[tmp_cap - 1] = '\0';
                return tmp;
            }
        }
    }
    _snprintf(tmp, tmp_cap, "VK_%02X", (unsigned)(vk & 0xFFu));
    tmp[tmp_cap - 1] = '\0';
    return tmp;
}

void ui_input_format_hotkey(uint32_t packed, char *buf, size_t cap)
{
    uint32_t vk   = packed & 0xFFFFu;
    uint32_t mods = (packed >> 16) & 0x7u;
    char key_tmp[48];

    if (!buf || cap == 0)
        return;

    if (vk == 0u) {
        strncpy(buf, "None", cap - 1);
        buf[cap - 1] = '\0';
        return;
    }

    _snprintf(buf, cap, "%s%s%s%s",
              (mods & WIN_MOD_CTRL)  ? "Ctrl+"  : "",
              (mods & WIN_MOD_ALT)   ? "Alt+"   : "",
              (mods & WIN_MOD_SHIFT) ? "Shift+" : "",
              vk_short_name(vk, key_tmp, sizeof(key_tmp)));
    buf[cap - 1] = '\0';
}

/* ---- UTF-8 Clipboard Helpers (Safe Streaming Truncation) ---- */
int ui_input_read_clipboard_utf8(char *dst, size_t dst_cap, int single_line)
{
    HANDLE hdata;
    const WCHAR *wstr;
    size_t out_len = 0;
    size_t i = 0;

    if (!dst || dst_cap == 0)
        return 0;
    dst[0] = '\0';
    if (dst_cap == 1)
        return 0;

    if (!OpenClipboard(get_last_hwnd_safe()))
        return 0;

    hdata = GetClipboardData(CF_UNICODETEXT);
    if (!hdata) {
        CloseClipboard();
        return 0;
    }

    wstr = (const WCHAR *)GlobalLock(hdata);
    if (!wstr) {
        CloseClipboard();
        return 0;
    }

    /* Stream UTF-16 -> UTF-8 codepoint by codepoint so arbitrarily large clipboard
     * payloads truncate cleanly on a complete UTF-8 codepoint boundary (zero alloc). */
    while (wstr[i] != 0) {
        uint32_t w0 = (uint32_t)wstr[i++];
        uint32_t cp;
        char enc[4];
        size_t n;

        if (w0 >= 0xD800u && w0 <= 0xDBFFu) {
            uint32_t w1 = (uint32_t)wstr[i];
            if (w1 >= 0xDC00u && w1 <= 0xDFFFu) {
                i++;
                cp = 0x10000u + ((w0 - 0xD800u) << 10) + (w1 - 0xDC00u);
            } else {
                continue; /* Skip unpaired high surrogate */
            }
        } else if (w0 >= 0xDC00u && w0 <= 0xDFFFu) {
            continue; /* Skip unpaired low surrogate */
        } else {
            cp = w0;
        }

        if (single_line) {
            if (cp == '\r' || cp == '\n' || cp == '\t') {
                if (out_len > 0 && dst[out_len - 1] != ' ')
                    cp = ' ';
                else
                    continue;
            } else if (cp < 0x20u || cp == 0x7Fu) {
                continue;
            }
        }

        n = encode_utf8_cp(cp, enc);
        if (n == 0)
            continue;
        if (out_len + n >= dst_cap)
            break;

        memcpy(dst + out_len, enc, n);
        out_len += n;
    }
    dst[out_len] = '\0';

    GlobalUnlock(hdata);
    CloseClipboard();
    return (int)out_len;
}

int ui_input_write_clipboard_utf8(const char *utf8)
{
    int wlen;
    HGLOBAL hmem;
    WCHAR *wbuf;

    if (!utf8)
        return 0;
    wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    if (wlen <= 0)
        return 0;

    hmem = GlobalAlloc(GMEM_MOVEABLE, (size_t)wlen * sizeof(WCHAR));
    if (!hmem)
        return 0;
    wbuf = (WCHAR *)GlobalLock(hmem);
    if (!wbuf) {
        GlobalFree(hmem);
        return 0;
    }
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wbuf, wlen);
    GlobalUnlock(hmem);

    if (!OpenClipboard(get_last_hwnd_safe())) {
        GlobalFree(hmem);
        return 0;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, hmem)) {
        CloseClipboard();
        GlobalFree(hmem);
        return 0;
    }
    CloseClipboard();
    return 1;
}

/* ---- Single-Line UTF-8 Text Editor Helper ---- */
static int edit_clear_buf(char *buf, size_t *len)
{
    if (*len == 0)
        return 0;
    buf[0] = '\0';
    *len = 0;
    return 1;
}

uint32_t ui_input_edit_text_ex(const ui_input_frame_t *in, char *buf, size_t buf_cap,
                               int *select_all)
{
    uint32_t flags = 0u;
    size_t len;
    uint32_t i;
    int sel;

    if (!in || !buf || buf_cap < 2)
        return 0u;

    len = strlen(buf);
    sel = (select_all && *select_all) ? 1 : 0;

    /* Escape or Gamepad B cancels editing */
    if (in->key_pressed[VK_ESCAPE] || (in->pad_pressed & UI_PAD_B))
        return UI_TEXT_CANCELLED;

    /* Enter or Gamepad A submits */
    if (in->key_pressed[VK_RETURN] || (in->pad_pressed & UI_PAD_A))
        return UI_TEXT_SUBMITTED;

    /* Ctrl+A selects the whole buffer (only meaningful when caller tracks selection) */
    if (select_all && in->key_pressed['A'] && in->key_press_mods['A'] == WIN_MOD_CTRL)
        sel = 1;

    /* Caret keys drop the selection (append-only editor: caret stays at end) */
    if (sel && (in->key_repeat[VK_LEFT] || in->key_repeat[VK_RIGHT] ||
                in->key_pressed[VK_HOME] || in->key_pressed[VK_END]))
        sel = 0;

    /* Ctrl+C copies current buffer; Ctrl+X cuts it */
    if (in->key_pressed['C'] && in->key_press_mods['C'] == WIN_MOD_CTRL) {
        if (len > 0)
            ui_input_write_clipboard_utf8(buf);
    }
    if (in->key_pressed['X'] && in->key_press_mods['X'] == WIN_MOD_CTRL) {
        if (len > 0 && ui_input_write_clipboard_utf8(buf) && edit_clear_buf(buf, &len))
            flags |= UI_TEXT_EDITED;
        sel = 0;
    }

    /* Ctrl+V pastes UTF-8 from clipboard (replaces buffer while selected) */
    if (in->key_pressed['V'] && in->key_press_mods['V'] == WIN_MOD_CTRL) {
        char clip[256];
        int n = ui_input_read_clipboard_utf8(clip, sizeof(clip), 1);
        if (n > 0) {
            size_t avail, add;
            if (sel) {
                if (edit_clear_buf(buf, &len))
                    flags |= UI_TEXT_EDITED;
                sel = 0;
            }
            avail = (buf_cap - 1) - len;
            add   = ((size_t)n <= avail) ? (size_t)n : avail;
            /* Trim to complete UTF-8 boundary if clipped against remaining buf_cap */
            while (add > 0 && add < (size_t)n && ((uint8_t)clip[add] & 0xC0u) == 0x80u)
                add--;
            if (add > 0) {
                memcpy(buf + len, clip, add);
                len += add;
                buf[len] = '\0';
                flags |= UI_TEXT_EDITED;
            }
        }
    }

    /* Delete clears buffer */
    if (in->key_pressed[VK_DELETE] && in->key_press_mods[VK_DELETE] == 0u) {
        if (edit_clear_buf(buf, &len))
            flags |= UI_TEXT_EDITED;
        sel = 0;
    }

    /* Ctrl+Backspace (or Backspace while selected) clears buffer;
     * plain Backspace pops one UTF-8 codepoint */
    if (in->key_repeat[VK_BACK]) {
        uint32_t bmods = in->key_pressed[VK_BACK] ? in->key_press_mods[VK_BACK] : in->mods;
        if (sel || bmods == WIN_MOD_CTRL) {
            if (edit_clear_buf(buf, &len))
                flags |= UI_TEXT_EDITED;
            sel = 0;
        } else if (len > 0) {
            size_t n = len - 1;
            while (n > 0 && ((uint8_t)buf[n] & 0xC0u) == 0x80u)
                n--;
            buf[n] = '\0';
            len = n;
            flags |= UI_TEXT_EDITED;
        }
    }

    /* Append typed Unicode scalar values (first char replaces buffer while selected) */
    for (i = 0u; i < in->char_count; i++) {
        char enc[4];
        size_t n = encode_utf8_cp(in->chars[i], enc);
        if (n == 0)
            continue;
        if (sel) {
            if (edit_clear_buf(buf, &len))
                flags |= UI_TEXT_EDITED;
            sel = 0;
        }
        if (len + n < buf_cap) {
            memcpy(buf + len, enc, n);
            len += n;
            buf[len] = '\0';
            flags |= UI_TEXT_EDITED;
        }
    }

    if (select_all)
        *select_all = sel;
    return flags;
}

uint32_t ui_input_edit_text(const ui_input_frame_t *in, char *buf, size_t buf_cap)
{
    return ui_input_edit_text_ex(in, buf, buf_cap, NULL);
}

/* ---- Telemetry ---- */
void ui_input_get_stats(ui_input_stats_t *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    if (!g_in.initialized)
        return;

    AcquireSRWLockShared(&g_in.q_lock);
    out->queue_high_water    = g_in.q_high_water;
    out->queue_dropped       = g_in.q_dropped;
    out->mousemove_coalesced = g_in.mousemove_coalesced;
    ReleaseSRWLockShared(&g_in.q_lock);

    out->xinput_loaded          = (g_in.pXInputGetState != NULL) ? 1 : 0;
    out->xinput_connected_mask  = g_in.xinput_connected_mask;
    out->xinput_probes_total    = g_in.xinput_probes_total;
    out->xinput_last_us         = g_in.xinput_last_us;
    out->dinput_fallback_active = g_in.dinput_fallback_active;
    out->text_focus_active      = (InterlockedCompareExchange(&g_in.text_focus, 0, 0) != 0);
    out->hotkey_capture_active  = (InterlockedCompareExchange(&g_in.hk_capturing, 0, 0) != 0);
}
