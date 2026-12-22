/* ============================================================================
 * ui_overlay_table.c - Interactive Weather-Group (11) & Per-Stage (35) Drawer
 *
 * Supports 3-tier inheritance:
 *   Per-Stage Override (35 maps) -> Weather Group (11 groups) -> Global INI
 * across Fog Mode, Clarity Preset, Water Clarity, PBR Backlight Fill, and
 * PBR Hemisphere Ambient Strength.
 * ============================================================================ */
#include "ui/ui_overlay_table.h"
#include "ui/ui_overlay_widgets.h"
#include "ui/ui_overlay.h"
#include "platform/win_input.h"
#include "gfx/stage_profile.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define TABLE_MAX_ROWS 64
#define TABLE_COL_COUNT 6 /* 0=Fog, 1=Clarity, 2=Water, 3=PbrFill, 4=PbrHemi, 5=Reset */

static const char *localized_group_name(int grp, const gfx_stage_table_view_t *view)
{
    const char *fb = (view && view->group_names && grp >= 0 && grp < GFX_STAGE_GROUP_MAX)
                     ? view->group_names[grp] : "G?";
    switch (grp) {
    case 0:  return ui_i18n_ui("table.grp_0",  "G0 Clear Noon");
    case 1:  return ui_i18n_ui("table.grp_1",  "G1 Clear Day");
    case 2:  return ui_i18n_ui("table.grp_2",  "G2 Heavy Haze");
    case 3:  return ui_i18n_ui("table.grp_3",  "G3 Rain / Fog");
    case 4:  return ui_i18n_ui("table.grp_4",  "G4 Overcast");
    case 5:  return ui_i18n_ui("table.grp_5",  "G5 Night");
    case 6:  return ui_i18n_ui("table.grp_6",  "G6 Sunset");
    case 7:  return ui_i18n_ui("table.grp_7",  "G7 Dawn");
    case 8:  return ui_i18n_ui("table.grp_8",  "G8 Deep Blue");
    case 9:  return ui_i18n_ui("table.grp_9",  "G9 Red Dusk");
    case 10: return ui_i18n_ui("table.grp_10", "G10 Nanman");
    default: return fb;
    }
}

static float get_global_float_param(const char *sec, const char *key, float fallback)
{
    const sm5_param_t *p = sm5_param_find(sec, key);
    if (p && p->type == SM5_PARAM_FLOAT && p->value_ptr)
        return *(const float *)p->value_ptr;
    return fallback;
}

static int count_stages_in_group(const gfx_stage_table_view_t *view, int grp)
{
    uint32_t i;
    int cnt = 0;
    if (!view || !view->sky_groups)
        return 0;
    for (i = 0; i < view->row_count; i++) {
        if ((int)view->sky_groups[i] == grp)
            cnt++;
    }
    return cnt;
}

static void reset_group_row(int gid, gfx_stage_table_view_t *view)
{
    if (!view || !view->group_rows || gid < 0 || (uint32_t)gid >= view->group_count)
        return;
    gfx_stage_prof_get_group_defaults(gid, &view->group_rows[gid]);
    if (view->on_table_edited)
        view->on_table_edited();
}

static void reset_stage_row(int sid, gfx_stage_table_view_t *view)
{
    if (!view || !view->rows || sid < 0 || (uint32_t)sid >= view->row_count)
        return;
    gfx_stage_prof_get_stage_defaults(sid, &view->rows[sid]);
    if (view->on_table_edited)
        view->on_table_edited();
}

static uint32_t sky_group_dot_color(int grp, const ui_theme_t *th)
{
    switch (grp) {
    case 0: case 1: return UI_RGB(240, 198,  84); /* Sunny / Clear */
    case 2: case 3: return UI_RGB(130, 185, 224); /* Haze / Rain-Fog */
    case 4:         return UI_RGB(152, 162, 178); /* Overcast */
    case 5:         return UI_RGB( 98, 122, 196); /* Night */
    case 6: case 9: return UI_RGB(228, 126,  82); /* Dusk / Red-Dusk */
    case 7:         return UI_RGB(238, 168, 118); /* Dawn */
    case 8:         return UI_RGB( 84, 152, 224); /* Deep Blue */
    case 10:        return UI_RGB( 82, 192, 132); /* Nanman */
    default:        return th->text_sub;
    }
}

static int build_visible_list(const gfx_stage_table_view_t *view, int tab_mode, int sort_mode,
                              int out_ids[TABLE_MAX_ROWS])
{
    uint32_t i;
    int cnt = 0;

    if (!view)
        return 0;

    if (tab_mode == 0) {
        uint32_t gn = (view->group_count <= TABLE_MAX_ROWS) ? view->group_count : TABLE_MAX_ROWS;
        for (i = 0; i < gn; i++)
            out_ids[cnt++] = (int)i;
        return cnt;
    }

    {
        uint32_t n = (view->row_count <= TABLE_MAX_ROWS) ? view->row_count : 0u;
        for (i = 0; i < n; i++) {
            if (sort_mode == 2 && gfx_stage_prof_stage_is_default((int)i, &view->rows[i]))
                continue;
            out_ids[cnt++] = (int)i;
        }
        if (sort_mode == 1 && view->sky_groups && cnt > 1) {
            int a;
            for (a = 1; a < cnt; a++) {
                int key = out_ids[a];
                int kg  = (int)view->sky_groups[key];
                int b   = a - 1;
                while (b >= 0) {
                    int bg = (int)view->sky_groups[out_ids[b]];
                    if (bg < kg || (bg == kg && out_ids[b] < key))
                        break;
                    out_ids[b + 1] = out_ids[b];
                    b--;
                }
                out_ids[b + 1] = key;
            }
        }
    }
    return cnt;
}

static int draw_mini_btn(const ui_ctx_t *ctx, float x, float y, float w, float h,
                         const char *label, int accent, int disabled)
{
    const ui_theme_t *th = ctx->theme;
    const ui_input_frame_t *in = ctx->in;
    float s = ctx->scale;
    int hov = (!disabled && !ctx->popup_just_opened) && ui_input_hit(in, x, y, w, h);
    uint32_t bg, bd, fg;

    if (disabled) {
        bg = ui_color_mul_alpha(th->ctrl_bg, 0.55f);
        bd = ui_color_mul_alpha(th->ctrl_border, 0.45f);
        fg = th->text_locked;
    } else if (accent) {
        bg = hov ? th->accent_bright : th->accent;
        bd = th->accent_bright;
        fg = th->accent_text;
    } else {
        bg = hov ? th->ctrl_hover_bg : th->ctrl_bg;
        bd = hov ? th->accent : th->ctrl_border;
        fg = hov ? th->accent_bright : th->text_main;
    }

    ui_gfx_round_rect(x, y, w, h, 5.0f * s, bg, 1.0f, bd);
    ui_widget_draw_text_centered_clipped(UI_FONT_SMALL, x, y, w, h, 5.0f * s, fg, label);

    return hov && in->mouse_pressed[UI_MOUSE_LEFT];
}

