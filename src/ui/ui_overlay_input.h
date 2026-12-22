/* ============================================================================
 * ui_overlay_input.h - Phase 7C Overlay Input Subsystem
 *
 * Full-chain input pipeline for the in-game mod menu:
 *   - 128-slot SRWLOCK ring buffer for WndProc discrete events + in-place
 *     WM_MOUSEMOVE coalescing (immune to 1000-8000 Hz mouse overflow).
 *   - Client-rect -> BackBuffer coordinate scaling (DPI & windowed-scale safe).
 *   - I4 text-box focus gate (win_ime_set_overlay_want_text + exclusive Level 3
 *     capture) with UTF-16 surrogate pair assembly & Ctrl+V UTF-8 clipboard paste.
 *   - Hotkey recorder (preempts global hotkeys / F12 / Alt+Enter; Esc cancel;
 *     Del/Backspace clear; human-readable keycap formatter).
 *   - Stall-free, strictly mutually exclusive dual-mode gamepad navigation:
 *     lazily loaded XInput (per-frame only on connected slots; offline slots
 *     probed on WM_DEVICECHANGE or 1 Hz low-frequency sweep) with DirectInput
 *     shadow snapshot fallback active ONLY when xinput_connected_mask == 0.
 *   - Automatic KBM <-> Gamepad active-mode switching, stick deadzone, repeat
 *     acceleration, LT/RT & Ctrl/Shift precision multipliers, Alt/L3 preview fade.
 * ============================================================================ */
#ifndef UI_OVERLAY_INPUT_H
#define UI_OVERLAY_INPUT_H

#include "sm5_core.h"

typedef enum ui_input_mode_e {
    UI_INPUT_MODE_KBM = 0,
    UI_INPUT_MODE_PAD = 1
} ui_input_mode_t;

typedef enum ui_pad_backend_e {
    UI_PAD_BACKEND_NONE   = 0,
    UI_PAD_BACKEND_XINPUT = 1,
    UI_PAD_BACKEND_DINPUT = 2
} ui_pad_backend_t;

typedef enum ui_hk_status_e {
    UI_HK_IDLE      = 0,
    UI_HK_RECORDING = 1,
    UI_HK_CAPTURED  = 2,
    UI_HK_CLEARED   = 3,
    UI_HK_CANCELLED = 4
} ui_hk_status_t;

/* Mouse button indices */
#define UI_MOUSE_LEFT       0
#define UI_MOUSE_RIGHT      1
#define UI_MOUSE_MIDDLE     2
#define UI_MOUSE_BTN_COUNT  3

/* Logical gamepad button bitmask (unified across XInput & DirectInput fallback) */
#define UI_PAD_UP           (1u << 0)
#define UI_PAD_DOWN         (1u << 1)
#define UI_PAD_LEFT         (1u << 2)
#define UI_PAD_RIGHT        (1u << 3)
#define UI_PAD_A            (1u << 4)
#define UI_PAD_B            (1u << 5)
#define UI_PAD_X            (1u << 6)
#define UI_PAD_Y            (1u << 7)
#define UI_PAD_LB           (1u << 8)
#define UI_PAD_RB           (1u << 9)
#define UI_PAD_LT           (1u << 10)
#define UI_PAD_RT           (1u << 11)
#define UI_PAD_BACK         (1u << 12)
#define UI_PAD_START        (1u << 13)
#define UI_PAD_L3           (1u << 14)
#define UI_PAD_R3           (1u << 15)

/* Single-line UTF-8 text editor return flags */
#define UI_TEXT_EDITED      (1u << 0)
#define UI_TEXT_SUBMITTED   (1u << 1)
#define UI_TEXT_CANCELLED   (1u << 2)

#define UI_INPUT_MAX_CHARS_PER_FRAME  32u

typedef struct ui_input_frame_s {
    float            dt;           /* Clamped frame delta seconds [0.0001, 0.10] */
    ui_input_mode_t  active_mode;  /* Last active input device (KBM or PAD) */

    /* Mouse state in BackBuffer pixel coordinates */
    float            mouse_x;
    float            mouse_y;
    float            mouse_dx;
    float            mouse_dy;
    float            wheel_y;
    float            wheel_x;
    uint8_t          mouse_down[UI_MOUSE_BTN_COUNT];
    uint8_t          mouse_pressed[UI_MOUSE_BTN_COUNT];
    uint8_t          mouse_released[UI_MOUSE_BTN_COUNT];
    uint8_t          mouse_dblclk[UI_MOUSE_BTN_COUNT];
    float            mouse_press_x[UI_MOUSE_BTN_COUNT];
    float            mouse_press_y[UI_MOUSE_BTN_COUNT];

    /* Keyboard state */
    uint32_t         mods;         /* Current WIN_MOD_CTRL | WIN_MOD_ALT | WIN_MOD_SHIFT */
    uint8_t          key_down[256];
    uint8_t          key_pressed[256];
    uint8_t          key_repeat[256];
    uint8_t          key_press_mods[256]; /* Exact WIN_MOD_* sampled at keydown event time */

    /* Unicode scalar values received via WM_CHAR / WM_UNICHAR while text_focus=1 */
    uint32_t         chars[UI_INPUT_MAX_CHARS_PER_FRAME];
    uint32_t         char_count;

    /* Unified gamepad state */
    ui_pad_backend_t pad_backend;
    int              pad_slot;     /* XInput 0..3, DInput 0, None -1 */
    uint32_t         pad_down;
    uint32_t         pad_pressed;
    uint32_t         pad_released;
    uint32_t         pad_repeat;   /* Includes stick/D-Pad accelerated auto-repeat */
    float            pad_lx;
    float            pad_ly;
    float            pad_rx;
    float            pad_ry;

    /* High-level navigation & convenience actions (KBM + Gamepad merged) */
    int              nav_up;
    int              nav_down;
    int              nav_left;
    int              nav_right;
    int              nav_confirm;
    int              nav_cancel;
    int              nav_reset;
    int              nav_search;
    int              nav_tab_prev;
    int              nav_tab_next;
    float            step_mult;    /* 0.1f (Ctrl/LT), 1.0f, or 10.0f (Shift/RT) */
    int              preview_fade_held;       /* Alt or L3 held for live preview */
    int              gamepad_toggle_triggered;/* LB+RB+Back pressed edge */
} ui_input_frame_t;

