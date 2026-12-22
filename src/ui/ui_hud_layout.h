/* ============================================================================
 * ui_hud_layout.h - 4K Projected 2D Overlay Fixes (F1-F6) & Ultrawide HUD (U1-U6)
 * ============================================================================ */
#ifndef UI_HUD_LAYOUT_H
#define UI_HUD_LAYOUT_H

#include "sm5_core.h"

void ui_hud_register_params(void);
int  ui_hud_install(void);

/* Called by ui_resolution whenever applied WxH changes. */
void ui_hud_on_resolution_changed(int w, int h, int list_ready);

#endif /* UI_HUD_LAYOUT_H */