/* Reusable inline optional-float slider cell (right-click resets to Auto/-1) */
static int draw_table_slider(ui_ctx_t *ctx, int vis_idx, int row_id, int col_id,
                             float x, float ry, float w, float row_h,
                             float clip_x, float clip_y, float clip_w, float clip_h,
                             int is_sel, float *io_val, float min_v, float max_v,
                             float snap_step, float inherited_val)
{
    const ui_theme_t *th = ctx->theme;
    const ui_input_frame_t *in = ctx->in;
    float s = ctx->scale;
    float pad_r = 8.0f * s;
    float ww = w - pad_r;
    float val_w = 56.0f * s;
    float track_w = ww - val_w - 6.0f * s;
    float track_h = 6.0f * s;
    float track_y = ry + (row_h - track_h) * 0.5f;
    int focused_cell = is_sel && (ctx->table.sel_col == col_id);
    int ignore_in = (ctx->popup_just_opened != 0);
    int in_clip = ui_input_hit(in, clip_x, clip_y, clip_w, clip_h);
    int hov_cell, hov_tr;
    int edited = 0;
    char buf[40];

    if (track_w < 18.0f * s) {
        track_w = 18.0f * s;
        val_w = ww - track_w - 6.0f * s;
        if (val_w < 24.0f * s) val_w = 24.0f * s;
    }

    hov_cell = !ignore_in && in_clip && ui_input_hit(in, x - 2.0f * s, ry + 2.0f * s, ww + 4.0f * s, row_h - 4.0f * s);
    hov_tr   = !ignore_in && in_clip && ui_input_hit(in, x - 4.0f * s, ry + 4.0f * s, track_w + 8.0f * s, row_h - 8.0f * s);

    /* Right-click anywhere on this slider cell resets it to Auto (inherit) */
    if (hov_cell && in->mouse_pressed[UI_MOUSE_RIGHT]) {
        ctx->table.sel_row = vis_idx;
        ctx->table.sel_col = col_id;
        if (*io_val >= 0.0f) {
            *io_val = -1.0f;
            edited = 1;
        }
    }

    if (hov_tr && in->mouse_pressed[UI_MOUSE_LEFT]) {
        ctx->table.sel_row     = vis_idx;
        ctx->table.sel_col     = col_id;
        ctx->table.drag_col    = col_id;
        ctx->table.drag_row_id = row_id;
    }

    if (ctx->table.drag_col == col_id && ctx->table.drag_row_id == row_id && track_w > 1.0f) {
        float t  = ui_clampf((in->mouse_x - x) / track_w, 0.0f, 1.0f);
        float nv = min_v + t * (max_v - min_v);
        if (snap_step > 0.0f)
            nv = floorf(nv / snap_step + 0.5f) * snap_step;
        nv = ui_clampf(nv, min_v, max_v);
        if (*io_val < 0.0f || fabsf(nv - *io_val) > 0.0005f) {
            *io_val = nv;
            edited = 1;
        }
    }

    ui_gfx_round_rect(x, track_y, track_w, track_h, track_h * 0.5f,
                      th->ctrl_bg, 1.0f,
                      focused_cell ? th->accent_bright : th->ctrl_border);

    if (*io_val >= 0.0f) {
        float t  = ui_clampf((*io_val - min_v) / (max_v - min_v), 0.0f, 1.0f);
        float fw = track_w * t;
        if (fw > 2.0f) {
            ui_gfx_round_rect_grad(x, track_y, fw, track_h, track_h * 0.5f,
                                   th->accent_bright, th->accent, 0.0f, 0u);
        }
        ui_gfx_round_rect(x + fw - 4.0f * s, track_y - 3.5f * s,
                          8.0f * s, 13.0f * s, 4.0f * s,
                          th->accent_bright, 1.0f, th->popup_bg);
        _snprintf(buf, sizeof(buf), "%.2f", (double)*io_val);
    } else {
        /* Show subtle inherited ghost marker on the track */
        float t  = ui_clampf((inherited_val - min_v) / (max_v - min_v), 0.0f, 1.0f);
        float gx = x + track_w * t;
        ui_gfx_round_rect(gx - 2.0f * s, track_y - 1.5f * s,
                          4.0f * s, track_h + 3.0f * s, 2.0f * s,
                          ui_color_mul_alpha(th->text_sub, 0.55f), 0.0f, 0u);
        _snprintf(buf, sizeof(buf), "%s", ui_i18n_ui("table.inherit", "Auto"));
    }
    buf[sizeof(buf) - 1] = '\0';

    ui_widget_draw_text_left_clipped(UI_FONT_SMALL, x + track_w + 6.0f * s, ry,
                                     val_w, row_h,
                                     (*io_val >= 0.0f) ? th->text_main : th->text_sub, buf);
    return edited;
}

static int step_optional_float(float *io_val, int dir, float min_v, float max_v,
                               float step, float inherited_val)
{
    if (dir < 0) {
        if (*io_val < 0.0f) {
            float nv = ui_clampf(inherited_val - step, min_v, max_v);
            *io_val = nv;
            return 1;
        }
        *io_val -= step;
        if (*io_val < min_v - 0.0005f) {
            *io_val = -1.0f; /* step below min returns to Auto */
        } else if (*io_val < min_v) {
            *io_val = min_v;
        }
        return 1;
    } else if (dir > 0) {
        if (*io_val < 0.0f) {
            float nv = ui_clampf(inherited_val + step, min_v, max_v);
            *io_val = nv;
            return 1;
        }
        *io_val += step;
        if (*io_val > max_v) *io_val = max_v;
        return 1;
    }
    return 0;
}

static void sync_scroll_to_active(ui_ctx_t *ctx, const int visible_ids[TABLE_MAX_ROWS],
                                  int vis_count, int cur_sid, float row_h)
{
    int cur_grp   = (cur_sid >= 0) ? gfx_stage_prof_group(cur_sid) : -1;
    int target_id = (ctx->table.tab_mode == 0) ? cur_grp : cur_sid;
    int k;

    if (target_id >= 0) {
        for (k = 0; k < vis_count; k++) {
            if (visible_ids[k] == target_id) {
                ctx->table.sel_row       = k;
                ctx->table.scroll_target = (float)k * row_h - 120.0f * ctx->scale;
                if (ctx->table.scroll_target < 0.0f) ctx->table.scroll_target = 0.0f;
                ctx->table.scroll_y      = ctx->table.scroll_target;
                return;
            }
        }
    }
    ctx->table.sel_row       = 0;
    ctx->table.scroll_y      = 0.0f;
    ctx->table.scroll_target = 0.0f;
}

