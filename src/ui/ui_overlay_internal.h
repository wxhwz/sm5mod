/* ============================================================================
 * ui_overlay_internal.h - Phase 7D GUI Mid-Layer Contract (Shared by 7D & 7E)
 *
 * Enforces the three architectural contracts from PHASE7_MENU_PLAN.md §2.5:
 *   1. Single-Pass Fixed-Row Layout (card header 36*s, param row 38*s,
 *      expanded COLOR3 +84*s, readonly telemetry 28*s, card gap 12*s;
 *      viewport culling skips draw & glyph rasterization off-screen).
 *   2. Dual DrawList (UI_LAYER_BASE + UI_LAYER_POPUP) & Z-Order Hit Blocking
 *      (when any popup/drawer is active, base hover/click/wheel is blocked;
 *      outside click or Esc/B dismisses popup and consumes the event).
 *      Preview-fade contract: UI_LAYER_BASE and all menu popups/drawers/
 *      tooltips on UI_LAYER_POPUP must call ui_gfx_set_global_alpha(
 *      ctx->global_alpha); Toast and PerfHUD stay at 1.0f. ui_overlay_gfx.c
 *      does NOT apply a second per-layer alpha multiplier.
 *   3. 5-Zone Focus Model + Depth-4 Focus Stack + Auto Scroll-Into-View.
 * ============================================================================ */
#ifndef UI_OVERLAY_INTERNAL_H
#define UI_OVERLAY_INTERNAL_H

#include "sm5_core.h"
#include "core/sm5_param.h"
#include "ui/ui_overlay_gfx.h"
#include "ui/ui_overlay_font.h"
#include "ui/ui_overlay_input.h"
#include "ui/ui_i18n.h"

/* ---- Theme IDs (§2.2: Ink & Bronze / Obsidian Blue / Parchment Light) ---- */
typedef enum ui_theme_id_e {
    UI_THEME_INK_GOLD        = 0,
    UI_THEME_OBSIDIAN_BLUE   = 1,
    UI_THEME_PARCHMENT_LIGHT = 2,
    UI_THEME_COUNT           = 3
} ui_theme_id_t;

typedef struct ui_theme_s {
    const char *id_name;
    uint32_t scrim;
    uint32_t panel_bg;
    uint32_t panel_border;
    uint32_t sidebar_bg;
    uint32_t card_bg;
    uint32_t card_border;
    uint32_t card_hdr_bg;
    uint32_t row_hover_bg;
    uint32_t row_focus_bg;
    uint32_t ctrl_bg;
    uint32_t ctrl_hover_bg;
    uint32_t ctrl_focus_bg;
    uint32_t ctrl_border;
    uint32_t accent;
    uint32_t accent_bright;
    uint32_t accent_bar;
    uint32_t accent_hl_top;
    uint32_t accent_hl_bot;
    uint32_t accent_text;      /* High-contrast label color on filled accent controls */
    uint32_t badge_live;
    uint32_t badge_stage;
    uint32_t badge_restart;
    uint32_t badge_env;
    uint32_t badge_conflict;
    uint32_t text_main;
    uint32_t text_sub;
    uint32_t text_dim;
    uint32_t text_locked;
    uint32_t shadow;
    uint32_t divider;
    uint32_t popup_bg;
    uint32_t popup_border;
    uint32_t tooltip_bg;
    uint32_t toast_bg;
} ui_theme_t;

/* ---- Fixed-Row Layout Constants (multiplied by scale) ---- */
#define UI_ROW_CARD_HDR_H   36.0f
#define UI_ROW_PARAM_H      38.0f
#define UI_ROW_COLOR3_EXT_H 84.0f
#define UI_ROW_TELEMETRY_H  28.0f
#define UI_CARD_GAP_H       12.0f
#define UI_CARD_PAD_X       14.0f
#define UI_CARD_PAD_Y       6.0f

