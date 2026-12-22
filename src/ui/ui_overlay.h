/* ============================================================================
 * ui_overlay.h - In-Game Mod Overlay Menu Public Interface
 * ============================================================================ */
#ifndef UI_OVERLAY_H
#define UI_OVERLAY_H

#include "sm5_core.h"

void ui_overlay_register_params(void);
int  ui_overlay_install(void);
void ui_overlay_shutdown(int proc_term);

int  ui_overlay_is_open(void);
void ui_overlay_toggle(void);
void ui_overlay_set_open(int open);

/* Show a non-blocking corner toast notification (UTF-8). */
void ui_overlay_toast(const char *utf8_msg, float duration_sec);

#endif /* UI_OVERLAY_H */
