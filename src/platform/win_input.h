/* ============================================================================
 * win_input.h - DirectInput8 Fixes (K1/D1/A2), Gamepad Anti-Passthrough
 *               & Overlay Input Capture Bridge
 * ============================================================================ */
#ifndef WIN_INPUT_H
#define WIN_INPUT_H

#include "sm5_core.h"

typedef int  (*win_wndproc_cb_t)(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT *out_res);
typedef void (*win_hotkey_cb_t)(void *user_ctx);
typedef int  (*win_overlay_toggle_cb_t)(UINT msg, WPARAM wp, LPARAM lp);
typedef void (*win_overlay_sys_cb_t)(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp);

/* Packed hotkey format matching SM5_PARAM_HOTKEY: (mods << 16) | vk */
#define WIN_MOD_CTRL              (1u << 0)
#define WIN_MOD_ALT               (1u << 1)
#define WIN_MOD_SHIFT             (1u << 2)
#define WIN_HOTKEY_PACK(mods, vk) ((((uint32_t)(mods)) << 16) | ((uint32_t)(vk) & 0xFFFFu))

/* 1P DirectInput gamepad snapshot captured inside PollAllGamepads detour
 * when overlay gamepad blocking is active (used by Phase 7 overlay navigation). */
typedef struct win_dinput_pad_snap_s {
    uint32_t valid;     /* 1 when at least 1 DirectInput gamepad is active & polled */
    uint32_t btn_mask;  /* bit i = button i pressed (up to 32 buttons) */
    uint8_t  pov_bits;  /* bitmask: 1=Up, 2=Down, 4=Left, 8=Right */
    float    lx;        /* axis 0 (-1..+1) */
    float    ly;        /* axis 1 (-1..+1) */
    float    rx;        /* axis 2 (-1..+1) */
    float    ry;        /* axis 3 (-1..+1) */
} win_dinput_pad_snap_t;

void win_input_register_params(void);

/* Loader-lock-safe early install (K1 + D1 callsite). */
int  win_input_early_init(void);
int  win_input_install(int alt_enter_enabled);
void win_input_set_alt_enter_filter(int enabled);

/* Called from win_window WndProc handler for Win32 fallback, device hotplug & Alt+Enter swallow. */
void     win_input_on_focus_lost(void);
void     win_input_note_alt_enter_swallow(unsigned int bit, DWORD deadline_ms);
int      win_input_consume_fb_enter_up(unsigned int bit);
void     win_input_on_wnd_key(UINT msg, WPARAM wp, LPARAM lp);
int      win_input_is_fallback_active(void);
void     win_input_on_device_change(void);
uint32_t win_input_get_device_change_gen(void);

/* Event-driven WndProc hotkey registry (zero background polling threads). */
int  win_input_register_hotkey(const char *name, const uint32_t *packed_key_ptr,
                               win_hotkey_cb_t cb, void *user_ctx);
void win_input_unregister_hotkey(win_hotkey_cb_t cb, void *user_ctx);
void win_input_dispatch_hotkeys(UINT msg, WPARAM wp, LPARAM lp);

/* Overlay Menu input, exclusive capture, toggle, lifecycle & cursor bridge (Phase 7). */
void win_input_set_overlay_wndproc(win_wndproc_cb_t cb);
int  win_input_dispatch_overlay_wndmsg(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT *out_res);
void win_input_set_overlay_exclusive(int exclusive);
int  win_input_is_overlay_exclusive(void);
void win_input_set_overlay_toggle_cb(win_overlay_toggle_cb_t cb);
int  win_input_dispatch_overlay_toggle(UINT msg, WPARAM wp, LPARAM lp);
void win_input_set_overlay_sys_cb(win_overlay_sys_cb_t cb);
void win_input_notify_overlay_sys(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp);
void win_input_set_overlay_capture(int block_kbd, int block_pad, int unlock_cursor);
int  win_input_is_kbd_blocked(void);
int  win_input_is_pad_blocked(void);
int  win_input_is_cursor_unlocked(void);

/* Copies latest 1P DirectInput gamepad snapshot (returns 1 if valid, 0 otherwise). */
int  win_input_get_dinput_pad_snap(win_dinput_pad_snap_t *out);

#endif /* WIN_INPUT_H */
