/* ============================================================================
 * ui_overlay_widgets.c - Themes, Layout/Focus Contracts & Full 9-Type Widgets
 * ============================================================================ */
#include "ui/ui_overlay_widgets.h"
#include "ui/ui_overlay_table.h"
#include "ui/ui_overlay.h"
#include "platform/win_input.h"
#include "core/sm5_config.h"
#include "gfx/stage_profile.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * 1. Three Built-in Themes (PHASE7_MENU_PLAN §2.2)
 * ============================================================================ */
static const ui_theme_t k_themes[UI_THEME_COUNT] = {
    /* 0: Ink & Bronze (无双墨金 Dark Gold - Default) */
    {
        "InkGold",
        UI_RGBA(  6,   8,  12, 143), /* scrim */
        UI_RGBA( 15,  17,  23, 230), /* panel_bg */
        UI_RGBA(216, 166,  74,  72), /* panel_border */
        UI_RGBA( 10,  12,  17, 240), /* sidebar_bg */
        UI_RGBA( 22,  25,  34, 232), /* card_bg */
        UI_RGBA(216, 166,  74,  48), /* card_border */
        UI_RGBA( 28,  32,  44, 240), /* card_hdr_bg */
        UI_RGBA(216, 166,  74,  22), /* row_hover_bg */
        UI_RGBA(216, 166,  74,  38), /* row_focus_bg */
        UI_RGBA( 12,  14,  20, 238), /* ctrl_bg */
        UI_RGBA( 26,  30,  40, 242), /* ctrl_hover_bg */
        UI_RGBA( 34,  30,  22, 246), /* ctrl_focus_bg */
        UI_RGBA(216, 166,  74,  58), /* ctrl_border */
        UI_RGBA(216, 166,  74, 255), /* accent */
        UI_RGBA(242, 202, 116, 255), /* accent_bright */
        UI_RGBA(230, 184,  92, 255), /* accent_bar */
        UI_RGBA(216, 166,  74,  46), /* accent_hl_top */
        UI_RGBA(216, 166,  74,  14), /* accent_hl_bot */
        UI_RGBA( 14,  14,  18, 255), /* accent_text */
        UI_RGBA( 62, 180, 137, 255), /* badge_live */
        UI_RGBA(224, 154,  62, 255), /* badge_stage */
        UI_RGBA(217,  83,  79, 255), /* badge_restart */
        UI_RGBA( 92, 168, 236, 255), /* badge_env */
        UI_RGBA(232,  92,  86, 255), /* badge_conflict */
        UI_RGBA(242, 238, 228, 255), /* text_main */
        UI_RGBA(158, 165, 180, 255), /* text_sub */
        UI_RGBA(110, 118, 134, 255), /* text_dim */
        UI_RGBA( 91,  97, 112, 255), /* text_locked */
        UI_RGBA(  0,   0,   0, 150), /* shadow */
        UI_RGBA(216, 166,  74,  38), /* divider */
        UI_RGBA( 16,  19,  27, 248), /* popup_bg */
        UI_RGBA(216, 166,  74, 128), /* popup_border */
        UI_RGBA( 14,  17,  24, 246), /* tooltip_bg */
        UI_RGBA( 15,  17,  23, 240)  /* toast_bg */
    },
    /* 1: Obsidian Blue (曜石寒蓝) */
    {
        "ObsidianBlue",
        UI_RGBA(  4,   8,  16, 148), /* scrim */
        UI_RGBA( 12,  17,  26, 232), /* panel_bg */
        UI_RGBA( 79, 163, 227,  82), /* panel_border */
        UI_RGBA(  8,  12,  20, 242), /* sidebar_bg */
        UI_RGBA( 18,  26,  39, 234), /* card_bg */
        UI_RGBA( 79, 163, 227,  52), /* card_border */
        UI_RGBA( 22,  33,  50, 242), /* card_hdr_bg */
        UI_RGBA( 79, 163, 227,  24), /* row_hover_bg */
        UI_RGBA( 79, 163, 227,  42), /* row_focus_bg */
        UI_RGBA( 10,  15,  24, 240), /* ctrl_bg */
        UI_RGBA( 22,  32,  48, 244), /* ctrl_hover_bg */
        UI_RGBA( 20,  36,  56, 248), /* ctrl_focus_bg */
        UI_RGBA( 79, 163, 227,  64), /* ctrl_border */
        UI_RGBA( 79, 163, 227, 255), /* accent */
        UI_RGBA(134, 204, 255, 255), /* accent_bright */
        UI_RGBA( 96, 184, 248, 255), /* accent_bar */
        UI_RGBA( 79, 163, 227,  48), /* accent_hl_top */
        UI_RGBA( 79, 163, 227,  14), /* accent_hl_bot */
        UI_RGBA( 10,  14,  22, 255), /* accent_text */
        UI_RGBA( 64, 196, 152, 255), /* badge_live */
        UI_RGBA(232, 168,  72, 255), /* badge_stage */
        UI_RGBA(228,  92,  88, 255), /* badge_restart */
        UI_RGBA(154, 136, 244, 255), /* badge_env */
        UI_RGBA(236,  96,  92, 255), /* badge_conflict */
        UI_RGBA(236, 243, 252, 255), /* text_main */
        UI_RGBA(152, 170, 194, 255), /* text_sub */
        UI_RGBA(104, 120, 142, 255), /* text_dim */
        UI_RGBA( 86,  99, 118, 255), /* text_locked */
        UI_RGBA(  0,   0,   0, 155), /* shadow */
        UI_RGBA( 79, 163, 227,  42), /* divider */
        UI_RGBA( 13,  19,  30, 250), /* popup_bg */
        UI_RGBA( 79, 163, 227, 136), /* popup_border */
        UI_RGBA( 11,  16,  26, 248), /* tooltip_bg */
        UI_RGBA( 12,  18,  28, 242)  /* toast_bg */
    },
    /* 2: Parchment Light (素笺浅色) */
    {
        "ParchmentLight",
        UI_RGBA( 24,  20,  14, 110), /* scrim */
        UI_RGBA(244, 239, 228, 240), /* panel_bg */
        UI_RGBA(168, 120,  44, 110), /* panel_border */
        UI_RGBA(234, 227, 212, 246), /* sidebar_bg */
        UI_RGBA(252, 249, 242, 242), /* card_bg */
        UI_RGBA(172, 136,  76,  78), /* card_border */
        UI_RGBA(238, 231, 216, 246), /* card_hdr_bg */
        UI_RGBA(168, 120,  44,  24), /* row_hover_bg */
        UI_RGBA(168, 120,  44,  42), /* row_focus_bg */
        UI_RGBA(236, 230, 216, 244), /* ctrl_bg */
        UI_RGBA(226, 218, 200, 246), /* ctrl_hover_bg */
        UI_RGBA(255, 251, 240, 250), /* ctrl_focus_bg */
        UI_RGBA(168, 126,  64,  96), /* ctrl_border */
        UI_RGBA(168, 114,  34, 255), /* accent */
        UI_RGBA(198, 138,  42, 255), /* accent_bright */
        UI_RGBA(178, 122,  36, 255), /* accent_bar */
        UI_RGBA(186, 132,  46,  44), /* accent_hl_top */
        UI_RGBA(186, 132,  46,  14), /* accent_hl_bot */
        UI_RGBA(255, 252, 246, 255), /* accent_text */
        UI_RGBA( 36, 142, 102, 255), /* badge_live */
        UI_RGBA(192, 114,  24, 255), /* badge_stage */
        UI_RGBA(194,  54,  50, 255), /* badge_restart */
        UI_RGBA( 44, 116, 188, 255), /* badge_env */
        UI_RGBA(198,  56,  52, 255), /* badge_conflict */
        UI_RGBA( 32,  29,  24, 255), /* text_main */
        UI_RGBA( 96,  89,  78, 255), /* text_sub */
        UI_RGBA(136, 128, 114, 255), /* text_dim */
        UI_RGBA(158, 150, 136, 255), /* text_locked */
        UI_RGBA( 24,  18,  10,  96), /* shadow */
        UI_RGBA(168, 132,  74,  68), /* divider */
        UI_RGBA(250, 246, 237, 252), /* popup_bg */
        UI_RGBA(168, 118,  42, 150), /* popup_border */
        UI_RGBA(252, 248, 238, 252), /* tooltip_bg */
        UI_RGBA(248, 243, 232, 248)  /* toast_bg */
    }
};

const ui_theme_t *ui_theme_get(int theme_id)
{
    if (theme_id < 0 || theme_id >= UI_THEME_COUNT)
        theme_id = UI_THEME_INK_GOLD;
    return &k_themes[theme_id];
}

const char *ui_theme_name(int theme_id)
{
    return ui_theme_get(theme_id)->id_name;
}

/* ============================================================================
 * 2. Context, Focus Stack & Single-Pass Layout Contracts (§2.5)
 * ============================================================================ */
static void notify_param_edited(ui_ctx_t *ctx, const sm5_param_t *p)
{
    if (ctx && ctx->on_param_edited && p)
        ctx->on_param_edited(p, ctx->on_param_edited_user);
}

void ui_ctx_init(ui_ctx_t *ctx)
{
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->theme           = ui_theme_get(UI_THEME_INK_GOLD);
    ctx->scale           = 1.0f;
    ctx->opacity         = 0.50f;
    ctx->global_alpha    = 1.0f;
    ctx->focus_zone      = UI_ZONE_CONTENT;
    ctx->color_drag_ch   = -1;
    ctx->table.drag_col    = -1;
    ctx->table.drag_row_id = -1;
}

void ui_ctx_reset_transient(ui_ctx_t *ctx)
{
    if (!ctx) return;
    if (ctx->focus_zone == UI_ZONE_POPUP) {
        if (ctx->focus_stack_depth > 0 && ctx->focus_stack[0].zone != UI_ZONE_POPUP) {
            ctx->focus_zone = ctx->focus_stack[0].zone;
            ctx->focus_wid  = ctx->focus_stack[0].wid;
        } else {
            ctx->focus_zone = UI_ZONE_CONTENT;
        }
    }
    ctx->slider_drag_wid        = UI_WID_NONE;
    ctx->color_drag_ch          = -1;
    ctx->color_focus_ch         = 0;
    ctx->lay.scrollbar_dragging = 0;
    ctx->nav_need_scroll        = 0;
    ctx->text_edit_wid          = UI_WID_NONE;
    ctx->text_edit_param        = NULL;
    ctx->text_edit_seen_this_frame = 0;
    ctx->hk_owner_wid           = UI_WID_NONE;
    ctx->hk_param               = NULL;
    ctx->popup_kind             = UI_POPUP_NONE;
    ctx->popup_owner_wid        = UI_WID_NONE;
    ctx->popup_just_opened      = 0;
    ctx->dd_param               = NULL;
    ctx->num_param              = NULL;
    ctx->num_select_all         = 0;
    ctx->conflict_target        = NULL;
    ctx->conflict_other         = NULL;
    ctx->conflict_target_val    = 0;
    ctx->table.open             = 0;
    ctx->table.drag_col         = -1;
    ctx->table.drag_row_id      = -1;
    ctx->focus_stack_depth      = 0;
    ctx->tooltip.active         = 0;

    if (ui_input_is_text_focus())
        ui_input_set_text_focus(0);
    if (ui_input_is_hotkey_capturing())
        ui_input_cancel_hotkey_capture();
}

void ui_ctx_push_focus(ui_ctx_t *ctx, ui_focus_zone_t new_zone, uint32_t new_wid)
{
    if (!ctx) return;
    if (ctx->focus_stack_depth < UI_FOCUS_STACK_MAX) {
        ui_focus_frame_t *f = &ctx->focus_stack[ctx->focus_stack_depth++];
        f->zone          = ctx->focus_zone;
        f->wid           = ctx->focus_wid;
        f->scroll_y      = ctx->lay.scroll_y;
        f->scroll_target = ctx->lay.scroll_target;
    }
    ctx->focus_zone = new_zone;
    ctx->focus_wid  = new_wid;
}

void ui_ctx_pop_focus(ui_ctx_t *ctx)
{
    if (!ctx || ctx->focus_stack_depth <= 0)
        return;
    {
        ui_focus_frame_t *f = &ctx->focus_stack[--ctx->focus_stack_depth];
        ctx->focus_zone        = f->zone;
        ctx->focus_wid         = f->wid;
        ctx->lay.scroll_y      = f->scroll_y;
        ctx->lay.scroll_target = f->scroll_target;
    }
}

void ui_ctx_close_popup(ui_ctx_t *ctx)
{
    ui_popup_kind_t prev;
    if (!ctx || ctx->popup_kind == UI_POPUP_NONE)
        return;

    prev = ctx->popup_kind;
    if (prev == UI_POPUP_STAGE_TABLE) {
        ui_table_close(ctx);
        return;
    }
    if (prev == UI_POPUP_NUM_EDIT && ui_input_is_text_focus())
        ui_input_set_text_focus(0);

    ctx->popup_kind           = UI_POPUP_NONE;
    ctx->popup_owner_wid      = UI_WID_NONE;
    ctx->dd_param             = NULL;
    ctx->num_param            = NULL;
    ctx->num_select_all       = 0;
    ctx->conflict_target      = NULL;
    ctx->conflict_other       = NULL;
    ctx->popup_consumed_input = 1;
    ui_ctx_pop_focus(ctx);
}

static void register_nav_item(ui_ctx_t *ctx, uint32_t wid, float content_y, float row_h)
{
    if (ctx->nav_first_wid == UI_WID_NONE)
        ctx->nav_first_wid = wid;

    if (ctx->nav_first_vis_wid == UI_WID_NONE &&
        content_y + row_h * 0.5f >= ctx->lay.scroll_y &&
        content_y < ctx->lay.scroll_y + ctx->lay.view_h) {
        ctx->nav_first_vis_wid = wid;
    }

    if (wid == ctx->focus_wid) {
        ctx->nav_seen_focus = 1;
        ctx->nav_prev_wid   = ctx->nav_last_wid;
        ctx->nav_next_wid   = UI_WID_NONE;
        ctx->nav_focus_y    = content_y;
        ctx->nav_focus_h    = row_h;
    } else if (ctx->nav_seen_focus && ctx->nav_next_wid == UI_WID_NONE) {
        ctx->nav_next_wid = wid;
    }
    ctx->nav_last_wid = wid;
}

