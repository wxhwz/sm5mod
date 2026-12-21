/* ============================================================================
 * ui_overlay_widgets.h - Themes, Context/Focus Stack & Full 9-Type Widget Library
 * ============================================================================ */
#ifndef UI_OVERLAY_WIDGETS_H
#define UI_OVERLAY_WIDGETS_H

#include "ui/ui_overlay_internal.h"

/* ---- Themes (§2.2) ---- */
const ui_theme_t *ui_theme_get(int theme_id);
const char       *ui_theme_name(int theme_id);

/* ---- Context, Focus Stack & Layout Lifecycle (§2.5) ---- */
void ui_ctx_init(ui_ctx_t *ctx);
void ui_ctx_reset_transient(ui_ctx_t *ctx);
void ui_ctx_begin_frame(ui_ctx_t *ctx, const ui_input_frame_t *in,
                        int theme_id, float opacity, float global_alpha);
void ui_ctx_end_frame(ui_ctx_t *ctx);

void ui_ctx_push_focus(ui_ctx_t *ctx, ui_focus_zone_t new_zone, uint32_t new_wid);
void ui_ctx_pop_focus(ui_ctx_t *ctx);
void ui_ctx_close_popup(ui_ctx_t *ctx);

void ui_layout_begin(ui_ctx_t *ctx, float x, float y, float w, float h);
void ui_layout_end(ui_ctx_t *ctx);

/* ---- Common Visual Primitives ---- */
/* Safe UTF-8 clipped text rendering: clamps start X inside box and pushes
 * scissor clip when text exceeds the padded box width (zero left/right bleed). */
void ui_widget_draw_text_centered_clipped(ui_font_slot_t slot,
                                          float box_x, float box_y,
                                          float box_w, float box_h,
                                          float pad_x, uint32_t col,
                                          const char *utf8);
void ui_widget_draw_text_left_clipped(ui_font_slot_t slot,
                                      float x, float box_y,
                                      float max_w, float box_h,
                                      uint32_t col, const char *utf8);

void ui_widget_badge(const ui_ctx_t *ctx, float x, float y, uint32_t col, const char *label);

int  ui_widget_button(ui_ctx_t *ctx, uint32_t wid, float x, float y, float w, float h,
                      const char *label, int is_accent, int disabled, int focused);

/* Collapsible card header (fixed 36*s height). Returns 1 if toggled this frame. */
int  ui_widget_card_header(ui_ctx_t *ctx, uint32_t wid, const char *title,
                           int count, int *in_out_collapsed);

/* ---- Full 9-Type sm5_param_t Row Renderer ----
 * Handles BOOL, INT, FLOAT, ENUM, COLOR3, STRING, HOTKEY, ACTION, TABLE, and
 * SM5_PF_READONLY telemetry rows, with multi-hop dependency lock, conflict
 * one-click switch prompt, LIVE/STAGE/RESTART/[ENV] badges, right-click/reset,
 * and deferred edge-clamped tooltip.
 * Returns 1 if parameter value was modified this frame. */
int  ui_widget_param_row(ui_ctx_t *ctx, const sm5_param_t *p);

/* Render corner toast notification on UI_LAYER_POPUP using active theme. */
void ui_widget_render_toast(const ui_theme_t *th, float scale, uint32_t bb_w, const char *msg);
void ui_widget_render_toast_ex(const ui_theme_t *th, float scale, uint32_t bb_w,
                               float y_offset, const char *msg);

#endif /* UI_OVERLAY_WIDGETS_H */