void ui_table_open(ui_ctx_t *ctx, uint32_t owner_wid, gfx_stage_table_view_t *view)
{
    int cur_sid;
    int visible_ids[TABLE_MAX_ROWS];
    int vis_count;
    if (!ctx || !view || !view->rows || view->row_count == 0u)
        return;

    if (ctx->popup_kind != UI_POPUP_NONE)
        ui_ctx_close_popup(ctx);

    ui_ctx_push_focus(ctx, UI_ZONE_POPUP, owner_wid);
    ctx->popup_kind           = UI_POPUP_STAGE_TABLE;
    ctx->popup_owner_wid      = owner_wid;
    ctx->popup_consumed_input = 1;
    ctx->popup_just_opened    = 1;

    ctx->table.open        = 1;
    ctx->table.view        = view;
    ctx->table.tab_mode    = (view->group_rows && view->group_count > 0u) ? 0 : 1;
    ctx->table.sort_mode   = 0;
    ctx->table.sel_col     = 0;
    ctx->table.drag_col    = -1;
    ctx->table.drag_row_id = -1;

    cur_sid   = gfx_stage_prof_id();
    vis_count = build_visible_list(view, ctx->table.tab_mode, ctx->table.sort_mode, visible_ids);
    sync_scroll_to_active(ctx, visible_ids, vis_count, cur_sid, 36.0f * ctx->scale);
}

void ui_table_close(ui_ctx_t *ctx)
{
    if (!ctx || !ctx->table.open)
        return;
    ctx->table.open        = 0;
    ctx->table.drag_col    = -1;
    ctx->table.drag_row_id = -1;
    if (ctx->popup_kind == UI_POPUP_STAGE_TABLE) {
        ctx->popup_kind           = UI_POPUP_NONE;
        ctx->popup_owner_wid      = UI_WID_NONE;
        ctx->popup_consumed_input = 1;
        ui_ctx_pop_focus(ctx);
    }
}