static void request_tooltip(ui_ctx_t *ctx, float ax, float ay, float aw, float ah,
                            const char *title, const char *body,
                            const char *extra, uint32_t extra_col)
{
    if (!ctx || ui_ctx_base_input_blocked(ctx))
        return;
    if ((!body || !body[0]) && (!extra || !extra[0]))
        return;
    ctx->tooltip.active    = 1;
    ctx->tooltip.anchor_x  = ax;
    ctx->tooltip.anchor_y  = ay;
    ctx->tooltip.anchor_w  = aw;
    ctx->tooltip.anchor_h  = ah;
    strncpy(ctx->tooltip.title, title ? title : "", sizeof(ctx->tooltip.title) - 1);
    ctx->tooltip.title[sizeof(ctx->tooltip.title) - 1] = '\0';
    strncpy(ctx->tooltip.body, body ? body : "", sizeof(ctx->tooltip.body) - 1);
    ctx->tooltip.body[sizeof(ctx->tooltip.body) - 1] = '\0';
    strncpy(ctx->tooltip.extra, extra ? extra : "", sizeof(ctx->tooltip.extra) - 1);
    ctx->tooltip.extra[sizeof(ctx->tooltip.extra) - 1] = '\0';
    ctx->tooltip.extra_col = extra_col;
}

void ui_ctx_begin_frame(ui_ctx_t *ctx, const ui_input_frame_t *in,
                        int theme_id, float opacity, float global_alpha)
{
    if (!ctx || !in) return;

    ctx->in                   = in;
    ctx->theme_id             = theme_id;
    ctx->theme                = ui_theme_get(theme_id);
    ctx->bb_w                 = ui_gfx_bb_w();
    ctx->bb_h                 = ui_gfx_bb_h();
    ctx->scale                = ui_gfx_scale();
    ctx->opacity              = ui_clampf(opacity, 0.25f, 1.00f);
    ctx->global_alpha         = ui_clampf(global_alpha, 0.00f, 1.00f);
    ctx->caret_blink          = fmodf(ctx->caret_blink + in->dt, 1.0f);
    ctx->popup_consumed_input = 0;
    ctx->popup_just_opened    = 0;
    ctx->text_edit_seen_this_frame = 0;
    ctx->tooltip.active       = 0;

    if (!in->mouse_down[UI_MOUSE_LEFT]) {
        ctx->slider_drag_wid        = UI_WID_NONE;
        ctx->color_drag_ch          = -1;
        ctx->lay.scrollbar_dragging = 0;
    }

    /* Poll pending hotkey capture globally (works even if widget scrolled off-screen) */
    if (ctx->hk_owner_wid != UI_WID_NONE && ctx->hk_param) {
        uint32_t res_hk = 0u;
        ui_hk_status_t st = ui_input_poll_hotkey_result(ctx->hk_owner_wid, &res_hk);
        if (st == UI_HK_CAPTURED) {
            char hk_str[64], msg[160];
            sm5_param_set_hotkey(ctx->hk_param, res_hk, 1);
            notify_param_edited(ctx, ctx->hk_param);
            ui_input_format_hotkey(res_hk, hk_str, sizeof(hk_str));
            _snprintf(msg, sizeof(msg), "%s: %s",
                      ui_i18n_param_label(ctx->hk_param), hk_str);
            msg[sizeof(msg) - 1] = '\0';
            ui_overlay_toast(msg, 2.2f);
            ctx->hk_owner_wid = UI_WID_NONE;
            ctx->hk_param     = NULL;
            ctx->popup_consumed_input = 1;
        } else if (st == UI_HK_CLEARED) {
            char msg[160];
            sm5_param_set_hotkey(ctx->hk_param, 0u, 1);
            notify_param_edited(ctx, ctx->hk_param);
            _snprintf(msg, sizeof(msg), "%s: %s",
                      ui_i18n_param_label(ctx->hk_param),
                      ui_i18n_ui("common.none", "None"));
            msg[sizeof(msg) - 1] = '\0';
            ui_overlay_toast(msg, 2.0f);
            ctx->hk_owner_wid = UI_WID_NONE;
            ctx->hk_param     = NULL;
            ctx->popup_consumed_input = 1;
        } else if (st == UI_HK_CANCELLED || st == UI_HK_IDLE) {
            ctx->hk_owner_wid = UI_WID_NONE;
            ctx->hk_param     = NULL;
            if (st == UI_HK_CANCELLED)
                ctx->popup_consumed_input = 1;
        }
    }

    /* Process inline STRING editing globally so submit/cancel works reliably */
    if (ctx->text_edit_wid != UI_WID_NONE && ctx->text_edit_param) {
        if (!ui_input_is_text_focus()) {
            ctx->text_edit_wid   = UI_WID_NONE;
            ctx->text_edit_param = NULL;
        } else {
            uint32_t tf = ui_input_edit_text(in, ctx->text_edit_buf, sizeof(ctx->text_edit_buf));
            if (tf & UI_TEXT_SUBMITTED) {
                sm5_param_set_string(ctx->text_edit_param, ctx->text_edit_buf, 1);
                notify_param_edited(ctx, ctx->text_edit_param);
                ui_input_set_text_focus(0);
                ctx->text_edit_wid   = UI_WID_NONE;
                ctx->text_edit_param = NULL;
                ctx->popup_consumed_input = 1;
            } else if (tf & UI_TEXT_CANCELLED) {
                ui_input_set_text_focus(0);
                ctx->text_edit_wid   = UI_WID_NONE;
                ctx->text_edit_param = NULL;
                ctx->popup_consumed_input = 1;
            }
        }
    }
}

void ui_layout_begin(ui_ctx_t *ctx, float x, float y, float w, float h)
{
    ui_layout_t *lay;
    if (!ctx) return;
    lay = &ctx->lay;
    lay->view_x   = x;
    lay->view_y   = y;
    lay->view_w   = w;
    lay->view_h   = h;
    lay->cursor_y = 0.0f;
    lay->scale    = ctx->scale;

    ctx->nav_first_wid     = UI_WID_NONE;
    ctx->nav_first_vis_wid = UI_WID_NONE;
    ctx->nav_last_wid      = UI_WID_NONE;
    ctx->nav_prev_wid      = UI_WID_NONE;
    ctx->nav_next_wid      = UI_WID_NONE;
    ctx->nav_seen_focus    = 0;
    ctx->nav_focus_y       = 0.0f;
    ctx->nav_focus_h       = 0.0f;

    /* Smooth scroll easing */
    {
        float max_s = lay->content_h - lay->view_h;
        float k;
        if (max_s < 0.0f) max_s = 0.0f;
        if (!ui_ctx_base_input_blocked(ctx) && ctx->in->wheel_y != 0.0f &&
            ui_input_hit(ctx->in, x, y, w, h)) {
            lay->scroll_target -= ctx->in->wheel_y * (UI_ROW_PARAM_H * ctx->scale * 2.4f);
            ctx->nav_need_scroll = 0;
        }
        lay->scroll_target = ui_clampf(lay->scroll_target, 0.0f, max_s);
        k = 1.0f - expf(-18.0f * ctx->in->dt);
        lay->scroll_y += (lay->scroll_target - lay->scroll_y) * k;
        if (fabsf(lay->scroll_target - lay->scroll_y) < 0.25f)
            lay->scroll_y = lay->scroll_target;
        lay->scroll_y = ui_clampf(lay->scroll_y, 0.0f, max_s);
    }

    ui_gfx_set_layer(UI_LAYER_BASE);
    ui_gfx_push_clip(x, y, w, h);
}

void ui_layout_end(ui_ctx_t *ctx)
{
    ui_layout_t *lay;
    float max_s;
    if (!ctx) return;

    lay = &ctx->lay;
    lay->content_h = lay->cursor_y;
    max_s = lay->content_h - lay->view_h;
    if (max_s < 0.0f) max_s = 0.0f;
    lay->scroll_target = ui_clampf(lay->scroll_target, 0.0f, max_s);

    ui_gfx_pop_clip();

    /* Draw interactive scrollbar on right edge if content overflows */
    if (max_s > 0.5f) {
        const ui_theme_t *th = ctx->theme;
        const ui_input_frame_t *in = ctx->in;
        float s = ctx->scale;
        float sb_w = 7.0f * s;
        float sb_x = lay->view_x + lay->view_w - sb_w - 2.0f * s;
        float sb_y = lay->view_y + 4.0f * s;
        float sb_h = lay->view_h - 8.0f * s;
        float thumb_h = (lay->view_h / lay->content_h) * sb_h;
        float thumb_y;
        int hov;

        if (thumb_h < 26.0f * s) thumb_h = 26.0f * s;
        thumb_y = sb_y + (lay->scroll_y / max_s) * (sb_h - thumb_h);
        hov = !ui_ctx_base_input_blocked(ctx) &&
              ui_input_hit(in, sb_x - 4.0f * s, sb_y, sb_w + 8.0f * s, sb_h);

        if (hov && in->mouse_pressed[UI_MOUSE_LEFT]) {
            lay->scrollbar_dragging    = 1;
            lay->scrollbar_grab_y      = in->mouse_y;
            lay->scrollbar_grab_scroll = lay->scroll_target;
            ctx->nav_need_scroll       = 0;
        }
        if (lay->scrollbar_dragging && (sb_h - thumb_h) > 1.0f) {
            float dy = in->mouse_y - lay->scrollbar_grab_y;
            lay->scroll_target = ui_clampf(
                lay->scrollbar_grab_scroll + (dy / (sb_h - thumb_h)) * max_s,
                0.0f, max_s);
            lay->scroll_y        = lay->scroll_target;
            ctx->nav_need_scroll = 0;
        }

        ui_gfx_round_rect(sb_x, sb_y, sb_w, sb_h, sb_w * 0.5f,
                          ui_color_mul_alpha(th->ctrl_bg, 0.7f), 0.0f, 0u);
        ui_gfx_round_rect(sb_x, thumb_y, sb_w, thumb_h, sb_w * 0.5f,
                          (hov || lay->scrollbar_dragging) ? th->accent_bright : th->accent,
                          0.0f, 0u);
    }

    /* Linear content-zone focus stepping + automatic scroll-into-view (§2.5.3) */
    if (!ui_ctx_base_input_blocked(ctx) &&
        !ui_input_is_text_focus() &&
        ctx->focus_zone == UI_ZONE_CONTENT &&
        ctx->nav_first_wid != UI_WID_NONE) {
        if (ctx->nav_need_scroll && ctx->nav_seen_focus) {
            float pad = 12.0f * ctx->scale;
            if (ctx->nav_focus_y < lay->scroll_target + pad)
                lay->scroll_target = ctx->nav_focus_y - pad;
            else if (ctx->nav_focus_y + ctx->nav_focus_h > lay->scroll_target + lay->view_h - pad)
                lay->scroll_target = ctx->nav_focus_y + ctx->nav_focus_h - lay->view_h + pad;
            lay->scroll_target = ui_clampf(lay->scroll_target, 0.0f, max_s);
            ctx->nav_need_scroll = 0;
        }

        if (!ctx->nav_seen_focus) {
            ctx->focus_wid = (ctx->nav_first_vis_wid != UI_WID_NONE)
                           ? ctx->nav_first_vis_wid
                           : ctx->nav_first_wid;
            /* Recover lost focus in-place without yanking scroll to top in mouse mode;
             * only request scroll-into-view if gamepad mode has no visible navigable row. */
            if (ctx->in->active_mode == UI_INPUT_MODE_PAD &&
                ctx->nav_first_vis_wid == UI_WID_NONE) {
                ctx->nav_need_scroll = 1;
            } else {
                ctx->nav_need_scroll = 0;
            }
        } else if (ctx->in->nav_up) {
            ctx->focus_wid       = (ctx->nav_prev_wid != UI_WID_NONE) ? ctx->nav_prev_wid : ctx->nav_last_wid;
            ctx->nav_need_scroll = 1;
        } else if (ctx->in->nav_down) {
            ctx->focus_wid       = (ctx->nav_next_wid != UI_WID_NONE) ? ctx->nav_next_wid : ctx->nav_first_wid;
            ctx->nav_need_scroll = 1;
        }
    }
}

/* ============================================================================
 * 3. Common Visual Components (Clipped Text, Badges, Buttons, Card Headers)
 * ============================================================================ */
void ui_widget_draw_text_centered_clipped(ui_font_slot_t slot,
                                          float box_x, float box_y,
                                          float box_w, float box_h,
                                          float pad_x, uint32_t col,
                                          const char *utf8)
{
    float inner_w = box_w - pad_x * 2.0f;
    float tw, lh, tx, ty;
    if (!utf8 || !utf8[0] || inner_w <= 0.0f || box_h <= 0.0f) return;

    lh = ui_font_line_height(slot);
    ty = box_y + (box_h - lh) * 0.5f;
    tw = ui_font_measure_width(slot, utf8);

    if (tw <= inner_w) {
        tx = box_x + (box_w - tw) * 0.5f;
        ui_font_draw(slot, tx, ty, col, utf8);
    } else {
        tx = box_x + pad_x;
        ui_gfx_push_clip(tx, box_y, inner_w, box_h);
        ui_font_draw_clipped(slot, tx, ty, inner_w, col, utf8);
        ui_gfx_pop_clip();
    }
}

void ui_widget_draw_text_left_clipped(ui_font_slot_t slot,
                                      float x, float box_y,
                                      float max_w, float box_h,
                                      uint32_t col, const char *utf8)
{
    float lh, ty;
    if (!utf8 || !utf8[0] || max_w <= 0.0f || box_h <= 0.0f) return;

    lh = ui_font_line_height(slot);
    ty = box_y + (box_h - lh) * 0.5f;
    if (ui_font_measure_width(slot, utf8) <= max_w) {
        ui_font_draw(slot, x, ty, col, utf8);
    } else {
        ui_gfx_push_clip(x, box_y, max_w, box_h);
        ui_font_draw_clipped(slot, x, ty, max_w, col, utf8);
        ui_gfx_pop_clip();
    }
}

void ui_widget_badge(const ui_ctx_t *ctx, float x, float y, uint32_t col, const char *label)
{
    float s = ctx->scale;
    float tw, lh, bw, bh;
    if (!label || !label[0]) return;
    tw = ui_font_measure_width(UI_FONT_SMALL, label);
    lh = ui_font_line_height(UI_FONT_SMALL);
    bw = tw + 12.0f * s;
    bh = lh + 4.0f * s;
    ui_gfx_round_rect(x, y, bw, bh, bh * 0.5f,
                      ui_color_with_alpha(col, 42u), 1.0f, col);
    ui_font_draw(UI_FONT_SMALL, x + 6.0f * s, y + 2.0f * s, col, label);
}