/* ---- Stable Widget ID Namespaces ---- */
#define UI_WID_NONE           0u
#define UI_WID_PARAM_BASE     0x10000u
#define UI_WID_CARD_BASE      0x20000u
#define UI_WID_FIXED_BASE     0x30000u

#define UI_WID_PARAM(idx)     (UI_WID_PARAM_BASE + (uint32_t)(idx))
#define UI_WID_CARD(id)       (UI_WID_CARD_BASE  + (uint32_t)(id))

/* ---- 5-Zone Focus Model + Depth-4 Focus Stack (§2.5.3) ---- */
typedef enum ui_focus_zone_e {
    UI_ZONE_TOPBAR  = 0,
    UI_ZONE_SIDEBAR = 1,
    UI_ZONE_CONTENT = 2,
    UI_ZONE_FOOTER  = 3,
    UI_ZONE_POPUP   = 4
} ui_focus_zone_t;

#define UI_FOCUS_STACK_MAX 4

typedef struct ui_focus_frame_s {
    ui_focus_zone_t zone;
    uint32_t        wid;
    float           scroll_y;
    float           scroll_target;
} ui_focus_frame_t;

/* ---- Active Popup Kinds (§2.5.2) ---- */
typedef enum ui_popup_kind_e {
    UI_POPUP_NONE            = 0,
    UI_POPUP_ENUM_DROPDOWN   = 1,
    UI_POPUP_NUM_EDIT        = 2,
    UI_POPUP_CONFLICT_PROMPT = 3,
    UI_POPUP_STAGE_TABLE     = 4
} ui_popup_kind_t;

/* ---- Single-Pass Scrollable Layout State (§2.5.1) ---- */
typedef struct ui_layout_s {
    float view_x;
    float view_y;
    float view_w;
    float view_h;
    float scroll_y;         /* Animated current scroll offset */
    float scroll_target;    /* Target scroll offset (eased each frame) */
    float cursor_y;         /* Content-space Y cursor (0 at top of content) */
    float content_h;        /* Last completed frame total content height */
    float scale;
    int   scrollbar_dragging;
    float scrollbar_grab_y;
    float scrollbar_grab_scroll;
} ui_layout_t;

/* ---- Deferred Tooltip Request (rendered on UI_LAYER_POPUP with edge flip) ---- */
typedef struct ui_tooltip_req_s {
    int         active;
    float       anchor_x;
    float       anchor_y;
    float       anchor_w;
    float       anchor_h;
    char        title[128];
    char        body[384];
    char        extra[160];   /* Optional dependency / conflict / ENV note */
    uint32_t    extra_col;
} ui_tooltip_req_t;

/* ---- Stage Table Drawer State (owned by ui_overlay_table.c) ---- */
struct gfx_stage_table_view_s;

typedef struct ui_table_state_s {
    int                           open;
    struct gfx_stage_table_view_s *view;
    int                           tab_mode;       /* 0=WeatherGroups(11), 1=PerStage(35) */
    int                           sort_mode;      /* 0=ID, 1=SkyGroup, 2=ModifiedOnly (PerStage tab) */
    int                           sel_row;        /* Index into visible_ids[] */
    int                           sel_col;        /* 0=Fog, 1=Clarity, 2=Water, 3=PbrFill, 4=PbrHemi, 5=Reset */
    float                         scroll_y;
    float                         scroll_target;
    int                           drag_col;       /* -1=none, 2=Water, 3=PbrFill, 4=PbrHemi */
    int                           drag_row_id;    /* group_id or stage_id being dragged */
    int                           dirty;          /* 1 if edited since last save */
} ui_table_state_t;

/* ---- Param Edit Notification Callback (for dirty / restart tracking) ---- */
typedef void (*ui_param_edited_cb_t)(const sm5_param_t *p, void *user_data);

