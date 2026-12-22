/* ============================================================================
 * win_window.h - DPI Awareness, Multi-Codepage Unicode Window (W1-W8),
 *                Borderless Fullscreen (B1-B3) & Instant Alt+Enter Toggle
 * ============================================================================ */
#ifndef WIN_WINDOW_H
#define WIN_WINDOW_H

#include "sm5_core.h"

void win_window_register_params(void);

/* Loader-lock-safe DPI & early W1-W8 Unicode window hooks (callable in DllMain). */
void win_set_dpi_aware_enabled(int enabled);
int  win_enable_dpi_aware(void);
int  win_window_early_init(void);

/* Full platform window install (WndProc detour, W1-W8, B1-B3, late fixup). */
int  win_window_install(void);
void win_fixup_existing_window(int use_timeout);
void win_window_on_cursor_unlock_changed(int unlocked);

/* Borderless config accessors (used by ui_resolution cfg sync & commit). */
int  win_get_borderless(void);
int  win_get_alt_enter_enabled(void);

/* Fast zero-ResetEx borderless <-> windowed toggle.
 * Returns 1 if handled without ResetEx, 0 if caller should use full ToggleFullscreen. */
int  win_try_fast_toggle_borderless(int target_windowed);

/* Deferred Alt+Enter execution (called on render thread inside PresentFrame). */
void win_run_deferred_alt_enter(void);

/* Engine GlobalState helpers (shared with ui_resolution). */
void *win_get_global_state(void);
char  win_call_toggle_fullscreen(void *gs);
char  win_call_reset_video_mode(void *gs);
void  win_call_center_window(void *gs, int w, int h, UINT flags);

#endif /* WIN_WINDOW_H */