int ui_widget_button(ui_ctx_t *ctx, uint32_t wid, float x, float y, float w, float h,
                     const char *label, int is_accent, int disabled, int focused)
{
    const ui_theme_t *th = ctx->theme;
    const ui_input_frame_t *in = ctx->in;
    float s = ctx->scale;
    int blocked = ui_ctx_base_input_blocked(ctx);
    int hov = (!disabled && !blocked) && ui_input_hit(in, x, y, w, h);
    int pressed = 0;
    uint32_t bg, bd, fg;
    (void)wid;

    if (disabled) {
        bg = ui_color_mul_alpha(th->ctrl_bg, 0.55f);
        bd = ui_color_mul_alpha(th->ctrl_border, 0.45f);
        fg = th->text_locked;
    } else if (is_accent) {
        bg = (hov || focused) ? th->accent_bright : th->accent;
        bd = th->accent_bright;
        fg = th->accent_text;
    } else {
        bg = hov ? th->ctrl_hover_bg : (focused ? th->ctrl_focus_bg : th->ctrl_bg);
        bd = (hov || focused) ? th->accent_bright : th->ctrl_border;
        fg = (hov || focused) ? th->accent_bright : th->text_main;
    }

    ui_gfx_round_rect(x, y, w, h, 6.0f * s, bg, 1.0f, bd);
    ui_widget_draw_text_centered_clipped(UI_FONT_BODY, x, y, w, h, 6.0f * s, fg, label);

    if (hov && in->mouse_pressed[UI_MOUSE_LEFT])
        pressed = 1;
    else if (!disabled && !blocked && focused && in->nav_confirm)
        pressed = 1;
    return pressed;
}

int ui_widget_card_header(ui_ctx_t *ctx, uint32_t wid, const char *title,
                          int count, int *in_out_collapsed)
{
    float s = ctx->scale;
    float row_h = UI_ROW_CARD_HDR_H * s;
    float sy = 0.0f, cy = 0.0f;
    int visible, focused, hov, toggled = 0;
    float x = ctx->lay.view_x;
    float w = ctx->lay.view_w - 14.0f * s;
    int collapsed = in_out_collapsed ? *in_out_collapsed : 0;

    if (ctx->lay.cursor_y > 0.5f)
        ctx->lay.cursor_y += UI_CARD_GAP_H * s;

    visible = ui_layout_alloc_row(&ctx->lay, row_h, &sy, &cy);
    if (!visible) {
        register_nav_item(ctx, wid, cy, row_h);
        return 0;
    }

    hov     = !ui_ctx_base_input_blocked(ctx) &&
              ui_input_hit(ctx->in, x, sy, w, row_h) &&
              ui_input_hit(ctx->in, ctx->lay.view_x, ctx->lay.view_y,
                           ctx->lay.view_w, ctx->lay.view_h);

    if (hov && ctx->in->mouse_pressed[UI_MOUSE_LEFT]) {
        ctx->focus_zone      = UI_ZONE_CONTENT;
        ctx->focus_wid       = wid;
        ctx->nav_need_scroll = 0;
        toggled              = 1;
    }

    register_nav_item(ctx, wid, cy, row_h);
    focused = (ctx->focus_zone == UI_ZONE_CONTENT && ctx->focus_wid == wid);

    if (!toggled && focused && !ui_ctx_base_input_blocked(ctx) && !ui_input_is_text_focus() &&
        ctx->in->nav_confirm) {
        toggled = 1;
    }

    if (toggled && in_out_collapsed) {
        collapsed = !collapsed;
        *in_out_collapsed = collapsed;
    }

    {
        const ui_theme_t *th = ctx->theme;
        char cbuf[24];
        float cw = 0.0f;
        float title_max_w;

        ui_gfx_round_rect(x, sy, w, row_h, 7.0f * s,
                          (hov || focused) ? th->ctrl_focus_bg : th->card_hdr_bg,
                          1.0f, focused ? th->accent_bright : th->card_border);
        ui_gfx_round_rect(x + 1.0f, sy + 7.0f * s, 3.0f * s, row_h - 14.0f * s,
                          1.5f * s, th->accent_bar, 0.0f, 0u);
        ui_font_draw(UI_FONT_SMALL, x + 12.0f * s,
                     sy + (row_h - ui_font_line_height(UI_FONT_SMALL)) * 0.5f,
                     th->accent, collapsed ? ">" : "v");

        if (count >= 0) {
            _snprintf(cbuf, sizeof(cbuf), "%d", count);
            cbuf[sizeof(cbuf) - 1] = '\0';
            cw = ui_font_measure_width(UI_FONT_SMALL, cbuf);
            ui_font_draw(UI_FONT_SMALL, x + w - cw - 14.0f * s,
                         sy + (row_h - ui_font_line_height(UI_FONT_SMALL)) * 0.5f,
                         th->text_sub, cbuf);
            title_max_w = w - cw - 54.0f * s;
        } else {
            title_max_w = w - 42.0f * s;
        }
        if (title_max_w < 0.0f) title_max_w = 0.0f;
        ui_widget_draw_text_left_clipped(UI_FONT_SUBTITLE, x + 28.0f * s, sy,
                                         title_max_w, row_h, th->accent_bright, title);
    }
    return toggled;
}

/* ============================================================================
 * 4. Popup Openers (Enum Dropdown / Exact Numeric Edit / Conflict Switch)
 * ============================================================================ */
static int default_enable_val(const sm5_param_t *p)
{
    if (!p) return 1;
    if (p->def_val != 0.0) return (int)p->def_val;
    if (p->step >= 1.0)    return (int)p->step;
    return 1;
}

static void open_enum_dropdown(ui_ctx_t *ctx, uint32_t wid, const sm5_param_t *p,
                               float ax, float ay, float aw, float ah)
{
    int cur = (p && p->value_ptr) ? *(const int *)p->value_ptr : 0;
    ui_ctx_push_focus(ctx, UI_ZONE_POPUP, wid);
    ctx->popup_kind           = UI_POPUP_ENUM_DROPDOWN;
    ctx->popup_owner_wid      = wid;
    ctx->popup_anchor_x       = ax;
    ctx->popup_anchor_y       = ay;
    ctx->popup_anchor_w       = aw;
    ctx->popup_anchor_h       = ah;
    ctx->dd_param             = p;
    ctx->dd_sel_idx           = sm5_param_enum_index(p, cur);
    ctx->dd_scroll_y          = 0.0f;
    ctx->popup_consumed_input = 1;
    ctx->popup_just_opened    = 1;
}

static void open_num_edit_popup(ui_ctx_t *ctx, uint32_t wid, const sm5_param_t *p,
                                float ax, float ay, float aw, float ah)
{
    ui_ctx_push_focus(ctx, UI_ZONE_POPUP, wid);
    ctx->popup_kind           = UI_POPUP_NUM_EDIT;
    ctx->popup_owner_wid      = wid;
    ctx->popup_anchor_x       = ax;
    ctx->popup_anchor_y       = ay;
    ctx->popup_anchor_w       = aw;
    ctx->popup_anchor_h       = ah;
    ctx->num_param            = p;
    sm5_param_format_value(p, ctx->num_buf, sizeof(ctx->num_buf));
    ctx->num_select_all       = (ctx->num_buf[0] != '\0');
    ui_input_set_text_focus(1);
    ctx->popup_consumed_input = 1;
    ctx->popup_just_opened    = 1;
}

static void open_conflict_popup(ui_ctx_t *ctx, uint32_t wid,
                                const sm5_param_t *target, const sm5_param_t *other,
                                int target_val)
{
    ui_ctx_push_focus(ctx, UI_ZONE_POPUP, wid);
    ctx->popup_kind           = UI_POPUP_CONFLICT_PROMPT;
    ctx->popup_owner_wid      = wid;
    ctx->conflict_target      = target;
    ctx->conflict_other       = other;
    ctx->conflict_target_val  = target_val ? target_val : default_enable_val(target);
    ctx->conflict_sel_btn     = 0;
    ctx->popup_consumed_input = 1;
    ctx->popup_just_opened    = 1;
}

/* ============================================================================
 * 5. Full 9-Type sm5_param_t Widget Renderer
 * ============================================================================ */
static float snap_to_step(double val, double min_v, double max_v, double step)
{
    if (step > 0.0) {
        double n = floor((val - min_v) / step + 0.5);
        val = min_v + n * step;
    }
    if (val < min_v) val = min_v;
    if (val > max_v) val = max_v;
    return (float)val;
}

static int render_readonly_telemetry_row(ui_ctx_t *ctx, uint32_t wid, const sm5_param_t *p)
{
    float s = ctx->scale;
    float row_h = UI_ROW_TELEMETRY_H * s;
    float sy = 0.0f, cy = 0.0f;
    float x = ctx->lay.view_x + 4.0f * s;
    float w = ctx->lay.view_w - 18.0f * s;
    char vbuf[96];
    const ui_theme_t *th = ctx->theme;
    const char *lbl;
    float lw, vw, max_vw, lbl_max_w;

    if (!ui_layout_alloc_row(&ctx->lay, row_h, &sy, &cy))
        return 0;
    (void)wid;

    lbl = ui_i18n_param_label(p);
    sm5_param_format_value(p, vbuf, sizeof(vbuf));
    lw = ui_font_measure_width(UI_FONT_SMALL, lbl);
    vw = ui_font_measure_width(UI_FONT_SMALL, vbuf);
    if (lw + vw + 36.0f * s > w) {
        max_vw = w * 0.45f;
        if (vw > max_vw) vw = max_vw;
        lbl_max_w = w - vw - 36.0f * s;
        if (lbl_max_w < 0.0f) lbl_max_w = 0.0f;
    } else {
        lbl_max_w = w - vw - 36.0f * s;
    }

    ui_gfx_round_rect(x, sy + 1.0f, w, row_h - 2.0f, 4.0f * s,
                      ui_color_mul_alpha(th->card_bg, 0.72f), 0.0f, 0u);
    ui_widget_draw_text_left_clipped(UI_FONT_SMALL, x + 12.0f * s, sy, lbl_max_w, row_h,
                                     th->text_sub, lbl);
    ui_widget_draw_text_left_clipped(UI_FONT_SMALL, x + w - vw - 12.0f * s, sy, vw, row_h,
                                     th->accent_bright, vbuf);

    if (!ui_ctx_base_input_blocked(ctx) &&
        ui_input_hit(ctx->in, x, sy, w, row_h) &&
        ui_input_hit(ctx->in, ctx->lay.view_x, ctx->lay.view_y,
                     ctx->lay.view_w, ctx->lay.view_h)) {
        request_tooltip(ctx, x, sy, w, row_h, lbl, ui_i18n_param_tip(p), NULL, 0u);
    }
    return 0;
}

