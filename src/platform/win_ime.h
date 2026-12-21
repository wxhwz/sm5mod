/* ============================================================================
 * win_ime.h - 4-Layer IME / Win11 TSF Disable + Conditional Overlay Text Gate
 * ============================================================================ */
#ifndef WIN_IME_H
#define WIN_IME_H

#include "sm5_core.h"

void win_ime_register_params(void);
int  win_ime_is_enabled(void);

/* Loader-lock-safe early install of conditional I4 TranslateMessage gate. */
int  win_ime_early_init(void);
int  win_ime_install(void);

/* Layer 1 & Layer 2 hooks (UI thread only, never in DllMain). */
void win_ime_before_create_window(void);
void win_ime_attach_window(HWND hWnd, const char *reason);
void win_ime_on_window_destroy(void);

/* Layer 3 WndProc filter: returns 1 if message swallowed (*out_res set). */
int  win_ime_on_wndmsg(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT *out_res);

/* Overlay menu text-input bridge: setting want=1 opens the 1-byte I4
 * TranslateMessage gate and stops swallowing WM_CHAR for menu text boxes. */
void win_ime_set_overlay_want_text(int want);
int  win_ime_get_overlay_want_text(void);

#endif /* WIN_IME_H */