/* ---- Unified Overlay UI Context ---- */
typedef struct ui_ctx_s {
    const ui_input_frame_t *in;
    const ui_theme_t       *theme;
    int                     theme_id;
    uint32_t                bb_w;
    uint32_t                bb_h;
    float                   scale;
    float                   opacity;
    float                   global_alpha;
    float                   caret_blink;

    /* Single-pass content layout */
    ui_layout_t             lay;

    /* 5-zone focus + depth-4 stack */
    ui_focus_zone_t         focus_zone;
    uint32_t                focus_wid;
    ui_focus_frame_t        focus_stack[UI_FOCUS_STACK_MAX];
    int                     focus_stack_depth;

    /* Linear content-zone focus traversal (rebuilt every frame in single pass) */
    uint32_t                nav_first_wid;
    uint32_t                nav_first_vis_wid;
    uint32_t                nav_last_wid;
    uint32_t                nav_prev_wid;
    uint32_t                nav_next_wid;
    int                     nav_seen_focus;
    float                   nav_focus_y;
    float                   nav_focus_h;
    int                     nav_need_scroll;

    /* Interactive widget transient states */
    uint32_t                slider_drag_wid;
    uint32_t                color_expanded_wid;
    int                     color_drag_ch;        /* -1 none, 0=R, 1=G, 2=B */
    int                     color_focus_ch;       /* 0=R, 1=G, 2=B for KBM/Pad editing */
    uint32_t                text_edit_wid;
    char                    text_edit_buf[256];
    const sm5_param_t      *text_edit_param;
    int                     text_edit_seen_this_frame;
    uint32_t                hk_owner_wid;
    const sm5_param_t      *hk_param;

    /* Active modal / semi-modal popup (§2.5.2) */
    ui_popup_kind_t         popup_kind;
    uint32_t                popup_owner_wid;
    int                     popup_just_opened;    /* Skip input on the opening frame */
    int                     popup_consumed_input; /* Consumed click/Esc this frame */
    float                   popup_anchor_x;
    float                   popup_anchor_y;
    float                   popup_anchor_w;
    float                   popup_anchor_h;

    /* Enum dropdown popup state */
    const sm5_param_t      *dd_param;
    int                     dd_sel_idx;
    float                   dd_scroll_y;

    /* Exact numeric input popup state */
    const sm5_param_t      *num_param;
    char                    num_buf[64];
    int                     num_select_all;

    /* Mutual-exclusion conflict switch prompt state */
    const sm5_param_t      *conflict_target;
    const sm5_param_t      *conflict_other;
    int                     conflict_target_val;  /* Desired non-zero value for target */
    int                     conflict_sel_btn;     /* 0=Switch, 1=Cancel */

    /* 35-stage interactive table drawer */
    ui_table_state_t        table;

    /* Deferred tooltip */
    ui_tooltip_req_t        tooltip;

    /* Callbacks */
    ui_param_edited_cb_t    on_param_edited;
    void                   *on_param_edited_user;
} ui_ctx_t;

/* ---- Inline Layout & Z-Order Helpers ---- */
static inline int ui_ctx_base_input_blocked(const ui_ctx_t *ctx)
{
    return (ctx->popup_kind != UI_POPUP_NONE) ||
           (ctx->popup_consumed_input != 0) ||
           (ctx->text_edit_wid != UI_WID_NONE) ||
           ui_input_is_hotkey_capturing();
}

static inline int ui_layout_alloc_row(ui_layout_t *lay, float row_h,
                                      float *out_screen_y, float *out_content_y)
{
    float cy = lay->cursor_y;
    float sy = lay->view_y + cy - lay->scroll_y;
    lay->cursor_y += row_h;
    if (out_screen_y)  *out_screen_y  = sy;
    if (out_content_y) *out_content_y = cy;
    return (sy + row_h >= lay->view_y - 4.0f && sy <= lay->view_y + lay->view_h + 4.0f);
}

static inline float ui_clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

#endif /* UI_OVERLAY_INTERNAL_H */