int ui_widget_param_row(ui_ctx_t *ctx, const sm5_param_t *p)
{
    uint32_t pidx, wid;
    float s, base_h, extra_h = 0.0f, total_h;
    float sy = 0.0f, cy = 0.0f;
    int visible, focused, hov_row, locked, is_def, is_env, has_conflict, is_exp;
    const sm5_param_t *conflict_other = NULL;
    const ui_theme_t *th;
    const ui_input_frame_t *in;
    float x, w, ctrl_x, ctrl_w, lbl_w;
    float base_ctrl_w, max_ctrl_w, cap_ctrl_w;
    const char *lbl;
    float lbl_need_w, badges_w = 0.0f;
    const char *badge_apply_lbl = NULL;
    uint32_t badge_apply_col = 0u;
    float badge_apply_w = 0.0f, badge_env_w = 0.0f, badge_conf_w = 0.0f, badge_exp_w = 0.0f;
    int enum_mode = 0; /* 0=seg equal, 1=seg proportional, 2=carousel */
    float enum_opt_w[3] = { 0.0f, 0.0f, 0.0f };
    float enum_prop_need = 0.0f;
    int changed = 0;
    int in_viewport;

    if (!ctx || !p)
        return 0;

    pidx = sm5_param_index(p);
    wid  = (pidx != (uint32_t)-1) ? UI_WID_PARAM(pidx) : (UI_WID_FIXED_BASE + 999u);

    if (p->flags & SM5_PF_READONLY)
        return render_readonly_telemetry_row(ctx, wid, p);

    s      = ctx->scale;
    base_h = UI_ROW_PARAM_H * s;
    if (p->type == SM5_PARAM_COLOR3 && ctx->color_expanded_wid == wid)
        extra_h = UI_ROW_COLOR3_EXT_H * s;
    total_h = base_h + extra_h;

    visible = ui_layout_alloc_row(&ctx->lay, total_h, &sy, &cy);
    if (!visible) {
        register_nav_item(ctx, wid, cy, total_h);
        return 0;
    }

    th = ctx->theme;
    in = ctx->in;
    x  = ctx->lay.view_x + 4.0f * s;
    w  = ctx->lay.view_w - 18.0f * s;

    in_viewport = ui_input_hit(in, ctx->lay.view_x, ctx->lay.view_y,
                               ctx->lay.view_w, ctx->lay.view_h);
    hov_row = !ui_ctx_base_input_blocked(ctx) && in_viewport &&
              ui_input_hit(in, x, sy, w, total_h);

    if (hov_row && in->mouse_pressed[UI_MOUSE_LEFT]) {
        ctx->focus_zone      = UI_ZONE_CONTENT;
        ctx->focus_wid       = wid;
        ctx->nav_need_scroll = 0;
    } else if (hov_row && in->mouse_pressed[UI_MOUSE_RIGHT]) {
        ctx->nav_need_scroll = 0;
    }

    register_nav_item(ctx, wid, cy, total_h);
    focused = (ctx->focus_zone == UI_ZONE_CONTENT && ctx->focus_wid == wid);

    locked       = !sm5_param_is_dep_satisfied(p);
    is_def       = sm5_param_is_default(p);
    is_env       = sm5_config_is_env_overridden(p);
    has_conflict = sm5_param_is_conflicting(p, &conflict_other);
    is_exp       = ((p->flags & SM5_PF_EXPERIMENTAL) != 0u);

    /* Right-click or gamepad reset (X/Y) resets single parameter to default */
    if (!locked && p->type != SM5_PARAM_ACTION && p->type != SM5_PARAM_TABLE && !is_def) {
        int do_reset = (hov_row && in->mouse_pressed[UI_MOUSE_RIGHT]) ||
                       (focused && !ui_ctx_base_input_blocked(ctx) &&
                        !ui_input_is_text_focus() && in->nav_reset);
        if (do_reset) {
            int cur_zero = 0;
            int def_nz   = 0;
            if ((p->type == SM5_PARAM_BOOL || p->type == SM5_PARAM_INT || p->type == SM5_PARAM_ENUM) &&
                p->value_ptr) {
                cur_zero = (*(const int *)p->value_ptr == 0);
                def_nz   = ((int)p->def_val != 0);
            }
            if (cur_zero && def_nz && has_conflict && conflict_other) {
                open_conflict_popup(ctx, wid, p, conflict_other, (int)p->def_val);
            } else if (sm5_param_reset_one(p, 1)) {
                char msg[160];
                notify_param_edited(ctx, p);
                _snprintf(msg, sizeof(msg), "%s: %s",
                          ui_i18n_param_label(p),
                          ui_i18n_ui("common.reset_default", "Reset to default"));
                msg[sizeof(msg) - 1] = '\0';
                ui_overlay_toast(msg, 1.8f);
                changed = 1;
                is_def  = 1;
            }
        }
    }

    /* Row background & focus accent bar */
    if (focused || hov_row) {
        ui_gfx_round_rect(x, sy + 1.0f, w, total_h - 2.0f, 6.0f * s,
                          focused ? th->row_focus_bg : th->row_hover_bg,
                          focused ? 1.0f : 0.0f, focused ? th->accent : 0u);
    } else {
        ui_gfx_round_rect(x, sy + 1.0f, w, total_h - 2.0f, 6.0f * s,
                          ui_color_mul_alpha(th->card_bg, 0.58f), 0.0f, 0u);
    }

    /* Modified indicator dot on left margin */
    if (!is_def && p->type != SM5_PARAM_ACTION && p->type != SM5_PARAM_TABLE) {
        ui_gfx_round_rect(x + 5.0f * s, sy + base_h * 0.5f - 3.0f * s,
                          5.0f * s, 5.0f * s, 2.5f * s, th->accent_bright, 0.0f, 0u);
    }

    /* Pre-measure label & badges so wide ENUMs/buttons can expand left cleanly */
    lbl = ui_i18n_param_label(p);
    lbl_need_w = ui_font_measure_width(UI_FONT_BODY, lbl);

    if (p->apply == SM5_APPLY_RESTART) {
        badge_apply_lbl = ui_i18n_ui("badge.restart", "RESTART");
        badge_apply_col = th->badge_restart;
        badge_apply_w   = ui_font_measure_width(UI_FONT_SMALL, badge_apply_lbl) + 12.0f * s;
        badges_w       += badge_apply_w + 4.0f * s;
    } else if (p->apply == SM5_APPLY_STAGE_RELOAD) {
        badge_apply_lbl = ui_i18n_ui("badge.stage", "STAGE");
        badge_apply_col = th->badge_stage;
        badge_apply_w   = ui_font_measure_width(UI_FONT_SMALL, badge_apply_lbl) + 12.0f * s;
        badges_w       += badge_apply_w + 4.0f * s;
    }
    if (is_env) {
        badge_env_w = ui_font_measure_width(UI_FONT_SMALL, "ENV") + 12.0f * s;
        badges_w   += badge_env_w + 4.0f * s;
    }
    if (has_conflict) {
        badge_conf_w = ui_font_measure_width(UI_FONT_SMALL, ui_i18n_ui("badge.conflict", "CONFLICT")) + 12.0f * s;
        badges_w    += badge_conf_w + 4.0f * s;
    }
    if (is_exp) {
        badge_exp_w = ui_font_measure_width(UI_FONT_SMALL, ui_i18n_ui("badge.experimental", "EXP")) + 12.0f * s;
        badges_w   += badge_exp_w + 4.0f * s;
    }

    base_ctrl_w = w * 0.42f;
    if (base_ctrl_w < 210.0f * s) base_ctrl_w = 210.0f * s;
    if (base_ctrl_w > 340.0f * s) base_ctrl_w = 340.0f * s;
    if (base_ctrl_w > w * 0.62f)  base_ctrl_w = w * 0.62f;

    cap_ctrl_w = w * 0.68f;
    max_ctrl_w = w - 16.0f * s - lbl_need_w - badges_w - 22.0f * s - 10.0f * s;
    if (max_ctrl_w > cap_ctrl_w)  max_ctrl_w = cap_ctrl_w;
    if (max_ctrl_w < base_ctrl_w) max_ctrl_w = base_ctrl_w;

    ctrl_w = base_ctrl_w;

    if (p->type == SM5_PARAM_ENUM && p->enum_count > 0) {
        int cnt = p->enum_count;
        int i;
        float max_opt_w = 0.0f, sum_opt_w = 0.0f;

        if (cnt <= 3) {
            float eq_need;
            for (i = 0; i < cnt; i++) {
                float ow = ui_font_measure_width(UI_FONT_SMALL, ui_i18n_param_enum(p, i));
                enum_opt_w[i] = ow;
                if (ow > max_opt_w) max_opt_w = ow;
                sum_opt_w += ow;
            }
            eq_need        = (max_opt_w + 16.0f * s) * (float)cnt;
            enum_prop_need = sum_opt_w + 18.0f * s * (float)cnt;

            if (eq_need <= base_ctrl_w) {
                enum_mode = 0;
                ctrl_w    = base_ctrl_w;
            } else if (enum_prop_need <= base_ctrl_w) {
                enum_mode = 1;
                ctrl_w    = base_ctrl_w;
            } else if (eq_need <= max_ctrl_w) {
                enum_mode = 0;
                ctrl_w    = ceilf(eq_need);
            } else if (enum_prop_need <= max_ctrl_w) {
                enum_mode = 1;
                ctrl_w    = ceilf(enum_prop_need);
            } else {
                float car_need = max_opt_w + 68.0f * s;
                enum_mode = 2;
                if (car_need > base_ctrl_w)
                    ctrl_w = (car_need <= max_ctrl_w) ? ceilf(car_need) : max_ctrl_w;
            }
        } else {
            float car_need;
            enum_mode = 2;
            for (i = 0; i < cnt; i++) {
                float ow = ui_font_measure_width(UI_FONT_SMALL, ui_i18n_param_enum(p, i));
                if (ow > max_opt_w) max_opt_w = ow;
            }
            car_need = max_opt_w + 68.0f * s;
            if (car_need > base_ctrl_w)
                ctrl_w = (car_need <= max_ctrl_w) ? ceilf(car_need) : max_ctrl_w;
        }
    } else if (p->type == SM5_PARAM_ACTION || p->type == SM5_PARAM_TABLE) {
        const char *blbl = (p->type == SM5_PARAM_TABLE)
                           ? ui_i18n_ui("table.open_btn", "Open 35-Stage Table...")
                           : ui_i18n_ui("common.execute", "Run Action");
        float need = ui_font_measure_width(UI_FONT_BODY, blbl) + 24.0f * s;
        if (need > base_ctrl_w)
            ctrl_w = (need <= max_ctrl_w) ? ceilf(need) : max_ctrl_w;
    }

    ctrl_x = x + w - ctrl_w - 10.0f * s;

    /* Left side: Localized label + compact Apply / [ENV] / Conflict badges */
    {
        float lbl_x = x + 16.0f * s;
        float badge_min_x = lbl_x + 66.0f * s;
        float bx = ctrl_x - 8.0f * s;
        float by = sy + (base_h - (ui_font_line_height(UI_FONT_SMALL) + 4.0f * s)) * 0.5f;
        uint32_t lbl_col = locked ? th->text_locked
                         : (focused ? th->accent_bright : th->text_main);

        /* Right-aligned badges inside label column (skip cleanly if space exhausted) */
        if (badge_apply_lbl && bx - badge_apply_w >= badge_min_x) {
            bx -= badge_apply_w;
            ui_widget_badge(ctx, bx, by, badge_apply_col, badge_apply_lbl);
            bx -= 4.0f * s;
        }
        if (is_env && bx - badge_env_w >= badge_min_x) {
            bx -= badge_env_w;
            ui_widget_badge(ctx, bx, by, th->badge_env, "ENV");
            bx -= 4.0f * s;
        }
        if (has_conflict && bx - badge_conf_w >= badge_min_x) {
            bx -= badge_conf_w;
            ui_widget_badge(ctx, bx, by, th->badge_conflict,
                            ui_i18n_ui("badge.conflict", "CONFLICT"));
            bx -= 4.0f * s;
        }
        if (is_exp && bx - badge_exp_w >= badge_min_x) {
            bx -= badge_exp_w;
            ui_widget_badge(ctx, bx, by, th->badge_stage,
                            ui_i18n_ui("badge.experimental", "EXP"));
            bx -= 4.0f * s;
        }

        lbl_w = bx - lbl_x - 6.0f * s;
        if (lbl_w < 0.0f) lbl_w = 0.0f;
        ui_widget_draw_text_left_clipped(UI_FONT_BODY, lbl_x, sy, lbl_w, base_h, lbl_col, lbl);
    }

    /* Right side: Type-specific widget */
    switch (p->type) {
    case SM5_PARAM_BOOL: {
        int val = p->value_ptr ? (*(const int *)p->value_ptr != 0) : 0;
        float sw_w = 46.0f * s;
        float sw_h = 22.0f * s;
        float sw_x = ctrl_x + ctrl_w - sw_w;
        float sw_y = sy + (base_h - sw_h) * 0.5f;
        float knob = sw_h - 4.0f * s;
        float kx   = val ? (sw_x + sw_w - knob - 2.0f * s) : (sw_x + 2.0f * s);
        int hov    = !locked && !ui_ctx_base_input_blocked(ctx) && in_viewport &&
                     ui_input_hit(in, ctrl_x, sy + 2.0f, ctrl_w, base_h - 4.0f);
        int trigger = (hov && in->mouse_pressed[UI_MOUSE_LEFT]) ||
                      (!locked && focused && !ui_ctx_base_input_blocked(ctx) &&
                       !ui_input_is_text_focus() &&
                       (in->nav_confirm || in->nav_left || in->nav_right));
        const char *st_txt = val ? ui_i18n_ui("common.on", "ON") : ui_i18n_ui("common.off", "OFF");
        float st_w = ui_font_measure_width(UI_FONT_SMALL, st_txt);
        float st_x = sw_x - st_w - 10.0f * s;
        float st_max_w;

        if (trigger) {
            if (!val && has_conflict && conflict_other) {
                open_conflict_popup(ctx, wid, p, conflict_other, 1);
            } else if (sm5_param_set_bool(p, !val, 1)) {
                notify_param_edited(ctx, p);
                val     = !val;
                changed = 1;
                st_txt  = val ? ui_i18n_ui("common.on", "ON") : ui_i18n_ui("common.off", "OFF");
                st_w    = ui_font_measure_width(UI_FONT_SMALL, st_txt);
                st_x    = sw_x - st_w - 10.0f * s;
            }
        }

        if (st_x < ctrl_x) st_x = ctrl_x;
        st_max_w = sw_x - st_x - 8.0f * s;
        ui_widget_draw_text_left_clipped(UI_FONT_SMALL, st_x, sy, st_max_w, base_h,
                                         locked ? th->text_locked : (val ? th->accent_bright : th->text_sub),
                                         st_txt);

        if (val && !locked) {
            ui_gfx_round_rect_grad(sw_x, sw_y, sw_w, sw_h, sw_h * 0.5f,
                                   th->accent_bright, th->accent, 1.0f, th->accent_bright);
        } else {
            ui_gfx_round_rect(sw_x, sw_y, sw_w, sw_h, sw_h * 0.5f,
                              th->ctrl_bg, 1.0f,
                              locked ? th->text_locked : (hov || focused ? th->accent : th->ctrl_border));
        }
        ui_gfx_round_rect(kx, sw_y + 2.0f * s, knob, knob, knob * 0.5f,
                          locked ? th->text_locked : (val ? th->accent_text : th->text_sub),
                          0.0f, 0u);
        break;
    }

    case SM5_PARAM_INT:
    case SM5_PARAM_FLOAT: {
        double cur_d = (p->type == SM5_PARAM_INT)
                       ? (p->value_ptr ? (double)(*(const int *)p->value_ptr) : 0.0)
                       : (p->value_ptr ? (double)(*(const float *)p->value_ptr) : 0.0);
        double min_v = p->min_val;
        double max_v = (p->max_val > p->min_val) ? p->max_val : (p->min_val + 1.0);
        double step  = (p->step > 0.0) ? p->step : ((p->type == SM5_PARAM_INT) ? 1.0 : (max_v - min_v) * 0.01);
        float btn_w  = 22.0f * s;
        float val_w;
        float gap    = 6.0f * s;
        float minus_x, track_x, track_w, plus_x, val_x;
        float track_h = 7.0f * s;
        float track_y = sy + (base_h - track_h) * 0.5f;
        float btn_h   = 22.0f * s;
        float btn_y   = sy + (base_h - btn_h) * 0.5f;
        char vbuf[48];
        int blocked = locked || ui_ctx_base_input_blocked(ctx);
        int hov_minus, hov_plus, hov_track, hov_val;
        int apply_new = 0;
        double new_d  = cur_d;
        double eff_step = step * (double)in->step_mult;
        float val_cap, vw_need;

        sm5_param_format_value(p, vbuf, sizeof(vbuf));
        vw_need = ui_font_measure_width(UI_FONT_SMALL, vbuf) + 16.0f * s;
        val_cap = ctrl_w * 0.40f;
        if (val_cap > 96.0f * s) val_cap = 96.0f * s;
        if (val_cap < 52.0f * s) val_cap = 52.0f * s;
        val_w = ui_clampf(vw_need, 64.0f * s, val_cap);
        if (val_w > val_cap) val_w = val_cap;
        if (btn_w * 2.0f + val_w + gap * 3.0f + 24.0f * s > ctrl_w) {
            btn_w = 18.0f * s;
            gap   = 4.0f * s;
            if (btn_w * 2.0f + val_w + gap * 3.0f + 16.0f * s > ctrl_w) {
                val_w = ctrl_w - (btn_w * 2.0f + gap * 3.0f + 16.0f * s);
                if (val_w < 32.0f * s) val_w = 32.0f * s;
            }
        }
        minus_x = ctrl_x;
        track_x = minus_x + btn_w + gap;
        track_w = ctrl_w - (btn_w * 2.0f + val_w + gap * 3.0f);
        if (track_w < 0.0f) track_w = 0.0f;
        plus_x  = track_x + track_w + gap;
        val_x   = plus_x + btn_w + gap;
        if (p->type == SM5_PARAM_INT && eff_step < 1.0)
            eff_step = 1.0;

        hov_minus = !blocked && in_viewport && ui_input_hit(in, minus_x, btn_y, btn_w, btn_h);
        hov_plus  = !blocked && in_viewport && ui_input_hit(in, plus_x,  btn_y, btn_w, btn_h);
        hov_track = !blocked && in_viewport && ui_input_hit(in, track_x - 4.0f * s, sy + 4.0f * s,
                                                            track_w + 8.0f * s, base_h - 8.0f * s);
        hov_val   = !blocked && in_viewport && ui_input_hit(in, val_x, btn_y, val_w, btn_h);

        /* Double-click value or track, or gamepad Confirm opens exact numeric editor */
        if (!blocked && ((hov_val && (in->mouse_pressed[UI_MOUSE_LEFT] || in->mouse_dblclk[UI_MOUSE_LEFT])) ||
                         (hov_track && in->mouse_dblclk[UI_MOUSE_LEFT]) ||
                         (focused && !ui_input_is_text_focus() && in->nav_confirm))) {
            open_num_edit_popup(ctx, wid, p, val_x, btn_y, val_w, btn_h);
        } else if (!blocked) {
            if (hov_minus && in->mouse_pressed[UI_MOUSE_LEFT]) {
                new_d = cur_d - eff_step;
                apply_new = 1;
            } else if (hov_plus && in->mouse_pressed[UI_MOUSE_LEFT]) {
                new_d = cur_d + eff_step;
                apply_new = 1;
            } else if (hov_track && in->mouse_pressed[UI_MOUSE_LEFT]) {
                ctx->slider_drag_wid = wid;
            } else if (focused && !ui_input_is_text_focus()) {
                if (in->nav_left)  { new_d = cur_d - eff_step; apply_new = 1; }
                if (in->nav_right) { new_d = cur_d + eff_step; apply_new = 1; }
            }

            if (ctx->slider_drag_wid == wid && track_w > 1.0f) {
                float t = ui_clampf((in->mouse_x - track_x) / track_w, 0.0f, 1.0f);
                new_d = (double)snap_to_step(min_v + (double)t * (max_v - min_v), min_v, max_v, step);
                apply_new = 1;
            }
        }

        if (apply_new) {
            if (new_d < min_v) new_d = min_v;
            if (new_d > max_v) new_d = max_v;
            if (p->type == SM5_PARAM_INT) {
                int iv = (int)(new_d >= 0.0 ? floor(new_d + 0.5) : ceil(new_d - 0.5));
                if (iv != (int)cur_d) {
                    if ((int)cur_d == 0 && iv != 0 && has_conflict && conflict_other) {
                        ctx->slider_drag_wid = UI_WID_NONE;
                        open_conflict_popup(ctx, wid, p, conflict_other, iv);
                    } else if (sm5_param_set_int(p, iv, 1)) {
                        notify_param_edited(ctx, p);
                        cur_d   = (double)iv;
                        changed = 1;
                    }
                }
            } else {
                float fv = (float)new_d;
                if (fabsf(fv - (float)cur_d) > 1e-6f && sm5_param_set_float(p, fv, 1)) {
                    notify_param_edited(ctx, p);
                    cur_d   = (double)fv;
                    changed = 1;
                }
            }
        }

        /* Draw '-' button */
        ui_gfx_round_rect(minus_x, btn_y, btn_w, btn_h, 4.0f * s,
                          hov_minus ? th->ctrl_hover_bg : th->ctrl_bg, 1.0f,
                          locked ? th->text_locked : (hov_minus ? th->accent : th->ctrl_border));
        ui_widget_draw_text_centered_clipped(UI_FONT_SMALL, minus_x, btn_y, btn_w, btn_h, 2.0f * s,
                                             locked ? th->text_locked : th->text_main, "-");

        /* Draw slider track + gradient fill + thumb */
        {
            float t = (float)ui_clampf((float)((cur_d - min_v) / (max_v - min_v)), 0.0f, 1.0f);
            float fw = track_w * t;
            ui_gfx_round_rect(track_x, track_y, track_w, track_h, track_h * 0.5f,
                              th->ctrl_bg, 1.0f,
                              locked ? th->text_locked : ((focused || ctx->slider_drag_wid == wid) ? th->accent : th->ctrl_border));
            if (fw > 2.0f) {
                if (locked) {
                    ui_gfx_round_rect(track_x, track_y, fw, track_h, track_h * 0.5f,
                                      th->text_locked, 0.0f, 0u);
                } else {
                    ui_gfx_round_rect_grad(track_x, track_y, fw, track_h, track_h * 0.5f,
                                           th->accent_bright, th->accent, 0.0f, 0u);
                }
            }
            ui_gfx_round_rect(track_x + fw - 5.0f * s, track_y - 4.0f * s,
                              10.0f * s, 15.0f * s, 5.0f * s,
                              locked ? th->text_locked : th->accent_bright, 1.0f, th->panel_bg);
        }

        /* Draw '+' button */
        ui_gfx_round_rect(plus_x, btn_y, btn_w, btn_h, 4.0f * s,
                          hov_plus ? th->ctrl_hover_bg : th->ctrl_bg, 1.0f,
                          locked ? th->text_locked : (hov_plus ? th->accent : th->ctrl_border));
        ui_widget_draw_text_centered_clipped(UI_FONT_SMALL, plus_x, btn_y, btn_w, btn_h, 2.0f * s,
                                             locked ? th->text_locked : th->text_main, "+");

        /* Draw numeric value readout box (click/dblclick to edit exact number) */
        if (changed)
            sm5_param_format_value(p, vbuf, sizeof(vbuf));
        ui_gfx_round_rect(val_x, btn_y, val_w, btn_h, 4.0f * s,
                          hov_val ? th->ctrl_hover_bg : th->ctrl_bg, 1.0f,
                          hov_val ? th->accent : th->ctrl_border);
        ui_widget_draw_text_left_clipped(UI_FONT_SMALL, val_x + 6.0f * s, btn_y,
                                         val_w - 12.0f * s, btn_h,
                                         locked ? th->text_locked : th->accent_bright, vbuf);
        break;
    }

    case SM5_PARAM_ENUM: {
        int cur_val = p->value_ptr ? *(const int *)p->value_ptr : 0;
        int cnt = p->enum_count;
        int cur;
        float bh = 24.0f * s;
        float by = sy + (base_h - bh) * 0.5f;
        int blocked = locked || ui_ctx_base_input_blocked(ctx);

        if (cnt <= 0) break;
        cur = sm5_param_enum_index(p, cur_val);

        if (enum_mode != 2 && cnt <= 3) {
            /* Segmented pill buttons (equal-width or proportional-width, guaranteed zero bleed) */
            float seg_x[3], seg_w[3];
            float sx_cur = ctrl_x;
            float slack = ctrl_w - enum_prop_need;
            float extra = (slack > 0.0f) ? (slack / (float)cnt) : 0.0f;
            int i;

            for (i = 0; i < cnt; i++) {
                seg_x[i] = sx_cur;
                if (i == cnt - 1) {
                    seg_w[i] = (ctrl_x + ctrl_w) - sx_cur;
                } else if (enum_mode == 0) {
                    seg_w[i] = ctrl_w / (float)cnt;
                } else {
                    seg_w[i] = enum_opt_w[i] + 18.0f * s + extra;
                }
                if (seg_w[i] < 0.0f) seg_w[i] = 0.0f;
                sx_cur += seg_w[i];
            }

            if (!blocked && focused && !ui_input_is_text_focus()) {
                int next = cur;
                if (in->nav_left)  next = (cur + cnt - 1) % cnt;
                if (in->nav_right || in->nav_confirm) next = (cur + 1) % cnt;
                if (next != cur) {
                    int next_val = sm5_param_enum_value(p, next);
                    if (cur_val == 0 && next_val != 0 && has_conflict && conflict_other) {
                        open_conflict_popup(ctx, wid, p, conflict_other, next_val);
                    } else if (sm5_param_set_int(p, next_val, 1)) {
                        notify_param_edited(ctx, p);
                        cur     = next;
                        cur_val = next_val;
                        changed = 1;
                    }
                }
            }
            ui_gfx_round_rect(ctrl_x, by, ctrl_w, bh, 6.0f * s, th->ctrl_bg, 1.0f,
                              locked ? th->text_locked : (focused ? th->accent : th->ctrl_border));
            for (i = 0; i < cnt; i++) {
                float sx_i = seg_x[i];
                float sw_i = seg_w[i];
                const char *elbl = ui_i18n_param_enum(p, i);
                int hov = !blocked && in_viewport && ui_input_hit(in, sx_i, by, sw_i, bh);

                if (hov && in->mouse_pressed[UI_MOUSE_LEFT] && i != cur) {
                    int next_val = sm5_param_enum_value(p, i);
                    if (cur_val == 0 && next_val != 0 && has_conflict && conflict_other) {
                        open_conflict_popup(ctx, wid, p, conflict_other, next_val);
                    } else if (sm5_param_set_int(p, next_val, 1)) {
                        notify_param_edited(ctx, p);
                        cur     = i;
                        cur_val = next_val;
                        changed = 1;
                    }
                }
                if (i == cur) {
                    if (locked) {
                        ui_gfx_round_rect(sx_i + 1.0f, by + 1.0f, sw_i - 2.0f, bh - 2.0f,
                                          5.0f * s, th->text_locked, 0.0f, 0u);
                    } else {
                        ui_gfx_round_rect_grad(sx_i + 1.0f, by + 1.0f, sw_i - 2.0f, bh - 2.0f,
                                               5.0f * s, th->accent_bright, th->accent, 0.0f, 0u);
                    }
                } else if (hov) {
                    ui_gfx_round_rect(sx_i + 1.0f, by + 1.0f, sw_i - 2.0f, bh - 2.0f,
                                      5.0f * s, th->ctrl_hover_bg, 0.0f, 0u);
                }
                ui_widget_draw_text_centered_clipped(UI_FONT_SMALL, sx_i, by, sw_i, bh, 5.0f * s,
                                                     (i == cur) ? th->accent_text
                                                                : (locked ? th->text_locked : th->text_main),
                                                     elbl);
            }
        } else {
            /* > 3 options or segmented pills too wide: < Current > carousel + dropdown popup */
            float arr_w = 24.0f * s;
            float mid_x, mid_w;
            int hov_l, hov_r, hov_m;
            const char *elbl;

            if (arr_w > ctrl_w * 0.25f) arr_w = ctrl_w * 0.25f;
            mid_x = ctrl_x + arr_w + 2.0f * s;
            mid_w = ctrl_w - arr_w * 2.0f - 4.0f * s;
            if (mid_w < 0.0f) mid_w = 0.0f;

            hov_l = !blocked && in_viewport && ui_input_hit(in, ctrl_x, by, arr_w, bh);
            hov_r = !blocked && in_viewport && ui_input_hit(in, ctrl_x + ctrl_w - arr_w, by, arr_w, bh);
            hov_m = !blocked && in_viewport && ui_input_hit(in, mid_x, by, mid_w, bh);

            if (!blocked) {
                int next = cur;
                if ((hov_l && in->mouse_pressed[UI_MOUSE_LEFT]) ||
                    (focused && !ui_input_is_text_focus() && in->nav_left)) {
                    next = (cur + cnt - 1) % cnt;
                } else if ((hov_r && in->mouse_pressed[UI_MOUSE_LEFT]) ||
                           (focused && !ui_input_is_text_focus() && in->nav_right)) {
                    next = (cur + 1) % cnt;
                } else if ((hov_m && in->mouse_pressed[UI_MOUSE_LEFT]) ||
                           (focused && !ui_input_is_text_focus() && in->nav_confirm)) {
                    open_enum_dropdown(ctx, wid, p, ctrl_x, by, ctrl_w, bh);
                }
                if (next != cur) {
                    int next_val = sm5_param_enum_value(p, next);
                    if (cur_val == 0 && next_val != 0 && has_conflict && conflict_other) {
                        open_conflict_popup(ctx, wid, p, conflict_other, next_val);
                    } else if (sm5_param_set_int(p, next_val, 1)) {
                        notify_param_edited(ctx, p);
                        cur     = next;
                        cur_val = next_val;
                        changed = 1;
                    }
                }
            }

            ui_gfx_round_rect(ctrl_x, by, arr_w, bh, 5.0f * s,
                              hov_l ? th->ctrl_hover_bg : th->ctrl_bg, 1.0f,
                              locked ? th->text_locked : (hov_l ? th->accent : th->ctrl_border));
            ui_widget_draw_text_centered_clipped(UI_FONT_SMALL, ctrl_x, by, arr_w, bh, 2.0f * s,
                                                 locked ? th->text_locked : th->text_main, "<");

            ui_gfx_round_rect(mid_x, by, mid_w, bh, 5.0f * s,
                              hov_m ? th->ctrl_hover_bg : th->ctrl_bg, 1.0f,
                              locked ? th->text_locked : ((hov_m || focused) ? th->accent : th->ctrl_border));
            elbl = ui_i18n_param_enum(p, cur);
            ui_widget_draw_text_centered_clipped(UI_FONT_SMALL, mid_x, by, mid_w, bh, 6.0f * s,
                                                 locked ? th->text_locked : th->accent_bright, elbl);

            ui_gfx_round_rect(ctrl_x + ctrl_w - arr_w, by, arr_w, bh, 5.0f * s,
                              hov_r ? th->ctrl_hover_bg : th->ctrl_bg, 1.0f,
                              locked ? th->text_locked : (hov_r ? th->accent : th->ctrl_border));
            ui_widget_draw_text_centered_clipped(UI_FONT_SMALL, ctrl_x + ctrl_w - arr_w, by, arr_w, bh, 2.0f * s,
                                                 locked ? th->text_locked : th->text_main, ">");
        }
        break;
    }

    case SM5_PARAM_COLOR3: {
        float rgb[3] = { 1.0f, 1.0f, 1.0f };
        uint8_t cr, cg, cb;
        float bh = 24.0f * s;
        float by = sy + (base_h - bh) * 0.5f;
        int expanded = (ctx->color_expanded_wid == wid);
        int blocked = locked || ui_ctx_base_input_blocked(ctx);
        int hov = !blocked && in_viewport && ui_input_hit(in, ctrl_x, by, ctrl_w, bh);
        char cbuf[64];

        if (p->value_ptr) {
            const float *src = (const float *)p->value_ptr;
            rgb[0] = src[0]; rgb[1] = src[1]; rgb[2] = src[2];
        }
        cr = (uint8_t)(ui_clampf(rgb[0], 0.0f, 1.0f) * 255.0f + 0.5f);
        cg = (uint8_t)(ui_clampf(rgb[1], 0.0f, 1.0f) * 255.0f + 0.5f);
        cb = (uint8_t)(ui_clampf(rgb[2], 0.0f, 1.0f) * 255.0f + 0.5f);

        if (!blocked) {
            if (hov && in->mouse_pressed[UI_MOUSE_LEFT]) {
                ctx->color_expanded_wid = expanded ? UI_WID_NONE : wid;
                ctx->color_focus_ch     = 0;
                expanded = !expanded;
            } else if (focused && !ui_input_is_text_focus() && in->nav_confirm) {
                if (!expanded) {
                    ctx->color_expanded_wid = wid;
                    ctx->color_focus_ch     = 0;
                    expanded = 1;
                } else if (ctx->color_focus_ch < 2) {
                    ctx->color_focus_ch++;
                } else {
                    ctx->color_expanded_wid = UI_WID_NONE;
                    ctx->color_focus_ch     = 0;
                    expanded = 0;
                }
            }
        }

        ui_gfx_round_rect(ctrl_x, by, ctrl_w, bh, 5.0f * s,
                          hov ? th->ctrl_hover_bg : th->ctrl_bg, 1.0f,
                          locked ? th->text_locked : ((hov || focused || expanded) ? th->accent : th->ctrl_border));
        /* Live RGB color swatch */
        ui_gfx_round_rect(ctrl_x + 4.0f * s, by + 3.0f * s, 32.0f * s, bh - 6.0f * s,
                          4.0f * s, UI_RGB(cr, cg, cb), 1.0f, th->panel_border);
        _snprintf(cbuf, sizeof(cbuf), "#%02X%02X%02X  (%.2f, %.2f, %.2f)",
                  cr, cg, cb, (double)rgb[0], (double)rgb[1], (double)rgb[2]);
        cbuf[sizeof(cbuf) - 1] = '\0';
        ui_widget_draw_text_left_clipped(UI_FONT_SMALL, ctrl_x + 42.0f * s, by,
                                         ctrl_w - 62.0f * s, bh,
                                         locked ? th->text_locked : th->text_main, cbuf);
        ui_widget_draw_text_centered_clipped(UI_FONT_SMALL, ctrl_x + ctrl_w - 18.0f * s, by,
                                             16.0f * s, bh, 1.0f * s, th->accent,
                                             expanded ? "v" : ">");

        /* Expanded inline R/G/B 3-channel sliders (+84*s) */
        if (expanded && extra_h > 1.0f) {
            static const char *k_ch_lbl[3] = { "R", "G", "B" };
            static const uint32_t k_ch_col[3] = {
                UI_RGB(232, 88, 84), UI_RGB(78, 198, 122), UI_RGB(86, 158, 240)
            };
            float min_c = (p->max_val > p->min_val) ? (float)p->min_val : 0.0f;
            float max_c = (p->max_val > p->min_val) ? (float)p->max_val : 1.0f;
            int ch;

            /* Keyboard / Gamepad Left/Right adjusts active RGB channel */
            if (!blocked && focused && !ui_input_is_text_focus() &&
                (in->nav_left || in->nav_right)) {
                int fch = ctx->color_focus_ch;
                float step_c = (p->step > 0.0) ? (float)p->step : 0.05f;
                float nv;
                if (fch < 0 || fch > 2) fch = 0;
                nv = rgb[fch] + (in->nav_right ? 1.0f : -1.0f) * step_c * in->step_mult;
                nv = ui_clampf(nv, min_c, max_c);
                if (fabsf(nv - rgb[fch]) > 0.0005f) {
                    rgb[fch] = nv;
                    if (sm5_param_set_color3(p, rgb, 1)) {
                        notify_param_edited(ctx, p);
                        changed = 1;
                    }
                }
            }

            for (ch = 0; ch < 3; ch++) {
                float chy = sy + base_h + 4.0f * s + (float)ch * 26.0f * s;
                float tx  = ctrl_x + 22.0f * s;
                float tw  = ctrl_w - 78.0f * s;
                float ty  = chy + 9.0f * s;
                float thk = 6.0f * s;
                float t   = ui_clampf((rgb[ch] - min_c) / (max_c - min_c), 0.0f, 1.0f);
                int ch_foc = (focused && ctx->color_focus_ch == ch);
                int hov_c;
                float rv_x, rv_w;

                if (tw < 20.0f * s) tw = 20.0f * s;
                hov_c = !blocked && in_viewport &&
                        ui_input_hit(in, tx - 4.0f * s, chy, tw + 8.0f * s, 24.0f * s);

                if (hov_c && in->mouse_pressed[UI_MOUSE_LEFT]) {
                    ctx->slider_drag_wid = wid;
                    ctx->color_drag_ch   = ch;
                    ctx->color_focus_ch  = ch;
                }
                if (ctx->slider_drag_wid == wid && ctx->color_drag_ch == ch && tw > 1.0f) {
                    float nt = ui_clampf((in->mouse_x - tx) / tw, 0.0f, 1.0f);
                    float nv = min_c + nt * (max_c - min_c);
                    if (fabsf(nv - rgb[ch]) > 0.001f) {
                        rgb[ch] = nv;
                        if (sm5_param_set_color3(p, rgb, 1)) {
                            notify_param_edited(ctx, p);
                            changed = 1;
                        }
                    }
                    t = nt;
                }

                ui_widget_draw_text_left_clipped(UI_FONT_SMALL, ctrl_x + 4.0f * s, chy,
                                                 16.0f * s, 24.0f * s,
                                                 ch_foc ? th->accent_bright : k_ch_col[ch], k_ch_lbl[ch]);
                ui_gfx_round_rect(tx, ty, tw, thk, thk * 0.5f, th->ctrl_bg, 1.0f,
                                  ch_foc ? th->accent_bright : th->ctrl_border);
                if (tw * t > 2.0f) {
                    ui_gfx_round_rect(tx, ty, tw * t, thk, thk * 0.5f, k_ch_col[ch], 0.0f, 0u);
                }
                ui_gfx_round_rect(tx + tw * t - 4.5f * s, ty - 3.5f * s,
                                  9.0f * s, 13.0f * s, 4.5f * s, k_ch_col[ch], 1.0f, th->panel_bg);
                _snprintf(cbuf, sizeof(cbuf), "%.2f", (double)rgb[ch]);
                cbuf[sizeof(cbuf) - 1] = '\0';
                rv_x = tx + tw + 8.0f * s;
                rv_w = (ctrl_x + ctrl_w) - rv_x - 2.0f * s;
                ui_widget_draw_text_left_clipped(UI_FONT_SMALL, rv_x, chy, rv_w, 24.0f * s,
                                                 th->text_sub, cbuf);
            }
        }
        break;
    }

    case SM5_PARAM_STRING: {
        float bh = 26.0f * s;
        float by = sy + (base_h - bh) * 0.5f;
        int editing = (ctx->text_edit_wid == wid);
        int blocked = locked || (ctx->popup_kind != UI_POPUP_NONE) ||
                      (ctx->popup_consumed_input != 0) ||
                      (ctx->text_edit_wid != UI_WID_NONE && ctx->text_edit_wid != wid) ||
                      ui_input_is_hotkey_capturing();
        int hov = !blocked && in_viewport && ui_input_hit(in, ctrl_x, by, ctrl_w, bh);
        const char *cur_str = (p->value_ptr) ? (const char *)p->value_ptr : "";
        char disp[280];
        float inner_x = ctrl_x + 8.0f * s;
        float inner_w = ctrl_w - 16.0f * s;
        uint32_t fg;

        if (editing)
            ctx->text_edit_seen_this_frame = 1;

        if (!blocked) {
            if (in->mouse_pressed[UI_MOUSE_LEFT]) {
                if (hov && !editing) {
                    ctx->text_edit_wid   = wid;
                    ctx->text_edit_param = p;
                    ctx->text_edit_seen_this_frame = 1;
                    strncpy(ctx->text_edit_buf, cur_str, sizeof(ctx->text_edit_buf) - 1);
                    ctx->text_edit_buf[sizeof(ctx->text_edit_buf) - 1] = '\0';
                    ui_input_set_text_focus(1);
                    editing = 1;
                } else if (!hov && editing) {
                    sm5_param_set_string(p, ctx->text_edit_buf, 1);
                    notify_param_edited(ctx, p);
                    ui_input_set_text_focus(0);
                    ctx->text_edit_wid   = UI_WID_NONE;
                    ctx->text_edit_param = NULL;
                    ctx->popup_consumed_input = 1;
                    editing = 0;
                    changed = 1;
                }
            } else if (focused && !editing && !ui_input_is_text_focus() && in->nav_confirm) {
                ctx->text_edit_wid   = wid;
                ctx->text_edit_param = p;
                ctx->text_edit_seen_this_frame = 1;
                strncpy(ctx->text_edit_buf, cur_str, sizeof(ctx->text_edit_buf) - 1);
                ctx->text_edit_buf[sizeof(ctx->text_edit_buf) - 1] = '\0';
                ui_input_set_text_focus(1);
                editing = 1;
            }
        }

        ui_gfx_round_rect(ctrl_x, by, ctrl_w, bh, 5.0f * s,
                          editing ? th->ctrl_focus_bg : (hov ? th->ctrl_hover_bg : th->ctrl_bg),
                          1.0f,
                          editing ? th->accent_bright : (locked ? th->text_locked : (hov || focused ? th->accent : th->ctrl_border)));
        if (editing) {
            _snprintf(disp, sizeof(disp), "%s%s", ctx->text_edit_buf,
                      (ctx->caret_blink < 0.5f) ? "|" : "");
        } else {
            _snprintf(disp, sizeof(disp), "%s", cur_str[0] ? cur_str : ui_i18n_ui("common.empty", "(empty)"));
        }
        disp[sizeof(disp) - 1] = '\0';
        fg = locked ? th->text_locked : (cur_str[0] || editing ? th->text_main : th->text_dim);
        if (editing && inner_w > 0.0f) {
            float dw = ui_font_measure_width(UI_FONT_SMALL, disp);
            if (dw > inner_w) {
                float ty = by + (bh - ui_font_line_height(UI_FONT_SMALL)) * 0.5f;
                ui_gfx_push_clip(inner_x, by, inner_w, bh);
                ui_font_draw(UI_FONT_SMALL, inner_x + inner_w - dw, ty, fg, disp);
                ui_gfx_pop_clip();
            } else {
                ui_widget_draw_text_left_clipped(UI_FONT_SMALL, inner_x, by, inner_w, bh, fg, disp);
            }
        } else {
            ui_widget_draw_text_left_clipped(UI_FONT_SMALL, inner_x, by, inner_w, bh, fg, disp);
        }
        break;
    }

    case SM5_PARAM_HOTKEY: {
        uint32_t cur_hk = p->value_ptr ? *(const uint32_t *)p->value_ptr : 0u;
        float bh = 26.0f * s;
        float by = sy + (base_h - bh) * 0.5f;
        int capturing = (ctx->hk_owner_wid == wid && ui_input_is_hotkey_capturing());
        int blocked = locked || (ctx->popup_kind != UI_POPUP_NONE) ||
                      (ctx->popup_consumed_input != 0) || (ctx->text_edit_wid != UI_WID_NONE);
        int hov = !blocked && in_viewport && ui_input_hit(in, ctrl_x, by, ctrl_w, bh);
        char hk_buf[96];

        if (!blocked) {
            if (in->mouse_pressed[UI_MOUSE_LEFT]) {
                if (hov && !capturing && !ui_input_is_hotkey_capturing()) {
                    ctx->hk_owner_wid = wid;
                    ctx->hk_param     = p;
                    ui_input_begin_hotkey_capture(wid, cur_hk);
                    capturing = 1;
                } else if (!hov && capturing) {
                    ui_input_cancel_hotkey_capture();
                    ctx->hk_owner_wid = UI_WID_NONE;
                    ctx->hk_param     = NULL;
                    ctx->popup_consumed_input = 1;
                    capturing = 0;
                }
            } else if (focused && !capturing && !ui_input_is_hotkey_capturing() &&
                       !ui_input_is_text_focus() && in->nav_confirm) {
                ctx->hk_owner_wid = wid;
                ctx->hk_param     = p;
                ui_input_begin_hotkey_capture(wid, cur_hk);
                capturing = 1;
            }
        }

        ui_gfx_round_rect(ctrl_x, by, ctrl_w, bh, 5.0f * s,
                          capturing ? th->ctrl_focus_bg : (hov ? th->ctrl_hover_bg : th->ctrl_bg),
                          1.0f,
                          capturing ? th->badge_stage : (locked ? th->text_locked : (hov || focused ? th->accent : th->ctrl_border)));
        if (capturing) {
            uint32_t pm = ui_input_hotkey_capture_preview_mods();
            _snprintf(hk_buf, sizeof(hk_buf), "%s %s%s%s",
                      ui_i18n_ui("hk.press_key", "Press key..."),
                      (pm & WIN_MOD_CTRL)  ? "Ctrl+"  : "",
                      (pm & WIN_MOD_ALT)   ? "Alt+"   : "",
                      (pm & WIN_MOD_SHIFT) ? "Shift+" : "");
            hk_buf[sizeof(hk_buf) - 1] = '\0';
            ui_widget_draw_text_left_clipped(UI_FONT_SMALL, ctrl_x + 8.0f * s, by,
                                             ctrl_w - 16.0f * s, bh, th->badge_stage, hk_buf);
        } else {
            ui_input_format_hotkey(cur_hk, hk_buf, sizeof(hk_buf));
            ui_widget_draw_text_left_clipped(UI_FONT_SMALL, ctrl_x + 8.0f * s, by,
                                             ctrl_w - 16.0f * s, bh,
                                             locked ? th->text_locked : th->accent_bright, hk_buf);
        }
        break;
    }

    case SM5_PARAM_ACTION: {
        float bh = 26.0f * s;
        float by = sy + (base_h - bh) * 0.5f;
        const char *blbl = ui_i18n_ui("common.execute", "Run Action");
        if (ui_widget_button(ctx, wid, ctrl_x, by, ctrl_w, bh, blbl, 1, locked, focused)) {
            if (p->on_change) {
                char msg[160];
                p->on_change(p);
                _snprintf(msg, sizeof(msg), "%s: %s",
                          ui_i18n_param_label(p), ui_i18n_ui("common.done", "Done"));
                msg[sizeof(msg) - 1] = '\0';
                ui_overlay_toast(msg, 2.0f);
                changed = 1;
            }
        }
        break;
    }

    case SM5_PARAM_TABLE: {
        float bh = 26.0f * s;
        float by = sy + (base_h - bh) * 0.5f;
        const char *blbl = ui_i18n_ui("table.open_btn", "Open 35-Stage Table...");
        if (ui_widget_button(ctx, wid, ctrl_x, by, ctrl_w, bh, blbl, 1, locked, focused)) {
            if (p->value_ptr)
                ui_table_open(ctx, wid, (gfx_stage_table_view_t *)p->value_ptr);
        }
        break;
    }

    default:
        break;
    }

    /* Queue deferred tooltip when hovered or gamepad-focused */
    if ((hov_row || (focused && in->active_mode == UI_INPUT_MODE_PAD)) &&
        !ui_ctx_base_input_blocked(ctx)) {
        char extra[160];
        uint32_t ecol = th->text_sub;
        extra[0] = '\0';
        if (locked && p->depends_on) {
            _snprintf(extra, sizeof(extra), "%s: %s",
                      ui_i18n_ui("tip.requires", "Requires"), p->depends_on);
            ecol = th->badge_stage;
        } else if (has_conflict && conflict_other) {
            _snprintf(extra, sizeof(extra), "%s: %s.%s",
                      ui_i18n_ui("tip.conflicts", "Conflicts with"),
                      conflict_other->section, conflict_other->key);
            ecol = th->badge_conflict;
        } else if (is_env && p->env_alias) {
            _snprintf(extra, sizeof(extra), "%s: %s",
                      ui_i18n_ui("tip.env_override", "Overridden by env"), p->env_alias);
            ecol = th->badge_env;
        }
        if (is_exp) {
            const char *ew = ui_i18n_ui("tip.experimental",
                                        "Experimental: incomplete or may reduce performance.");
            if (extra[0]) {
                size_t elen = strlen(extra);
                if (elen + 4u < sizeof(extra)) {
                    _snprintf(extra + elen, sizeof(extra) - elen, " | %s", ew);
                }
            } else {
                _snprintf(extra, sizeof(extra), "%s", ew);
                ecol = th->badge_stage;
            }
        }
        extra[sizeof(extra) - 1] = '\0';
        request_tooltip(ctx, x, sy, w, base_h,
                        ui_i18n_param_label(p), ui_i18n_param_tip(p),
                        extra[0] ? extra : NULL, ecol);
    }

    return changed;
}

