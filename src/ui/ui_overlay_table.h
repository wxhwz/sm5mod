/* ============================================================================
 * ui_overlay_table.h - Interactive 35-Stage StageProfile Table Drawer
 *
 * Isolated from ui_overlay_widgets.c to keep widget code concise and focused.
 * Renders on UI_LAYER_POPUP with full keyboard, mouse, and gamepad support,
 * active-stage highlighting, sorting/filtering, live cache invalidation, and
 * atomic persistence to config/stage_profiles.ini.
 * ============================================================================ */
#ifndef UI_OVERLAY_TABLE_H
#define UI_OVERLAY_TABLE_H

#include "ui/ui_overlay_internal.h"

struct gfx_stage_table_view_s;

/* Open / close the 35-stage interactive table drawer (pushes/pops focus stack). */
void ui_table_open(ui_ctx_t *ctx, uint32_t owner_wid,
                   struct gfx_stage_table_view_s *view);
void ui_table_close(ui_ctx_t *ctx);

/* Render and process modal input for the table drawer (called from ui_ctx_end_frame). */
void ui_table_render_popup(ui_ctx_t *ctx);

#endif /* UI_OVERLAY_TABLE_H */