void ui_table_render_popup(ui_ctx_t *ctx)
{
    const ui_theme_t *th;
    const ui_input_frame_t *in;
    gfx_stage_table_view_t *view;
    float s, dw, dh, dx, dy;
    float hdr_h, col_hdr_h, ftr_h, list_y, list_h, row_h;
    int visible_ids[TABLE_MAX_ROWS];
    int vis_count;
    int cur_sid, cur_grp;
    int mod_grp_cnt = 0, mod_stg_cnt = 0, total_mod;
    int ignore_in, is_group_tab;
    float glb_water_sunny, glb_water_other, glb_fill, glb_hemi;
    uint32_t u;
    char buf[192];

    if (!ctx || !ctx->table.open || ctx->popup_kind != UI_POPUP_STAGE_TABLE)
        return;

    ignore_in = (ctx->popup_just_opened != 0);

    view = ctx->table.view;
    if (!view || !view->rows || view->row_count == 0u) {
        ui_table_close(ctx);
        return;
    }
    if (ctx->table.tab_mode == 0 && (!view->group_rows || view->group_count == 0u))
        ctx->table.tab_mode = 1;

    th = ctx->theme;
    in = ctx->in;
    s  = ctx->scale;
    is_group_tab = (ctx->table.tab_mode == 0);

    glb_water_sunny = get_global_float_param("StageProfile", "WaterSunnyDefault", 2.00f);
    glb_water_other = get_global_float_param("StageProfile", "WaterOtherDefault", 6.00f);
    glb_fill        = get_global_float_param("PBR",          "StageFillStr",      0.55f);
    glb_hemi        = get_global_float_param("PBR",          "HemiStrength",      0.75f);

    /* Count modified rows across both Weather Groups and Stages */
    if (view->group_rows) {
        for (u = 0; u < view->group_count; u++) {
            if (!gfx_stage_prof_group_is_default((int)u, &view->group_rows[u]))
                mod_grp_cnt++;
        }
    }
    for (u = 0; u < view->row_count; u++) {
        if (!gfx_stage_prof_stage_is_default((int)u, &view->rows[u]))
            mod_stg_cnt++;
    }
    total_mod = mod_grp_cnt + mod_stg_cnt;

    cur_sid   = gfx_stage_prof_id();
    cur_grp   = (cur_sid >= 0) ? gfx_stage_prof_group(cur_sid) : -1;
    vis_count = build_visible_list(view, ctx->table.tab_mode, ctx->table.sort_mode, visible_ids);
    if (ctx->table.sel_row >= vis_count) ctx->table.sel_row = (vis_count > 0) ? (vis_count - 1) : 0;
    if (ctx->table.sel_row < 0)          ctx->table.sel_row = 0;

    /* Drawer geometry (centered modal on UI_LAYER_POPUP) */
    dw = (float)ctx->bb_w * 0.90f;
    dh = (float)ctx->bb_h * 0.84f;
    if (dw > 1320.0f * s) dw = 1320.0f * s;
    if (dh >  740.0f * s) dh =  740.0f * s;
    if (dw <  680.0f * s) dw = (float)ctx->bb_w * 0.95f;
    if (dh <  400.0f * s) dh = (float)ctx->bb_h * 0.90f;
    if (dw > (float)ctx->bb_w * 0.96f) dw = (float)ctx->bb_w * 0.96f;
    if (dh > (float)ctx->bb_h * 0.94f) dh = (float)ctx->bb_h * 0.94f;
    dx = floorf(((float)ctx->bb_w - dw) * 0.5f);
    dy = floorf(((float)ctx->bb_h - dh) * 0.5f);

    hdr_h     = 84.0f * s;
    col_hdr_h = 28.0f * s;
    ftr_h     = 42.0f * s;
    list_y    = dy + hdr_h + col_hdr_h;
    list_h    = dh - hdr_h - col_hdr_h - ftr_h;
    row_h     = 36.0f * s;
    if (list_h < row_h) list_h = row_h;

    /* Dismiss on Esc / B or outside click */
    if (!ignore_in &&
        (in->nav_cancel ||
         (in->mouse_pressed[UI_MOUSE_LEFT] && !ui_input_hit(in, dx, dy, dw, dh)))) {
        ui_table_close(ctx);
        return;
    }

    /* Draw full-screen modal backdrop + drawer container */
    ui_gfx_set_layer(UI_LAYER_POPUP);
    ui_gfx_set_global_alpha(ctx->global_alpha);
    ui_gfx_rect(0.0f, 0.0f, (float)ctx->bb_w, (float)ctx->bb_h,
                ui_color_mul_alpha(th->scrim, 0.85f));
    ui_gfx_shadow(dx, dy, dw, dh, 10.0f * s, 22.0f * s, th->shadow);
    ui_gfx_round_rect(dx, dy, dw, dh, 10.0f * s, th->popup_bg, 1.0f, th->popup_border);

    /* ---- Header Bar ---- */
    {
        float pad = 16.0f * s;
        float bx  = dx + pad;
        float by  = dy + 44.0f * s;
        float bh  = 28.0f * s;
        const char *title     = ui_i18n_ui("table.title", "StageProfile - Weather & 35-Map Render Table");
        const char *close_lbl = ui_i18n_ui("common.close", "Close");
        const char *tab_g_lbl = ui_i18n_ui("table.tab_groups", "Weather Groups (11)");
        const char *tab_s_lbl = ui_i18n_ui("table.tab_stages", "Per-Stage (35)");
        const char *sort_lbl;
        const char *jump_lbl  = ui_i18n_ui("table.jump_active", "Jump to Active");
        const char *reset_lbl = ui_i18n_ui("table.reset_all", "Reset All");
        const char *save_lbl  = ui_i18n_ui("table.save_ini", "Save stage_profiles.ini");
        float close_w, close_x, title_w, info_w, avail_top, title_alloc, info_alloc;
        float w_tg, w_ts, w_sort, w_jump, w_reset, w_save, gap_btn, bar_w, sum_btn;

        close_w = ui_font_measure_width(UI_FONT_SMALL, close_lbl) + 20.0f * s;
        if (close_w < 68.0f * s) close_w = 68.0f * s;
        if (close_w > dw * 0.20f) close_w = dw * 0.20f;
        close_x = dx + dw - pad - close_w;

        if (cur_sid >= 0 && (uint32_t)cur_sid < view->row_count) {
            const char *sname = ui_i18n_stage_name(cur_sid,
                                                   view->stage_names ? view->stage_names[cur_sid] : "Unknown");
            _snprintf(buf, sizeof(buf), "%s: #%02d %s (G%d)   |   %s: %dG / %dS",
                      ui_i18n_ui("table.active_stage", "Active"),
                      cur_sid, sname, cur_grp,
                      ui_i18n_ui("table.modified", "Modified"),
                      mod_grp_cnt, mod_stg_cnt);
        } else {
            _snprintf(buf, sizeof(buf), "%s: %s   |   %s: %dG / %dS",
                      ui_i18n_ui("table.active_stage", "Active"),
                      ui_i18n_ui("table.not_in_battle", "Menu / None"),
                      ui_i18n_ui("table.modified", "Modified"),
                      mod_grp_cnt, mod_stg_cnt);
        }
        buf[sizeof(buf) - 1] = '\0';

        title_w   = ui_font_measure_width(UI_FONT_SUBTITLE, title);
        info_w    = ui_font_measure_width(UI_FONT_SMALL, buf);
        avail_top = (close_x - 12.0f * s) - (dx + pad) - 14.0f * s;
        if (avail_top < 0.0f) avail_top = 0.0f;
        if (title_w + info_w <= avail_top) {
            title_alloc = title_w;
            info_alloc  = info_w;
        } else {
            title_alloc = avail_top * 0.46f;
            if (title_alloc > title_w) title_alloc = title_w;
            info_alloc  = avail_top - title_alloc;
            if (info_alloc < 0.0f) info_alloc = 0.0f;
        }

        ui_widget_draw_text_left_clipped(UI_FONT_SUBTITLE, dx + pad, dy + 8.0f * s,
                                         title_alloc, 30.0f * s, th->accent_bright, title);
        ui_widget_draw_text_left_clipped(UI_FONT_SMALL, close_x - 12.0f * s - info_alloc, dy + 8.0f * s,
                                         info_alloc, 30.0f * s, th->text_sub, buf);

        if (draw_mini_btn(ctx, close_x, dy + 10.0f * s,
                          close_w, 26.0f * s, close_lbl, 0, 0)) {
            ui_table_close(ctx);
            return;
        }

        /* Toolbar: [Weather Groups (11)] [Per-Stage (35)] | [Sort] [Jump] [Reset All] ... [Save] */
        if (ctx->table.sort_mode == 0)
            sort_lbl = ui_i18n_ui("table.sort_id", "Sort: ID");
        else if (ctx->table.sort_mode == 1)
            sort_lbl = ui_i18n_ui("table.sort_sky", "Sort: Sky Group");
        else
            sort_lbl = ui_i18n_ui("table.sort_mod", "Filter: Modified");

        w_tg    = ui_font_measure_width(UI_FONT_SMALL, tab_g_lbl) + 20.0f * s;
        w_ts    = ui_font_measure_width(UI_FONT_SMALL, tab_s_lbl) + 20.0f * s;
        w_sort  = is_group_tab ? 0.0f : (ui_font_measure_width(UI_FONT_SMALL, sort_lbl) + 20.0f * s);
        w_jump  = ui_font_measure_width(UI_FONT_SMALL, jump_lbl)  + 20.0f * s;
        w_reset = ui_font_measure_width(UI_FONT_SMALL, reset_lbl) + 20.0f * s;
        w_save  = ui_font_measure_width(UI_FONT_SMALL, save_lbl)  + 22.0f * s;
        if (w_tg < 118.0f * s) w_tg = 118.0f * s;
        if (w_ts < 104.0f * s) w_ts = 104.0f * s;
        if (!is_group_tab && w_sort < 112.0f * s) w_sort = 112.0f * s;
        if (w_jump  < 100.0f * s) w_jump  = 100.0f * s;
        if (w_reset <  88.0f * s) w_reset =  88.0f * s;
        if (w_save  < 138.0f * s) w_save  = 138.0f * s;

        gap_btn = 6.0f * s;
        bar_w   = dw - pad * 2.0f;
        {
            int btn_gaps = is_group_tab ? 4 : 5;
            float sum_w = w_tg + w_ts + w_sort + w_jump + w_reset + w_save;
            sum_btn = sum_w + gap_btn * (float)btn_gaps;
            if (sum_btn > bar_w && bar_w > gap_btn * (float)btn_gaps + 60.0f * s) {
                float sc = (bar_w - gap_btn * (float)btn_gaps) / sum_w;
                w_tg    = floorf(w_tg    * sc);
                w_ts    = floorf(w_ts    * sc);
                w_sort  = floorf(w_sort  * sc);
                w_jump  = floorf(w_jump  * sc);
                w_reset = floorf(w_reset * sc);
                w_save  = (bar_w - gap_btn * (float)btn_gaps) - (w_tg + w_ts + w_sort + w_jump + w_reset);
            }
        }

        if (draw_mini_btn(ctx, bx, by, w_tg, bh, tab_g_lbl, is_group_tab, 0) && !is_group_tab) {
            ctx->table.tab_mode    = 0;
            ctx->table.drag_col    = -1;
            ctx->table.drag_row_id = -1;
            is_group_tab           = 1;
            vis_count              = build_visible_list(view, 0, ctx->table.sort_mode, visible_ids);
            sync_scroll_to_active(ctx, visible_ids, vis_count, cur_sid, row_h);
        }
        bx += w_tg + gap_btn;

        if (draw_mini_btn(ctx, bx, by, w_ts, bh, tab_s_lbl, !is_group_tab, 0) && is_group_tab) {
            ctx->table.tab_mode    = 1;
            ctx->table.drag_col    = -1;
            ctx->table.drag_row_id = -1;
            is_group_tab           = 0;
            vis_count              = build_visible_list(view, 1, ctx->table.sort_mode, visible_ids);
            sync_scroll_to_active(ctx, visible_ids, vis_count, cur_sid, row_h);
        }
        bx += w_ts + gap_btn;

        if (!is_group_tab) {
            if (draw_mini_btn(ctx, bx, by, w_sort, bh, sort_lbl, 0, 0)) {
                ctx->table.sort_mode     = (ctx->table.sort_mode + 1) % 3;
                ctx->table.sel_row       = 0;
                ctx->table.scroll_target = 0.0f;
                ctx->table.scroll_y      = 0.0f;
                vis_count = build_visible_list(view, 1, ctx->table.sort_mode, visible_ids);
            }
            bx += w_sort + gap_btn;
        }

        if (draw_mini_btn(ctx, bx, by, w_jump, bh, jump_lbl, 0, (cur_sid < 0))) {
            int k, target_id = is_group_tab ? cur_grp : cur_sid;
            if (!is_group_tab && ctx->table.sort_mode == 2) {
                ctx->table.sort_mode = 0;
                vis_count = build_visible_list(view, 1, 0, visible_ids);
            }
            for (k = 0; k < vis_count; k++) {
                if (visible_ids[k] == target_id) {
                    ctx->table.sel_row       = k;
                    ctx->table.scroll_target = (float)k * row_h - list_h * 0.35f;
                    break;
                }
            }
        }
        bx += w_jump + gap_btn;

        if (draw_mini_btn(ctx, bx, by, w_reset, bh, reset_lbl, 0, (total_mod == 0))) {
            gfx_stage_prof_reset_defaults();
            mod_grp_cnt = 0;
            mod_stg_cnt = 0;
            total_mod   = 0;
            vis_count = build_visible_list(view, ctx->table.tab_mode, ctx->table.sort_mode, visible_ids);
            if (ctx->table.sel_row >= vis_count)
                ctx->table.sel_row = (vis_count > 0) ? (vis_count - 1) : 0;
            ctx->table.dirty = 1;
            ui_overlay_toast(ui_i18n_ui("table.toast_reset_all",
                                        "All weather groups & 35 stages reset to defaults"), 2.0f);
        }

        if (draw_mini_btn(ctx, dx + dw - pad - w_save, by, w_save, bh, save_lbl, 1, 0)) {
            if (gfx_stage_prof_save_overrides()) {
                ctx->table.dirty = 0;
                ui_overlay_toast(ui_i18n_ui("table.toast_saved", "Saved config/stage_profiles.ini"), 2.4f);
            } else {
                ui_overlay_toast(ui_i18n_ui("table.toast_save_fail", "Failed to save stage_profiles.ini"), 2.8f);
            }
        }
    }

    ui_gfx_rect(dx + 1.0f, dy + hdr_h - 1.0f, dw - 2.0f, 1.0f, th->divider);

    /* ---- Column Geometry ---- */
    {
        float pad    = 14.0f * s;
        float sb_w   = 10.0f * s;
        float usable = dw - pad * 2.0f - sb_w - 6.0f * s;
        float c_name_x  = dx + pad;
        float c_name_w  = usable * 0.24f;
        float c_fog_x   = c_name_x + c_name_w;
        float c_fog_w   = usable * 0.11f;
        float c_cl_x    = c_fog_x + c_fog_w;
        float c_cl_w    = usable * 0.11f;
        float c_wat_x   = c_cl_x + c_cl_w;
        float c_wat_w   = usable * 0.16f;
        float c_fill_x  = c_wat_x + c_wat_w;
        float c_fill_w  = usable * 0.155f;
        float c_hemi_x  = c_fill_x + c_fill_w;
        float c_hemi_w  = usable * 0.155f;
        float c_rst_x   = c_hemi_x + c_hemi_w + 4.0f * s;
        float c_rst_w   = (dx + dw - pad - sb_w) - c_rst_x;
        float max_scroll = (float)vis_count * row_h - list_h;
        int i;

        if (max_scroll < 0.0f) max_scroll = 0.0f;

        /* Column headers */
        {
            float chy = dy + hdr_h;
            ui_gfx_rect(dx + 1.0f, chy, dw - 2.0f, col_hdr_h, th->card_hdr_bg);
            ui_widget_draw_text_left_clipped(UI_FONT_SMALL, c_name_x + 4.0f * s, chy, c_name_w - 8.0f * s, col_hdr_h,
                                             th->text_sub,
                                             is_group_tab ? ui_i18n_ui("table.col_sky", "Weather Group")
                                                          : ui_i18n_ui("table.col_stage", "Stage"));
            ui_widget_draw_text_left_clipped(UI_FONT_SMALL, c_fog_x, chy, c_fog_w - 6.0f * s, col_hdr_h,
                                             th->text_sub, ui_i18n_ui("table.col_fog", "Custom Fog"));
            ui_widget_draw_text_left_clipped(UI_FONT_SMALL, c_cl_x, chy, c_cl_w - 6.0f * s, col_hdr_h,
                                             th->text_sub, ui_i18n_ui("table.col_cl", "Clarity"));
            ui_widget_draw_text_left_clipped(UI_FONT_SMALL, c_wat_x, chy, c_wat_w - 6.0f * s, col_hdr_h,
                                             th->text_sub, ui_i18n_ui("table.col_water", "Water Clarity"));
            ui_widget_draw_text_left_clipped(UI_FONT_SMALL, c_fill_x, chy, c_fill_w - 6.0f * s, col_hdr_h,
                                             th->text_sub, ui_i18n_ui("table.col_pbr_fill", "PBR Backlight"));
            ui_widget_draw_text_left_clipped(UI_FONT_SMALL, c_hemi_x, chy, c_hemi_w - 6.0f * s, col_hdr_h,
                                             th->text_sub, ui_i18n_ui("table.col_pbr_hemi", "PBR Hemi Amb"));
            ui_gfx_rect(dx + 1.0f, list_y - 1.0f, dw - 2.0f, 1.0f, th->divider);
        }

        /* Keyboard / Gamepad navigation inside table */
        if (!ignore_in && vis_count > 0) {
            int tab_prev = in->nav_tab_prev ||
                           (in->key_pressed[VK_TAB] && ((in->key_press_mods[VK_TAB] & WIN_MOD_SHIFT) != 0u));
            int tab_next = in->nav_tab_next ||
                           (in->key_pressed[VK_TAB] && ((in->key_press_mods[VK_TAB] & WIN_MOD_SHIFT) == 0u));

            if (in->nav_up) {
                ctx->table.sel_row = (ctx->table.sel_row > 0) ? (ctx->table.sel_row - 1) : (vis_count - 1);
            } else if (in->nav_down) {
                ctx->table.sel_row = (ctx->table.sel_row + 1 < vis_count) ? (ctx->table.sel_row + 1) : 0;
            }
            if (tab_prev) {
                ctx->table.sel_col = (ctx->table.sel_col + TABLE_COL_COUNT - 1) % TABLE_COL_COUNT;
            } else if (tab_next) {
                ctx->table.sel_col = (ctx->table.sel_col + 1) % TABLE_COL_COUNT;
            }

            if (in->nav_up || in->nav_down) {
                float ry_top = (float)ctx->table.sel_row * row_h;
                float ry_bot = ry_top + row_h;
                if (ry_top < ctx->table.scroll_target)
                    ctx->table.scroll_target = ry_top;
                else if (ry_bot > ctx->table.scroll_target + list_h)
                    ctx->table.scroll_target = ry_bot - list_h;
            }

            /* Apply column edit on selected row via Left/Right/Confirm/Reset */
            {
                int row_id = visible_ids[ctx->table.sel_row];
                gfx_stage_rec_t *r = is_group_tab ? &view->group_rows[row_id] : &view->rows[row_id];
                float inh_wat, inh_fill, inh_hemi;
                int edited = 0;

                if (is_group_tab) {
                    inh_wat  = (row_id <= 1) ? glb_water_sunny : glb_water_other;
                    inh_fill = glb_fill;
                    inh_hemi = glb_hemi;
                } else {
                    int g = view->sky_groups ? (int)view->sky_groups[row_id] : 0;
                    const gfx_stage_rec_t *gr = (view->group_rows && g >= 0 && (uint32_t)g < view->group_count)
                                                ? &view->group_rows[g] : NULL;
                    float grp_wat_def = (g <= 1) ? glb_water_sunny : glb_water_other;
                    inh_wat  = (gr && gr->water_clarity >= 0.0f) ? gr->water_clarity : grp_wat_def;
                    inh_fill = (gr && gr->pbr_stage_fill >= 0.0f) ? gr->pbr_stage_fill : glb_fill;
                    inh_hemi = (gr && gr->pbr_hemi_strength >= 0.0f) ? gr->pbr_hemi_strength : glb_hemi;
                }

                if (in->nav_reset || in->key_pressed[VK_DELETE]) {
                    if (is_group_tab) reset_group_row(row_id, view);
                    else              reset_stage_row(row_id, view);
                    ctx->table.dirty = 1;
                } else if (ctx->table.sel_col == 0) {
                    if (in->nav_confirm || in->nav_left || in->nav_right) {
                        if (is_group_tab) {
                            r->fog_mode = r->fog_mode ? 0 : 1;
                        } else {
                            /* Cycle: -1 (Auto) -> 1 (Custom) -> 0 (Vanilla) -> -1 */
                            if (in->nav_left)
                                r->fog_mode = (r->fog_mode == -1) ? 0 : (r->fog_mode == 0 ? 1 : -1);
                            else
                                r->fog_mode = (r->fog_mode == -1) ? 1 : (r->fog_mode == 1 ? 0 : -1);
                        }
                        edited = 1;
                    }
                } else if (ctx->table.sel_col == 1) {
                    if (in->nav_confirm || in->nav_left || in->nav_right) {
                        /* Cycle: -1 (Auto) -> 1 (Clarity) -> 0 (Classic) -> -1 */
                        if (in->nav_left)
                            r->clarity_preset = (r->clarity_preset == -1) ? 0 : (r->clarity_preset == 0 ? 1 : -1);
                        else
                            r->clarity_preset = (r->clarity_preset == -1) ? 1 : (r->clarity_preset == 1 ? 0 : -1);
                        edited = 1;
                    }
                } else if (ctx->table.sel_col == 2) {
                    int dir = in->nav_left ? -1 : (in->nav_right ? 1 : 0);
                    if (dir != 0)
                        edited = step_optional_float(&r->water_clarity, dir, 0.05f, 20.0f, 0.25f * in->step_mult, inh_wat);
                } else if (ctx->table.sel_col == 3) {
                    int dir = in->nav_left ? -1 : (in->nav_right ? 1 : 0);
                    if (dir != 0)
                        edited = step_optional_float(&r->pbr_stage_fill, dir, 0.00f, 1.50f, 0.05f * in->step_mult, inh_fill);
                } else if (ctx->table.sel_col == 4) {
                    int dir = in->nav_left ? -1 : (in->nav_right ? 1 : 0);
                    if (dir != 0)
                        edited = step_optional_float(&r->pbr_hemi_strength, dir, 0.00f, 1.50f, 0.05f * in->step_mult, inh_hemi);
                } else if (ctx->table.sel_col == 5) {
                    if (in->nav_confirm) {
                        if (is_group_tab) reset_group_row(row_id, view);
                        else              reset_stage_row(row_id, view);
                        ctx->table.dirty = 1;
                    }
                }

                if (edited) {
                    if (view->on_table_edited) view->on_table_edited();
                    ctx->table.dirty = 1;
                }
            }
        }

        /* Mouse wheel scrolling */
        if (!ignore_in && in->wheel_y != 0.0f && ui_input_hit(in, dx, list_y, dw, list_h))
            ctx->table.scroll_target -= in->wheel_y * row_h * 2.5f;
        ctx->table.scroll_target = ui_clampf(ctx->table.scroll_target, 0.0f, max_scroll);
        {
            float k = 1.0f - expf(-18.0f * in->dt);
            ctx->table.scroll_y += (ctx->table.scroll_target - ctx->table.scroll_y) * k;
            if (fabsf(ctx->table.scroll_target - ctx->table.scroll_y) < 0.25f)
                ctx->table.scroll_y = ctx->table.scroll_target;
        }

        if (!in->mouse_down[UI_MOUSE_LEFT]) {
            ctx->table.drag_col    = -1;
            ctx->table.drag_row_id = -1;
        }

        /* ---- Clipped Table Rows ---- */
        ui_gfx_push_clip(dx + 1.0f, list_y, dw - 2.0f, list_h);

        if (vis_count == 0) {
            const char *empty_msg = ui_i18n_ui("table.no_modified",
                                               "No modified stages (all 35 maps inherit weather groups)");
            ui_widget_draw_text_centered_clipped(UI_FONT_BODY, dx + 12.0f * s, list_y + 36.0f * s,
                                                 dw - 24.0f * s, 32.0f * s, 8.0f * s,
                                                 th->text_sub, empty_msg);
        }

        for (i = 0; i < vis_count; i++) {
            float ry = list_y + (float)i * row_h - ctx->table.scroll_y;
            int row_id, grp, is_cur, is_def, is_sel, hov_row;
            gfx_stage_rec_t *r;
            float inh_wat, inh_fill, inh_hemi;
            int inh_fog = 0;

            if (ry + row_h < list_y - 2.0f || ry > list_y + list_h + 2.0f)
                continue;

            row_id = visible_ids[i];
            if (is_group_tab) {
                r        = &view->group_rows[row_id];
                grp      = row_id;
                is_cur   = (row_id == cur_grp);
                is_def   = gfx_stage_prof_group_is_default(row_id, r);
                inh_wat  = (row_id <= 1) ? glb_water_sunny : glb_water_other;
                inh_fill = glb_fill;
                inh_hemi = glb_hemi;
                inh_fog  = r->fog_mode;
            } else {
                const gfx_stage_rec_t *gr;
                float grp_wat_def;
                r        = &view->rows[row_id];
                grp      = view->sky_groups ? (int)view->sky_groups[row_id] : 0;
                is_cur   = (row_id == cur_sid);
                is_def   = gfx_stage_prof_stage_is_default(row_id, r);
                gr       = (view->group_rows && grp >= 0 && (uint32_t)grp < view->group_count)
                           ? &view->group_rows[grp] : NULL;
                grp_wat_def = (grp <= 1) ? glb_water_sunny : glb_water_other;
                inh_wat  = (gr && gr->water_clarity >= 0.0f) ? gr->water_clarity : grp_wat_def;
                inh_fill = (gr && gr->pbr_stage_fill >= 0.0f) ? gr->pbr_stage_fill : glb_fill;
                inh_hemi = (gr && gr->pbr_hemi_strength >= 0.0f) ? gr->pbr_hemi_strength : glb_hemi;
                inh_fog  = gr ? gr->fog_mode : 0;
            }

            is_sel  = (i == ctx->table.sel_row);
            hov_row = !ignore_in &&
                      ui_input_hit(in, dx + 2.0f, ry, dw - sb_w - 8.0f, row_h) &&
                      ui_input_hit(in, dx, list_y, dw, list_h);

            if (hov_row && in->mouse_pressed[UI_MOUSE_LEFT])
                ctx->table.sel_row = i;

            /* Row background */
            if (is_cur) {
                ui_gfx_round_rect_grad(dx + 4.0f * s, ry + 1.0f, dw - sb_w - 14.0f * s, row_h - 2.0f,
                                       4.0f * s, th->accent_hl_top, th->accent_hl_bot, 1.0f, th->accent);
                ui_gfx_round_rect(dx + 4.0f * s, ry + 5.0f * s, 3.0f * s, row_h - 10.0f * s,
                                  1.5f * s, th->accent_bar, 0.0f, 0u);
            } else if (is_sel || hov_row) {
                ui_gfx_rect(dx + 2.0f, ry, dw - sb_w - 10.0f * s, row_h - 1.0f,
                            is_sel ? th->row_focus_bg : th->row_hover_bg);
            } else if (i & 1) {
                ui_gfx_rect(dx + 2.0f, ry, dw - sb_w - 10.0f * s, row_h - 1.0f,
                            ui_color_mul_alpha(th->card_bg, 0.40f));
            }

            /* Modified indicator dot */
            if (!is_def) {
                ui_gfx_round_rect(c_name_x - 5.0f * s, ry + row_h * 0.5f - 3.0f * s,
                                  6.0f * s, 6.0f * s, 3.0f * s, th->accent_bright, 0.0f, 0u);
            }

            /* Col 0: Group Name (Tab 0) OR #ID + Stage Name + Sky-Group Badge (Tab 1) */
            {
                uint32_t dcol = sky_group_dot_color(grp, th);
                ui_gfx_round_rect(c_name_x + 4.0f * s, ry + row_h * 0.5f - 4.0f * s,
                                  8.0f * s, 8.0f * s, 4.0f * s, dcol, 0.0f, 0u);
                if (is_group_tab) {
                    int mcnt = count_stages_in_group(view, row_id);
                    _snprintf(buf, sizeof(buf), "%s (%d)", localized_group_name(row_id, view), mcnt);
                    buf[sizeof(buf) - 1] = '\0';
                    ui_widget_draw_text_left_clipped(UI_FONT_BODY, c_name_x + 16.0f * s, ry,
                                                     c_name_w - 22.0f * s, row_h,
                                                     is_cur ? th->accent_bright : th->text_main, buf);
                } else {
                    const char *sname = ui_i18n_stage_name(row_id,
                                                           view->stage_names ? view->stage_names[row_id] : "Unknown");
                    float tag_w = 34.0f * s;
                    float name_w = c_name_w - 16.0f * s - tag_w - 8.0f * s;
                    if (name_w < 40.0f * s) name_w = 40.0f * s;
                    _snprintf(buf, sizeof(buf), "#%02d %s", row_id, sname);
                    buf[sizeof(buf) - 1] = '\0';
                    ui_widget_draw_text_left_clipped(UI_FONT_BODY, c_name_x + 16.0f * s, ry,
                                                     name_w, row_h,
                                                     is_cur ? th->accent_bright : th->text_main, buf);
                    _snprintf(buf, sizeof(buf), "G%d", grp);
                    buf[sizeof(buf) - 1] = '\0';
                    ui_widget_draw_text_centered_clipped(UI_FONT_SMALL,
                                                         c_name_x + 16.0f * s + name_w + 2.0f * s,
                                                         ry, tag_w, row_h, 2.0f * s, dcol, buf);
                }
            }

            /* Col 1: Fog Mode pill */
            {
                float bx = c_fog_x;
                float bw = c_fog_w - 10.0f * s;
                float bh = 24.0f * s;
                float by = ry + (row_h - bh) * 0.5f;
                int focused_cell = is_sel && (ctx->table.sel_col == 0);
                int hov = !ignore_in && ui_input_hit(in, bx, by, bw, bh) && ui_input_hit(in, dx, list_y, dw, list_h);
                const char *flbl;
                uint32_t bg, bd, fg;

                if (!is_group_tab && r->fog_mode < 0) {
                    flbl = ui_i18n_ui("table.inherit", "Auto");
                    bg = th->ctrl_bg;
                    bd = focused_cell ? th->accent_bright : (hov ? th->accent : th->ctrl_border);
                    fg = inh_fog ? ui_color_mul_alpha(th->badge_live, 0.72f) : th->text_sub;
                } else if (r->fog_mode > 0) {
                    flbl = ui_i18n_ui("table.fog_custom", "Custom");
                    bg = ui_color_with_alpha(th->badge_live, 54u);
                    bd = focused_cell ? th->accent_bright : (hov ? th->accent : th->badge_live);
                    fg = th->badge_live;
                } else {
                    flbl = ui_i18n_ui("table.fog_vanilla", "Vanilla");
                    bg = th->ctrl_bg;
                    bd = focused_cell ? th->accent_bright : (hov ? th->accent : th->ctrl_border);
                    fg = th->text_main;
                }

                ui_gfx_round_rect(bx, by, bw, bh, bh * 0.5f, bg, 1.0f, bd);
                ui_widget_draw_text_centered_clipped(UI_FONT_SMALL, bx, by, bw, bh, 4.0f * s, fg, flbl);

                if (hov && in->mouse_pressed[UI_MOUSE_LEFT]) {
                    ctx->table.sel_row = i;
                    ctx->table.sel_col = 0;
                    if (is_group_tab)
                        r->fog_mode = r->fog_mode ? 0 : 1;
                    else
                        r->fog_mode = (r->fog_mode == -1) ? 1 : (r->fog_mode == 1 ? 0 : -1);
                    if (view->on_table_edited) view->on_table_edited();
                    ctx->table.dirty = 1;
                } else if (hov && !is_group_tab && in->mouse_pressed[UI_MOUSE_RIGHT]) {
                    ctx->table.sel_row = i;
                    ctx->table.sel_col = 0;
                    if (r->fog_mode != -1) {
                        r->fog_mode = -1;
                        if (view->on_table_edited) view->on_table_edited();
                        ctx->table.dirty = 1;
                    }
                }
            }

            /* Col 2: Clarity Preset pill (-1=Auto, 0=Classic, 1=Clarity) */
            {
                float bx = c_cl_x;
                float bw = c_cl_w - 10.0f * s;
                float bh = 24.0f * s;
                float by = ry + (row_h - bh) * 0.5f;
                int focused_cell = is_sel && (ctx->table.sel_col == 1);
                int hov = !ignore_in && ui_input_hit(in, bx, by, bw, bh) && ui_input_hit(in, dx, list_y, dw, list_h);
                const char *clbl;
                uint32_t bg, bd, fg;

                if (r->clarity_preset < 0) {
                    clbl = ui_i18n_ui("table.auto", "Auto");
                    bg = th->ctrl_bg;
                    bd = focused_cell ? th->accent_bright : (hov ? th->accent : th->ctrl_border);
                    fg = th->text_sub;
                } else if (r->clarity_preset > 0) {
                    clbl = ui_i18n_ui("table.cl_clarity", "Clarity");
                    bg = ui_color_with_alpha(th->accent, 48u);
                    bd = focused_cell ? th->accent_bright : (hov ? th->accent : th->accent);
                    fg = th->accent_bright;
                } else {
                    clbl = ui_i18n_ui("table.cl_classic", "Classic");
                    bg = th->ctrl_bg;
                    bd = focused_cell ? th->accent_bright : (hov ? th->accent : th->ctrl_border);
                    fg = th->text_main;
                }

                ui_gfx_round_rect(bx, by, bw, bh, bh * 0.5f, bg, 1.0f, bd);
                ui_widget_draw_text_centered_clipped(UI_FONT_SMALL, bx, by, bw, bh, 4.0f * s, fg, clbl);

                if (hov && in->mouse_pressed[UI_MOUSE_LEFT]) {
                    ctx->table.sel_row = i;
                    ctx->table.sel_col = 1;
                    r->clarity_preset = (r->clarity_preset == -1) ? 1 : (r->clarity_preset == 1 ? 0 : -1);
                    if (view->on_table_edited) view->on_table_edited();
                    ctx->table.dirty = 1;
                } else if (hov && in->mouse_pressed[UI_MOUSE_RIGHT]) {
                    ctx->table.sel_row = i;
                    ctx->table.sel_col = 1;
                    if (r->clarity_preset != -1) {
                        r->clarity_preset = -1;
                        if (view->on_table_edited) view->on_table_edited();
                        ctx->table.dirty = 1;
                    }
                }
            }

            /* Col 3: Water Clarity slider (0.05..20.0, <0 = Auto) */
            if (draw_table_slider(ctx, i, row_id, 2, c_wat_x, ry, c_wat_w, row_h,
                                  dx, list_y, dw, list_h, is_sel,
                                  &r->water_clarity, 0.05f, 20.0f, 0.05f, inh_wat)) {
                if (view->on_table_edited) view->on_table_edited();
                ctx->table.dirty = 1;
            }

            /* Col 4: PBR Anti-Solar Backlight Fill slider (0.00..1.50, <0 = Auto) */
            if (draw_table_slider(ctx, i, row_id, 3, c_fill_x, ry, c_fill_w, row_h,
                                  dx, list_y, dw, list_h, is_sel,
                                  &r->pbr_stage_fill, 0.00f, 1.50f, 0.02f, inh_fill)) {
                if (view->on_table_edited) view->on_table_edited();
                ctx->table.dirty = 1;
            }

            /* Col 5: PBR Hemisphere Ambient Strength slider (0.00..1.50, <0 = Auto) */
            if (draw_table_slider(ctx, i, row_id, 4, c_hemi_x, ry, c_hemi_w, row_h,
                                  dx, list_y, dw, list_h, is_sel,
                                  &r->pbr_hemi_strength, 0.00f, 1.50f, 0.02f, inh_hemi)) {
                if (view->on_table_edited) view->on_table_edited();
                ctx->table.dirty = 1;
            }

            /* Col 6: Per-row Reset button */
            if (c_rst_w >= 40.0f * s) {
                float bh = 22.0f * s;
                float by = ry + (row_h - bh) * 0.5f;
                if (draw_mini_btn(ctx, c_rst_x, by, c_rst_w, bh,
                                  ui_i18n_ui("common.reset", "Reset"), 0, is_def) &&
                    ui_input_hit(in, dx, list_y, dw, list_h)) {
                    if (is_group_tab) reset_group_row(row_id, view);
                    else              reset_stage_row(row_id, view);
                    ctx->table.dirty = 1;
                }
            }
        }

        ui_gfx_pop_clip();

        /* Scrollbar indicator */
        if (max_scroll > 0.5f) {
            float sb_x = dx + dw - pad - sb_w + 2.0f * s;
            float thumb_h = (list_h / ((float)vis_count * row_h)) * list_h;
            float thumb_y;
            if (thumb_h < 24.0f * s) thumb_h = 24.0f * s;
            thumb_y = list_y + (ctx->table.scroll_y / max_scroll) * (list_h - thumb_h);
            ui_gfx_round_rect(sb_x, list_y + 2.0f * s, 6.0f * s, list_h - 4.0f * s,
                              3.0f * s, th->ctrl_bg, 0.0f, 0u);
            ui_gfx_round_rect(sb_x, thumb_y, 6.0f * s, thumb_h,
                              3.0f * s, th->accent, 0.0f, 0u);
        }
    }

    /* ---- Footer Hints ---- */
    ui_gfx_rect(dx + 1.0f, dy + dh - ftr_h, dw - 2.0f, 1.0f, th->divider);
    {
        const char *hint = (in->active_mode == UI_INPUT_MODE_PAD)
            ? ui_i18n_ui("table.hint_pad", "[D-Pad] Row   [LB/RB] Column   [A/L/R] Edit   [X] Reset Row   [B] Close")
            : ui_i18n_ui("table.hint_kbm", "[Wheel/Arrows] Row   [Tab] Column   [Click/Drag] Edit   [R-Click] Auto   [Del] Reset   [Esc] Close");
        ui_widget_draw_text_left_clipped(UI_FONT_SMALL, dx + 16.0f * s,
                                         dy + dh - ftr_h, dw - 32.0f * s, ftr_h,
                                         th->text_sub, hint);
    }
}