/* ============================================================================
 * 6. Deferred Popups & Edge-Clamped Tooltip Renderer (UI_LAYER_POPUP)
 * ============================================================================ */
static void render_enum_dropdown_popup(ui_ctx_t *ctx)
{
    const sm5_param_t *p = ctx->dd_param;
    const ui_theme_t *th = ctx->theme;
    const ui_input_frame_t *in = ctx->in;
    float s = ctx->scale;
    float item_h = 30.0f * s;
    float pw, ph, px, py, max_h;
    int cnt, i, ignore_in, mouse_moved;

    if (!p || p->enum_count <= 0) {
        ui_ctx_close_popup(ctx);
        return;
    }

    ignore_in   = (ctx->popup_just_opened != 0);
    mouse_moved = (in->mouse_dx != 0.0f || in->mouse_dy != 0.0f);

    cnt   = p->enum_count;
    pw    = ctx->popup_anchor_w;
    if (pw < 180.0f * s) pw = 180.0f * s;
    for (i = 0; i < cnt; i++) {
        float ow = ui_font_measure_width(UI_FONT_SMALL, ui_i18n_param_enum(p, i)) + 28.0f * s;
        if (ow > pw) pw = ow;
    }
    if (pw > (float)ctx->bb_w - 24.0f * s)
        pw = (float)ctx->bb_w - 24.0f * s;
    if (pw < 80.0f * s) pw = 80.0f * s;
    max_h = 260.0f * s;
    ph    = (float)cnt * item_h + 8.0f * s;
    if (ph > max_h) ph = max_h;

    px = ctx->popup_anchor_x;
    py = ctx->popup_anchor_y + ctx->popup_anchor_h + 4.0f * s;
    if (py + ph > (float)ctx->bb_h - 12.0f * s)
        py = ctx->popup_anchor_y - ph - 4.0f * s;
    if (px + pw > (float)ctx->bb_w - 12.0f * s)
        px = (float)ctx->bb_w - pw - 12.0f * s;
    if (px < 12.0f * s) px = 12.0f * s;
    if (py < 12.0f * s) py = 12.0f * s;

    /* Dismiss on Esc/B or outside click */
    if (!ignore_in &&
        (in->nav_cancel ||
         (in->mouse_pressed[UI_MOUSE_LEFT] && !ui_input_hit(in, px, py, pw, ph)))) {
        ui_ctx_close_popup(ctx);
        return;
    }

    /* Keyboard/Gamepad navigation */
    if (!ignore_in) {
        if (in->nav_up)   ctx->dd_sel_idx = (ctx->dd_sel_idx + cnt - 1) % cnt;
        if (in->nav_down) ctx->dd_sel_idx = (ctx->dd_sel_idx + 1) % cnt;
        if (in->nav_up || in->nav_down) {
            float vis_h = ph - 8.0f * s;
            float item_top = (float)ctx->dd_sel_idx * item_h;
            float item_bot = item_top + item_h;
            if (item_top < ctx->dd_scroll_y)
                ctx->dd_scroll_y = item_top;
            else if (item_bot > ctx->dd_scroll_y + vis_h)
                ctx->dd_scroll_y = item_bot - vis_h;
        }
        if (in->wheel_y != 0.0f && ui_input_hit(in, px, py, pw, ph))
            ctx->dd_scroll_y -= in->wheel_y * item_h * 2.0f;
    }

    {
        float max_sc = (float)cnt * item_h - (ph - 8.0f * s);
        if (max_sc < 0.0f) max_sc = 0.0f;
        ctx->dd_scroll_y = ui_clampf(ctx->dd_scroll_y, 0.0f, max_sc);
    }

    if (!ignore_in && in->nav_confirm) {
        int cur_val = p->value_ptr ? *(const int *)p->value_ptr : 0;
        int sel = ctx->dd_sel_idx;
        int sel_val = sm5_param_enum_value(p, sel);
        const sm5_param_t *other = NULL;
        if (cur_val == 0 && sel_val != 0 && sm5_param_is_conflicting(p, &other) && other) {
            uint32_t own = ctx->popup_owner_wid;
            ui_ctx_close_popup(ctx);
            open_conflict_popup(ctx, own, p, other, sel_val);
            return;
        }
        if (sm5_param_set_int(p, sel_val, 1))
            notify_param_edited(ctx, p);
        ui_ctx_close_popup(ctx);
        return;
    }

    ui_gfx_set_layer(UI_LAYER_POPUP);
    ui_gfx_set_global_alpha(ctx->global_alpha);
    ui_gfx_shadow(px, py, pw, ph, 7.0f * s, 14.0f * s, th->shadow);
    ui_gfx_round_rect(px, py, pw, ph, 7.0f * s, th->popup_bg, 1.0f, th->popup_border);

    ui_gfx_push_clip(px + 2.0f, py + 4.0f * s, pw - 4.0f, ph - 8.0f * s);
    for (i = 0; i < cnt; i++) {
        float iy = py + 4.0f * s + (float)i * item_h - ctx->dd_scroll_y;
        int cur_val = p->value_ptr ? *(const int *)p->value_ptr : 0;
        int cur = sm5_param_enum_index(p, cur_val);
        int hov;
        if (iy + item_h < py || iy > py + ph) continue;

        hov = !ignore_in &&
              ui_input_hit(in, px + 4.0f * s, iy, pw - 8.0f * s, item_h) &&
              ui_input_hit(in, px, py, pw, ph);
        if (hov && mouse_moved)
            ctx->dd_sel_idx = i;

        if (i == ctx->dd_sel_idx || i == cur) {
            ui_gfx_round_rect(px + 4.0f * s, iy + 1.0f, pw - 8.0f * s, item_h - 2.0f,
                              5.0f * s,
                              (i == ctx->dd_sel_idx) ? th->row_focus_bg : th->row_hover_bg,
                              (i == cur) ? 1.0f : 0.0f, th->accent);
        }
        ui_widget_draw_text_left_clipped(UI_FONT_SMALL, px + 12.0f * s, iy,
                                         pw - 24.0f * s, item_h,
                                         (i == cur || i == ctx->dd_sel_idx) ? th->accent_bright : th->text_main,
                                         ui_i18n_param_enum(p, i));

        if (hov && in->mouse_pressed[UI_MOUSE_LEFT]) {
            const sm5_param_t *other = NULL;
            int sel_val = sm5_param_enum_value(p, i);
            if (cur_val == 0 && sel_val != 0 && sm5_param_is_conflicting(p, &other) && other) {
                uint32_t own = ctx->popup_owner_wid;
                ui_ctx_close_popup(ctx);
                open_conflict_popup(ctx, own, p, other, sel_val);
                break;
            }
            if (sm5_param_set_int(p, sel_val, 1))
                notify_param_edited(ctx, p);
            ui_ctx_close_popup(ctx);
            break;
        }
    }
    ui_gfx_pop_clip();
}