typedef struct ui_input_stats_s {
    uint32_t         queue_high_water;
    uint32_t         queue_dropped;
    uint32_t         mousemove_coalesced;
    int              xinput_loaded;
    uint32_t         xinput_connected_mask;
    uint32_t         xinput_probes_total;
    uint32_t         xinput_last_us;
    int              dinput_fallback_active;
    int              text_focus_active;
    int              hotkey_capture_active;
} ui_input_stats_t;

/* Lifecycle */
int  ui_input_init(void);
void ui_input_shutdown(int proc_term);

/* Reset transient input state when overlay opens/closes or window loses focus. */
void ui_input_on_overlay_open_changed(int is_open);

/* WndProc hooks (registered by ui_overlay with win_input). */
int  ui_input_on_wndmsg(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT *out_res);
void ui_input_on_sys_msg(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp);

/* Render-thread per-frame drain & gamepad poll (call only while overlay is open). */
void ui_input_begin_frame(uint32_t bb_w, uint32_t bb_h, ui_input_frame_t *out);

/* Optional closed-state gamepad toggle poll (LB+RB+Back).
 * Only called when Overlay.GamepadToggle=1 while menu is closed.
 * Returns 1 on toggle edge, 0 otherwise (zero D3D9 calls). */
int  ui_input_poll_closed_gamepad_toggle(void);

/* Text-box focus gate (automatically toggles win_ime I4 & exclusive Level 3). */
void ui_input_set_text_focus(int focused);
int  ui_input_is_text_focus(void);

/* Hotkey recorder (automatically toggles exclusive Level 3 capture). */
void           ui_input_begin_hotkey_capture(uint32_t owner_id, uint32_t initial_packed);
void           ui_input_cancel_hotkey_capture(void);
int            ui_input_is_hotkey_capturing(void);
uint32_t       ui_input_hotkey_capture_owner(void);
uint32_t       ui_input_hotkey_capture_preview_mods(void);
ui_hk_status_t ui_input_poll_hotkey_result(uint32_t owner_id, uint32_t *out_packed);

/* Format packed hotkey ((mods<<16)|vk) into a readable label (e.g. "Ctrl+Alt+F5"). */
void ui_input_format_hotkey(uint32_t packed, char *buf, size_t cap);

/* UTF-8 clipboard helpers (single_line != 0 strips CR/LF/control chars). */
int  ui_input_read_clipboard_utf8(char *dst, size_t dst_cap, int single_line);
int  ui_input_write_clipboard_utf8(const char *utf8);

/* Single-line UTF-8 text editor helper for focused text boxes / search bars.
 * Returns bitmask of UI_TEXT_EDITED | UI_TEXT_SUBMITTED | UI_TEXT_CANCELLED.
 *
 * select_all (optional, may be NULL) is caller-owned "whole buffer selected"
 * state; the editor is append-only (caret always at end). While *select_all != 0:
 *   - typed characters / Ctrl+V replace the entire buffer;
 *   - Backspace / Delete / Ctrl+Backspace / Ctrl+X clear the entire buffer;
 *   - Left / Right / Home / End only drop the selection.
 * Each of the above clears *select_all; Ctrl+A sets it. Esc / Enter unchanged. */
uint32_t ui_input_edit_text_ex(const ui_input_frame_t *in, char *buf, size_t buf_cap,
                               int *select_all);
uint32_t ui_input_edit_text(const ui_input_frame_t *in, char *buf, size_t buf_cap);

/* Telemetry snapshot for diagnostics / showcase panel. */
void ui_input_get_stats(ui_input_stats_t *out);

/* Inline hit-test & query helpers */
static inline int ui_input_hit(const ui_input_frame_t *in, float x, float y, float w, float h)
{
    return (in->mouse_x >= x && in->mouse_x < x + w &&
            in->mouse_y >= y && in->mouse_y < y + h);
}

static inline int ui_input_key_pressed(const ui_input_frame_t *in, unsigned int vk)
{
    return (vk < 256u) ? (in->key_pressed[vk] != 0u) : 0;
}

static inline int ui_input_key_repeat(const ui_input_frame_t *in, unsigned int vk)
{
    return (vk < 256u) ? (in->key_repeat[vk] != 0u) : 0;
}

static inline int ui_input_key_down(const ui_input_frame_t *in, unsigned int vk)
{
    return (vk < 256u) ? (in->key_down[vk] != 0u) : 0;
}

#endif /* UI_OVERLAY_INPUT_H */