static void render_num_edit_popup(ui_ctx_t *ctx)
{
    const sm5_param_t *p = ctx->num_param;
    const ui_theme_t *th = ctx->theme;
    const ui_input_frame_t *in = ctx->in;
    float s = ctx->scale;
    const char *title;
    float pw, ph, px, py, max_pw, tw_title, tw_range;
    int ignore_in;
    char disp[96], range_buf[96];

    if (!p) {
        ui_ctx_close_popup(ctx);
        return;
    }

    ignore_in = (ctx->popup_just_opened != 0);
    title = ui_i18n_param_label(p);
    _snprintf(range_buf, sizeof(range_buf), "Range: [%.7g .. %.7g]   Enter=OK   Esc=Cancel",
              p->min_val, p->max_val);
    range_buf[sizeof(range_buf) - 1] = '\0';

    tw_title = ui_font_measure_width(UI_FONT_SUBTITLE, title) + 32.0f * s;
    tw_range = ui_font_measure_width(UI_FONT_SMALL, range_buf) + 32.0f * s;
    pw = 320.0f * s;
    if (tw_title > pw) pw = tw_title;
    if (tw_range > pw) pw = tw_range;
    max_pw = (float)ctx->bb_w - 24.0f * s;
    if (max_pw < 180.0f * s) max_pw = 180.0f * s;
    if (pw > max_pw) pw = max_pw;

    ph = 112.0f * s;
    px = floorf(((float)ctx->bb_w - pw) * 0.5f);
    py = floorf(((float)ctx->bb_h - ph) * 0.5f);

    if (!ignore_in) {
        uint32_t tf;
        if (in->mouse_pressed[UI_MOUSE_LEFT] && !ui_input_hit(in, px, py, pw, ph)) {
            ui_ctx_close_popup(ctx);
            return;
        }

        tf = ui_input_edit_text_ex(in, ctx->num_buf, sizeof(ctx->num_buf),
                                   &ctx->num_select_all);
        if (tf & UI_TEXT_SUBMITTED) {
            if (p->type == SM5_PARAM_INT && p->value_ptr) {
                int cur = *(const int *)p->value_ptr;
                int iv  = (int)strtol(ctx->num_buf, NULL, 0);
                const sm5_param_t *other = NULL;
                if (cur == 0 && iv != 0 && sm5_param_is_conflicting(p, &other) && other) {
                    uint32_t own = ctx->popup_owner_wid;
                    ui_ctx_close_popup(ctx);
                    open_conflict_popup(ctx, own, p, other, iv);
                    return;
                }
            }
            if (sm5_param_set_from_string(p, ctx->num_buf, 1))
                notify_param_edited(ctx, p);
            ui_ctx_close_popup(ctx);
            return;
        }
        if (tf & UI_TEXT_CANCELLED) {
            ui_ctx_close_popup(ctx);
            return;
        }
    }

    ui_gfx_set_layer(UI_LAYER_POPUP);
    ui_gfx_set_global_alpha(ctx->global_alpha);
    ui_gfx_rect(0.0f, 0.0f, (float)ctx->bb_w, (float)ctx->bb_h,
                ui_color_mul_alpha(th->scrim, 0.70f));
    ui_gfx_shadow(px, py, pw, ph, 8.0f * s, 18.0f * s, th->shadow);
    ui_gfx_round_rect(px, py, pw, ph, 8.0f * s, th->popup_bg, 1.0f, th->popup_border);

    ui_widget_draw_text_left_clipped(UI_FONT_SUBTITLE, px + 14.0f * s, py + 8.0f * s,
                                     pw - 28.0f * s, 28.0f * s, th->accent_bright, title);

    {
        float box_x = px + 14.0f * s;
        float box_y = py + 42.0f * s;
        float box_w = pw - 28.0f * s;
        float box_h = 30.0f * s;
        float txt_x = box_x + 8.0f * s;
        float inner_w = box_w - 16.0f * s;
        float lh = ui_font_line_height(UI_FONT_BODY);
        float txt_y = box_y + (box_h - lh) * 0.5f;

        ui_gfx_round_rect(box_x, box_y, box_w, box_h,
                          5.0f * s, th->ctrl_focus_bg, 1.0f, th->accent_bright);
        if (ctx->num_select_all && ctx->num_buf[0] && inner_w > 0.0f) {
            float sel_w = ui_font_measure_width(UI_FONT_BODY, ctx->num_buf);
            float draw_w = (sel_w > inner_w) ? inner_w : sel_w;
            float hl_x = txt_x - 2.0f * s;
            float hl_w = draw_w + 4.0f * s;
            if (hl_x < box_x + 3.0f * s) hl_x = box_x + 3.0f * s;
            if (hl_x + hl_w > box_x + box_w - 3.0f * s)
                hl_w = (box_x + box_w - 3.0f * s) - hl_x;
            ui_gfx_round_rect(hl_x, txt_y - 2.0f * s, hl_w, lh + 4.0f * s,
                              3.0f * s, ui_color_with_alpha(th->accent, 110u), 0.0f, 0u);
            ui_widget_draw_text_left_clipped(UI_FONT_BODY, txt_x, box_y,
                                             inner_w, box_h, th->text_main, ctx->num_buf);
        } else {
            _snprintf(disp, sizeof(disp), "%s%s", ctx->num_buf,
                      (ctx->caret_blink < 0.5f) ? "|" : "");
            disp[sizeof(disp) - 1] = '\0';
            if (inner_w > 0.0f && ui_font_measure_width(UI_FONT_BODY, disp) > inner_w) {
                float dw = ui_font_measure_width(UI_FONT_BODY, disp);
                ui_gfx_push_clip(txt_x, box_y, inner_w, box_h);
                ui_font_draw(UI_FONT_BODY, txt_x + inner_w - dw, txt_y, th->text_main, disp);
                ui_gfx_pop_clip();
            } else {
                ui_widget_draw_text_left_clipped(UI_FONT_BODY, txt_x, box_y,
                                                 inner_w, box_h, th->text_main, disp);
            }
        }
    }

    ui_widget_draw_text_left_clipped(UI_FONT_SMALL, px + 14.0f * s, py + 78.0f * s,
                                     pw - 28.0f * s, 26.0f * s, th->text_sub, range_buf);
}

static void render_conflict_popup(ui_ctx_t *ctx)
{
    const sm5_param_t *target = ctx->conflict_target;
    const sm5_param_t *other  = ctx->conflict_other;
    const ui_theme_t *th = ctx->theme;
    const ui_input_frame_t *in = ctx->in;
    float s = ctx->scale;
    const char *title_lbl = ui_i18n_ui("conflict.title", "Mutual Exclusion Conflict");
    const char *sw_lbl    = ui_i18n_ui("conflict.switch_btn", "Switch Now");
    const char *cn_lbl    = ui_i18n_ui("common.cancel", "Cancel");
    float pw, ph, px, py, max_pw, bw, bh, by, b1_x, b2_x;
    float w_title, w_msg, w_sw, w_cn;
    char msg[256];
    int do_switch = 0;
    int ignore_in;

    if (!target || !other) {
        ui_ctx_close_popup(ctx);
        return;
    }

    _snprintf(msg, sizeof(msg), "%s [%s] -> %s [%s]",
              ui_i18n_ui("conflict.enable", "Enable"),
              ui_i18n_param_label(target),
              ui_i18n_ui("conflict.disable", "will disable"),
              ui_i18n_param_label(other));
    msg[sizeof(msg) - 1] = '\0';

    w_title = ui_font_measure_width(UI_FONT_SUBTITLE, title_lbl) + 32.0f * s;
    w_msg   = ui_font_measure_width(UI_FONT_BODY, msg) + 32.0f * s;
    w_sw    = ui_font_measure_width(UI_FONT_SMALL, sw_lbl) + 24.0f * s;
    w_cn    = ui_font_measure_width(UI_FONT_SMALL, cn_lbl) + 24.0f * s;
    bw = 136.0f * s;
    if (w_sw > bw) bw = w_sw;
    if (w_cn > bw) bw = w_cn;

    pw = 460.0f * s;
    if (w_title > pw) pw = w_title;
    if (w_msg > pw)   pw = w_msg;
    if (bw * 2.0f + 40.0f * s > pw) pw = bw * 2.0f + 40.0f * s;
    max_pw = (float)ctx->bb_w - 24.0f * s;
    if (max_pw < 200.0f * s) max_pw = 200.0f * s;
    if (pw > max_pw) pw = max_pw;
    if (bw * 2.0f + 38.0f * s > pw)
        bw = (pw - 38.0f * s) * 0.5f;

    ph   = 156.0f * s;
    px   = floorf(((float)ctx->bb_w - pw) * 0.5f);
    py   = floorf(((float)ctx->bb_h - ph) * 0.5f);
    bh   = 30.0f * s;
    by   = py + ph - bh - 16.0f * s;
    b1_x = px + pw - bw * 2.0f - 24.0f * s;
    b2_x = px + pw - bw - 14.0f * s;

    ignore_in = (ctx->popup_just_opened != 0);

    if (!ignore_in &&
        (in->nav_cancel ||
         (in->mouse_pressed[UI_MOUSE_LEFT] && !ui_input_hit(in, px, py, pw, ph)))) {
        ui_ctx_close_popup(ctx);
        return;
    }

    if (!ignore_in && (in->nav_left || in->nav_right))
        ctx->conflict_sel_btn = !ctx->conflict_sel_btn;

    ui_gfx_set_layer(UI_LAYER_POPUP);
    ui_gfx_set_global_alpha(ctx->global_alpha);
    ui_gfx_rect(0.0f, 0.0f, (float)ctx->bb_w, (float)ctx->bb_h,
                ui_color_mul_alpha(th->scrim, 0.78f));
    ui_gfx_shadow(px, py, pw, ph, 9.0f * s, 20.0f * s, th->shadow);
    ui_gfx_round_rect(px, py, pw, ph, 9.0f * s, th->popup_bg, 1.0f, th->badge_conflict);

    ui_widget_draw_text_left_clipped(UI_FONT_SUBTITLE, px + 16.0f * s, py + 10.0f * s,
                                     pw - 32.0f * s, 28.0f * s, th->badge_conflict, title_lbl);

    ui_widget_draw_text_left_clipped(UI_FONT_BODY, px + 16.0f * s, py + 44.0f * s,
                                     pw - 32.0f * s, 28.0f * s, th->text_main, msg);

    ui_widget_draw_text_left_clipped(UI_FONT_SMALL, px + 16.0f * s, py + 72.0f * s,
                                     pw - 32.0f * s, 24.0f * s, th->text_sub,
                                     ui_i18n_ui("conflict.desc", "Switch automatically in one click?"));

    /* Switch button */
    {
        int hov1 = !ignore_in && ui_input_hit(in, b1_x, by, bw, bh);
        int foc1 = (ctx->conflict_sel_btn == 0);
        ui_gfx_round_rect(b1_x, by, bw, bh, 6.0f * s,
                          (hov1 || foc1) ? th->accent_bright : th->accent,
                          1.0f, th->accent_bright);
        ui_widget_draw_text_centered_clipped(UI_FONT_SMALL, b1_x, by, bw, bh, 6.0f * s,
                                             th->accent_text, sw_lbl);
        if (!ignore_in && ((hov1 && in->mouse_pressed[UI_MOUSE_LEFT]) || (foc1 && in->nav_confirm)))
            do_switch = 1;
    }

    /* Cancel button */
    {
        int hov2 = !ignore_in && ui_input_hit(in, b2_x, by, bw, bh);
        int foc2 = (ctx->conflict_sel_btn == 1);
        ui_gfx_round_rect(b2_x, by, bw, bh, 6.0f * s,
                          hov2 ? th->ctrl_hover_bg : th->ctrl_bg,
                          1.0f, (hov2 || foc2) ? th->accent_bright : th->ctrl_border);
        ui_widget_draw_text_centered_clipped(UI_FONT_SMALL, b2_x, by, bw, bh, 6.0f * s,
                                             th->text_main, cn_lbl);
        if (!ignore_in && ((hov2 && in->mouse_pressed[UI_MOUSE_LEFT]) || (foc2 && in->nav_confirm))) {
            ui_ctx_close_popup(ctx);
            return;
        }
    }

    if (do_switch) {
        int tv = ctx->conflict_target_val ? ctx->conflict_target_val : default_enable_val(target);
        /* Step 1: disable conflicting param; Step 2: enable target param */
        if (other->type == SM5_PARAM_BOOL)
            sm5_param_set_bool(other, 0, 1);
        else if (other->type == SM5_PARAM_INT || other->type == SM5_PARAM_ENUM)
            sm5_param_set_int(other, 0, 1);
        notify_param_edited(ctx, other);

        if (target->type == SM5_PARAM_BOOL)
            sm5_param_set_bool(target, 1, 1);
        else if (target->type == SM5_PARAM_INT || target->type == SM5_PARAM_ENUM)
            sm5_param_set_int(target, tv, 1);
        notify_param_edited(ctx, target);

        _snprintf(msg, sizeof(msg), "%s -> %s",
                  ui_i18n_param_label(other), ui_i18n_param_label(target));
        msg[sizeof(msg) - 1] = '\0';
        ui_overlay_toast(msg, 2.2f);
        ui_ctx_close_popup(ctx);
    }
}

static int wrap_tooltip_lines(const char *src, float max_w, char out_lines[3][192])
{
    int count = 0;
    const char *p = src;

    if (!src || !src[0])
        return 0;

    while (*p && count < 3) {
        size_t len = 0;
        size_t last_space = 0;
        char buf[192];
        const char *q = p;

        while (*q && len + 4 < sizeof(buf)) {
            unsigned char ch = (unsigned char)*q;
            size_t step = 1;
            if ((ch & 0xE0u) == 0xC0u)      step = 2;
            else if ((ch & 0xF0u) == 0xE0u) step = 3;
            else if ((ch & 0xF8u) == 0xF0u) step = 4;
            {
                size_t k;
                for (k = 1; k < step; k++) {
                    if (!q[k]) { step = k; break; }
                }
            }

            if (len + step >= sizeof(buf))
                break;
            memcpy(buf + len, q, step);
            buf[len + step] = '\0';

            if (count < 2 && len > 0 && ui_font_measure_width(UI_FONT_SMALL, buf) > max_w)
                break;

            if (step == 1 && (ch == ' ' || ch == '\t'))
                last_space = len;
            len += step;
            q += step;
        }

        if (*q && count < 2 && last_space > 0) {
            len = last_space;
            q = p + last_space;
            while (*q == ' ' || *q == '\t') q++;
        }

        if (len >= sizeof(out_lines[0]))
            len = sizeof(out_lines[0]) - 1;
        memcpy(out_lines[count], p, len);
        out_lines[count][len] = '\0';
        count++;
        p = q;
    }
    return count;
}

static void render_deferred_tooltip(const ui_ctx_t *ctx)
{
    const ui_tooltip_req_t *tt = &ctx->tooltip;
    const ui_theme_t *th = ctx->theme;
    float s = ctx->scale;
    float pad = 10.0f * s;
    float max_w = 420.0f * s;
    float screen_max_w = (float)ctx->bb_w - pad * 2.0f - 24.0f * s;
    float lh = ui_font_line_height(UI_FONT_SMALL);
    float w_title = tt->title[0] ? ui_font_measure_width(UI_FONT_SMALL, tt->title) : 0.0f;
    float w_extra = tt->extra[0] ? ui_font_measure_width(UI_FONT_SMALL, tt->extra) : 0.0f;
    char body_lines[3][192];
    int body_cnt = 0;
    float content_w = w_title;
    float bw, bh, bx, by, ty;
    int lines = 0, i;

    if (!tt->active || ctx->popup_kind != UI_POPUP_NONE)
        return;

    if (screen_max_w > 60.0f * s && max_w > screen_max_w)
        max_w = screen_max_w;

    if (tt->body[0]) {
        body_cnt = wrap_tooltip_lines(tt->body, max_w, body_lines);
        for (i = 0; i < body_cnt; i++) {
            float lw = ui_font_measure_width(UI_FONT_SMALL, body_lines[i]);
            if (lw > content_w) content_w = lw;
        }
    }
    if (w_extra > content_w) content_w = w_extra;
    if (content_w > max_w)   content_w = max_w;
    if (content_w < 140.0f * s)
        content_w = (max_w < 140.0f * s) ? max_w : (140.0f * s);

    if (tt->title[0]) lines++;
    lines += body_cnt;
    if (tt->extra[0]) lines++;
    if (lines == 0) return;

    bw = content_w + pad * 2.0f;
    bh = (float)lines * (lh + 4.0f * s) + pad * 2.0f - 4.0f * s;

    /* Position near anchor with automatic screen-edge clamping & flip */
    bx = tt->anchor_x + 16.0f * s;
    by = tt->anchor_y + tt->anchor_h + 6.0f * s;
    if (bx + bw > (float)ctx->bb_w - 12.0f * s)
        bx = (float)ctx->bb_w - bw - 12.0f * s;
    if (bx < 12.0f * s)
        bx = 12.0f * s;
    if (by + bh > (float)ctx->bb_h - 12.0f * s)
        by = tt->anchor_y - bh - 6.0f * s;
    if (by < 12.0f * s)
        by = 12.0f * s;

    ui_gfx_set_layer(UI_LAYER_POPUP);
    ui_gfx_set_global_alpha(ctx->global_alpha);
    ui_gfx_shadow(bx, by, bw, bh, 6.0f * s, 10.0f * s, th->shadow);
    ui_gfx_round_rect(bx, by, bw, bh, 6.0f * s, th->tooltip_bg, 1.0f, th->popup_border);

    ty = by + pad;
    if (tt->title[0]) {
        ui_widget_draw_text_left_clipped(UI_FONT_SMALL, bx + pad, ty, content_w, lh + 2.0f * s,
                                         th->accent_bright, tt->title);
        ty += lh + 4.0f * s;
    }
    for (i = 0; i < body_cnt; i++) {
        ui_widget_draw_text_left_clipped(UI_FONT_SMALL, bx + pad, ty, content_w, lh + 2.0f * s,
                                         th->text_main, body_lines[i]);
        ty += lh + 4.0f * s;
    }
    if (tt->extra[0]) {
        ui_widget_draw_text_left_clipped(UI_FONT_SMALL, bx + pad, ty, content_w, lh + 2.0f * s,
                                         tt->extra_col, tt->extra);
    }
}

void ui_ctx_end_frame(ui_ctx_t *ctx)
{
    if (!ctx) return;

    /* Auto-commit and release inline STRING focus if its row disappeared (tab switch / collapse / scroll-off) */
    if (ctx->text_edit_wid != UI_WID_NONE && !ctx->text_edit_seen_this_frame) {
        if (ctx->text_edit_param) {
            sm5_param_set_string(ctx->text_edit_param, ctx->text_edit_buf, 1);
            notify_param_edited(ctx, ctx->text_edit_param);
        }
        if (ui_input_is_text_focus())
            ui_input_set_text_focus(0);
        ctx->text_edit_wid   = UI_WID_NONE;
        ctx->text_edit_param = NULL;
    }

    switch (ctx->popup_kind) {
    case UI_POPUP_ENUM_DROPDOWN:
        render_enum_dropdown_popup(ctx);
        break;
    case UI_POPUP_NUM_EDIT:
        render_num_edit_popup(ctx);
        break;
    case UI_POPUP_CONFLICT_PROMPT:
        render_conflict_popup(ctx);
        break;
    case UI_POPUP_STAGE_TABLE:
        ui_table_render_popup(ctx);
        break;
    default:
        render_deferred_tooltip(ctx);
        break;
    }
}

void ui_widget_render_toast_ex(const ui_theme_t *th, float scale, uint32_t bb_w,
                               float y_offset, const char *msg)
{
    float tw, lh, bw, max_bw, bh, bx, by;
    if (!th || !msg || !msg[0])
        return;

    tw = ui_font_measure_width(UI_FONT_BODY, msg);
    lh = ui_font_line_height(UI_FONT_BODY);
    bw = tw + 28.0f * scale;
    max_bw = (float)bb_w - 24.0f * scale;
    if (max_bw < 80.0f * scale) max_bw = 80.0f * scale;
    if (bw > max_bw) bw = max_bw;
    bh = lh + 16.0f * scale;
    bx = (float)bb_w - bw - 24.0f * scale;
    by = 24.0f * scale + y_offset;
    if (bx < 12.0f * scale) bx = 12.0f * scale;

    /* Toast remains opaque during Alt/L3 preview fade so notifications stay legible */
    ui_gfx_set_layer(UI_LAYER_POPUP);
    ui_gfx_set_global_alpha(1.0f);
    ui_gfx_shadow(bx, by, bw, bh, 8.0f * scale, 12.0f * scale, th->shadow);
    ui_gfx_round_rect(bx, by, bw, bh, 8.0f * scale, th->toast_bg, 1.0f, th->accent);
    ui_widget_draw_text_left_clipped(UI_FONT_BODY, bx + 14.0f * scale, by,
                                     bw - 28.0f * scale, bh, th->text_main, msg);
}

void ui_widget_render_toast(const ui_theme_t *th, float scale, uint32_t bb_w, const char *msg)
{
    ui_widget_render_toast_ex(th, scale, bb_w, 0.0f, msg);
}
