/* ============================================================================
 * ui_overlay.c - In-Game Mod Overlay Menu (Phase 7E Full 9-Category Assembly)
 *
 * Features:
 *   - 9-category sidebar covering all 35 INI sections (+ fallback for future
 *     sections), Basic / Advanced (SM5_PF_ADVANCED) view toggle, and live
 *     multi-token fuzzy + offline pinyin ([SearchIndex]) search (Ctrl+F).
 *   - Overview live telemetry card (FPS, frametime, 1% low, BackBuffer size,
 *     render mode Native/MSAA/DLAA, active battle stage, HD status, EXE lang)
 *     and 5 one-click presets (config/presets/{default,ultra,balanced,
 *     performance,vanilla_plus}.ini) with live exact-match highlighting.
 *   - In-memory snapshot + two-phase transactional rollback (Discard) & atomic
 *     Save (sm5mod.ini full or sm5mod.local.ini Diff + stage_profiles.ini).
 *   - Optional top-right compact performance HUD (Overlay.PerfHud: Off / FPS /
 *     Compact + 120-frame frametime graph) with automatic Toast avoidance.
 *   - Strict 0.00 ms idle overhead when closed, PerfHud=0, GamepadToggle=0,
 *     and no toast is active (d3d_hub_set_overlay_cb(NULL)).
 * ============================================================================ */
#include "ui/ui_overlay.h"
#include "ui/ui_overlay_internal.h"
#include "ui/ui_overlay_widgets.h"
#include "ui/ui_overlay_table.h"
#include "d3d/d3d_hub.h"
#include "d3d/d3d_scene_pipe.h"
#include "gfx/stage_profile.h"
#include "hd/hd_vfs.h"
#include "vfs/vfs_portpak.h"
#include "content/content_menghuo.h"
#include "addr/sm5_exe_detect.h"
#include "platform/win_input.h"
#include "core/sm5_config.h"
#include "core/sm5_log.h"
#include "core/sm5_param.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Fixed Widget IDs for Main Menu Chrome ---- */
#define UI_WID_SEARCH_BOX     (UI_WID_FIXED_BASE + 1u)
#define UI_WID_SEARCH_CLEAR   (UI_WID_FIXED_BASE + 2u)
#define UI_WID_ADV_TOGGLE     (UI_WID_FIXED_BASE + 3u)
#define UI_WID_LANG_CYCLE     (UI_WID_FIXED_BASE + 4u)
#define UI_WID_BTN_SAVE       (UI_WID_FIXED_BASE + 10u)
#define UI_WID_BTN_DISCARD    (UI_WID_FIXED_BASE + 11u)
#define UI_WID_BTN_RESTORE    (UI_WID_FIXED_BASE + 12u)
#define UI_WID_PRESET_BASE    (UI_WID_FIXED_BASE + 20u)
#define UI_WID_SIDEBAR_BASE   (UI_WID_FIXED_BASE + 40u)

/* ---- Enum Labels ---- */
static const char *const k_theme_enum_names[] = {
    "Ink & Bronze",
    "Obsidian Blue",
    "Parchment Light"
};

static const char *const k_perf_hud_enum_names[] = {
    "Off",
    "FPS Only",
    "Compact + Graph"
};

/* ---- Configurable Parameters ([Overlay]) ---- */
static struct {
    uint32_t toggle_hotkey;
    int      gamepad_toggle;
    char     language[32];
    int      theme;
    float    ui_scale;
    float    opacity;
    float    peek_opacity;
    int      perf_hud;
} g_ov_cfg = {
    VK_INSERT, /* Default: Insert */
    0,         /* Default: 0 (zero idle overhead when closed) */
    "auto",    /* Default: auto-detect from EXE profile / Windows UI lang */
    0,         /* Default: 0 = Ink & Bronze */
    1.75f,
    0.50f,
    0.00f,     /* Default: 0.00 = completely hidden while holding Alt/L3 */
    0          /* Default: 0 = Off (zero idle overhead when closed) */
};

static void sync_present_cb(void);

static float compute_clamped_peek_opacity(float opacity, float peek_opacity)
{
    float max_peek = floorf((opacity - 0.05f) * 100.0f + 0.5f) * 0.01f;
    if (max_peek < 0.0f) max_peek = 0.0f;
    if (max_peek > 0.95f) max_peek = 0.95f;
    if (peek_opacity < 0.0f) return 0.0f;
    if (peek_opacity > max_peek) return max_peek;
    return peek_opacity;
}

static void clamp_peek_below_opacity(void)
{
    g_ov_cfg.peek_opacity = compute_clamped_peek_opacity(g_ov_cfg.opacity, g_ov_cfg.peek_opacity);
}

static void on_overlay_opacity_changed(const sm5_param_t *p)
{
    (void)p;
    clamp_peek_below_opacity();
}

static void on_overlay_param_changed(const sm5_param_t *p)
{
    (void)p;
    sync_present_cb();
}

static void on_overlay_language_changed(const sm5_param_t *p)
{
    (void)p;
    ui_i18n_request_language(g_ov_cfg.language);
}

static const sm5_param_t k_overlay_params[] = {
    { "Overlay", "ToggleHotkey", "SM5MOD_MENU_KEY", "Menu Toggle Hotkey",
      "Packed hotkey (mods<<16)|vk to open/close the in-game mod menu (default 0x2D = Insert)",
      SM5_PARAM_HOTKEY, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ov_cfg.toggle_hotkey, 0,
      (double)VK_INSERT, 0.0, (double)0x0007FFFFu, 1.0, NULL, NULL, 0,
      "Modules.Overlay", NULL, NULL },
    { "Overlay", "GamepadToggle", "SM5MOD_MENU_PAD_TOGGLE", "Gamepad Combo Toggle (LB+RB+Back)",
      "Allow opening/closing the menu with LB+RB+Back on an XInput controller (0 = zero closed polling)",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ov_cfg.gamepad_toggle, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0,
      "Modules.Overlay", NULL, on_overlay_param_changed },
    { "Overlay", "Language", "SM5MOD_MENU_LANG", "Menu Language",
      "Language pack code in config/lang/*.ini (auto = system OS language, en-US, zh-CN, zh-TW, ...)",
      SM5_PARAM_STRING, SM5_APPLY_LIVE, SM5_PF_NONE, g_ov_cfg.language, sizeof(g_ov_cfg.language),
      0.0, 0.0, 0.0, 0.0, "auto", NULL, 0,
      "Modules.Overlay", NULL, on_overlay_language_changed },
    { "Overlay", "Theme", "SM5MOD_MENU_THEME", "Color Theme",
      "In-game overlay visual theme (Ink & Bronze / Obsidian Blue / Parchment Light)",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ov_cfg.theme, 0,
      0.0, 0.0, 2.0, 1.0, NULL, k_theme_enum_names, 3,
      "Modules.Overlay", NULL, NULL },
    { "Overlay", "UiScale", "SM5MOD_MENU_SCALE", "Menu UI Scale",
      "Additional UI scale multiplier on top of automatic BackBuffer scaling (0.50 - 2.50)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ov_cfg.ui_scale, 0,
      1.75, 0.50, 2.50, 0.05, NULL, NULL, 0,
      "Modules.Overlay", NULL, NULL },
    { "Overlay", "Opacity", "SM5MOD_MENU_OPACITY", "Menu Opacity",
      "Main panel background opacity (0.25 - 1.00)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ov_cfg.opacity, 0,
      0.50, 0.25, 1.00, 0.05, NULL, NULL, 0,
      "Modules.Overlay", NULL, on_overlay_opacity_changed },
    { "Overlay", "PeekOpacity", "SM5MOD_MENU_PEEK_OPACITY", "Alt/L3 Peek Opacity",
      "Menu opacity while holding Alt/L3 for live preview (0.00 = completely hidden; always stays below Menu Opacity)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ov_cfg.peek_opacity, 0,
      0.00, 0.00, 0.95, 0.05, NULL, NULL, 0,
      "Modules.Overlay", NULL, on_overlay_opacity_changed },
    { "Overlay", "PerfHud", "SM5MOD_PERF_HUD", "Compact Performance HUD",
      "Top-right performance overlay (Off = 0.00ms idle overhead, FPS Only, or Compact + Frametime Graph)",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ov_cfg.perf_hud, 0,
      0.0, 0.0, 2.0, 1.0, NULL, k_perf_hud_enum_names, 3,
      "Modules.Overlay", NULL, on_overlay_param_changed }
};

/* ---- 9-Category Sidebar Definition (Covers all 35 INI Sections) ---- */
#define OV_CAT_COUNT      9
#define OV_MAX_SECS_CAT   8
#define OV_MAX_CARDS      96

typedef struct ov_category_s {
    const char *i18n_key;
    const char *fallback_name;
    const char *sections[OV_MAX_SECS_CAT];
    int         sec_count;
} ov_category_t;

static const ov_category_t k_categories[OV_CAT_COUNT] = {
    { "tab.overview", "Overview & Presets",
      { "General", "Crash", "Modules" }, 3 },
    { "tab.display",  "Display & HUD",
      { "Platform", "D3D", "Display", "HUD", "Screenshot" }, 5 },
    { "tab.scene",    "Scene & Units",
      { "Scene", "Pools", "Unit" }, 3 },
    { "tab.lighting", "Lighting & Fog",
      { "Shadow", "Fog", "Lighting", "StageProfile" }, 4 },
    { "tab.postfx",   "PostFX & Water",
      { "AntiAliasing", "Upscale", "HDR", "PBR", "Water", "Depth" }, 6 },
    { "tab.hd",       "HD Textures",
      { "HD" }, 1 },
    { "tab.fps",      "FPS & Perf",
      { "FPS", "Perf", "Fixes", "FastLoad" }, 4 },
    { "tab.media",    "Audio & Video",
      { "Audio", "BGM", "Voice", "SE", "Video", "Pacing" }, 6 },
    { "tab.content",  "Content & Menu",
      { "Content", "VFS", "Overlay" }, 3 }
};

typedef struct ov_preset_def_s {
    const char *file_stem;
    const char *i18n_key;
    const char *fallback_label;
    const char *tip_key;
    const char *tip_fallback;
} ov_preset_def_t;

#define OV_PRESET_COUNT 4

static const ov_preset_def_t k_presets[OV_PRESET_COUNT] = {
    { "ultra",        "preset.ultra",        "Ultra",
      "preset.ultra.tip",        "Default max fidelity: 4x MSAA, 4K PCSS dual-cascade shadows, 150k draw distance, 1024 unit cap, GTAO + contact shadows, PBR, physical water (14-step SSR) & HD assets (sun shafts & experimental HDR/DLSS/DOF off)" },
    { "balanced",     "preset.balanced",     "Balanced",
      "preset.balanced.tip",     "Recommended quality/performance balance: 150k draw distance (60k tree fade), 2K dual-cascade PCSS shadows, 512 unit cap, GTAO + contact shadows & custom fog (MSAA, PBR, physical water, HD textures & experimental off)" },
    { "performance",  "preset.performance",  "Performance",
      "preset.performance.tip",  "High FPS: disables MSAA, GTAO, PBR, physical water & HD textures while keeping 60k draw distance, 16x AF, 1K shadows, high unit LOD & bugfixes" },
    { "vanilla_plus", "preset.vanilla_plus", "Vanilla+",
      "preset.vanilla_plus.tip", "Authentic original visuals (vanilla fog, draw distance, shadows, unit cap, RT & textures) with modern resolution, ultrawide HUD, high-FPS, audio & bugfixes" }
};

/* ---- Runtime Synchronization State ---- */
static struct {
    volatile LONG installed;
    volatile LONG open;
    volatile LONG shutting_down;
    volatile LONG reset_transient;

    SRWLOCK       cb_lock;
    SRWLOCK       toast_lock;
    char          toast_msg[256];
    DWORD         toast_expire_ms;
    volatile LONG toast_active;
    volatile LONG boot_warn_pending;
} g_ov;

/* ---- In-Memory Snapshot for Transactional Save / Two-Phase Discard (§1.3) ---- */
typedef struct ov_param_snap_s {
    uint8_t  valid;
    int      i_val;
    float    f_val;
    uint32_t u_val;
    float    c_val[3];
    char     s_val[256];
} ov_param_snap_t;

typedef struct ov_snapshot_s {
    ov_param_snap_t *entries;
    uint32_t         count;
    int              captured;
    int              has_group_snap;
    int              has_stage_snap;
    gfx_stage_rec_t  group_rows[GFX_STAGE_GROUP_MAX];
    gfx_stage_rec_t  stage_rows[GFX_STAGE_COUNT];
} ov_snapshot_t;

/* ---- Frametime Ring Buffer for Overview & Compact Performance HUD ---- */
#define OV_FT_HIST_LEN 120

typedef struct ov_perf_state_s {
    LARGE_INTEGER qpc_freq;
    LARGE_INTEGER last_qpc;
    int           have_last;
    float         ft_ms[OV_FT_HIST_LEN];
    int           ft_head;
    int           ft_count;
    float         cur_fps;
    float         cur_ms;
    float         low1_fps;
} ov_perf_state_t;

/* ---- Cached Preset Entries for Live Exact-Match Highlighting ---- */
typedef struct ov_preset_kv_s {
    const sm5_param_t *param;
    int                i_val;
    float              f_val;
    uint32_t           u_val;
    float              c_val[3];
    char               s_val[256];
} ov_preset_kv_t;

typedef struct ov_preset_cache_s {
    int             loaded;
    ov_preset_kv_t *entries;
    uint32_t        count;
    uint32_t        cap;
} ov_preset_cache_t;

/* ---- Render-Thread Menu State ---- */
static ui_ctx_t          g_ui_ctx;
static ov_snapshot_t     g_snap;
static ov_perf_state_t   g_perf;
static ov_preset_cache_t g_presets[OV_PRESET_COUNT];
static int               g_presets_need_reload = 1;

static struct {
    int   active_cat;
    int   show_advanced;
    int   card_collapsed[OV_MAX_CARDS];
    float fade_alpha;
    char  search_buf[128];
    int   search_focused;
    int   last_applied_preset;
} g_menu = {
    0,
    0,
    { 0 },
    1.0f,
    "",
    0,
    -1
};

static void on_overlay_present(void *id3d_dev, void *ksg_dev);

static void sync_present_cb(void)
{
    int need;
    if (!InterlockedCompareExchange(&g_ov.installed, 0, 0))
        return;

    AcquireSRWLockExclusive(&g_ov.cb_lock);
    need = (InterlockedCompareExchange(&g_ov.open, 0, 0) != 0) ||
           (InterlockedCompareExchange(&g_ov.toast_active, 0, 0) != 0) ||
           (InterlockedCompareExchange(&g_ov.boot_warn_pending, 0, 0) != 0) ||
           (g_ov_cfg.gamepad_toggle != 0) ||
           (g_ov_cfg.perf_hud != 0);
    if (InterlockedCompareExchange(&g_ov.shutting_down, 0, 0) != 0)
        need = 0;
    d3d_hub_set_overlay_cb(need ? on_overlay_present : NULL);
    ReleaseSRWLockExclusive(&g_ov.cb_lock);
}

/* ============================================================================
 * 1. Frametime Sampling & Compact Top-Right Performance HUD
 * ============================================================================ */
static void perf_reset(void)
{
    g_perf.have_last = 0;
    g_perf.ft_head   = 0;
    g_perf.ft_count  = 0;
    g_perf.cur_fps   = 0.0f;
    g_perf.cur_ms    = 0.0f;
    g_perf.low1_fps  = 0.0f;
}

static void perf_sample_frame(void)
{
    LARGE_INTEGER now;
    double dt_ms;
    int i, n, avg_n;
    float sum_ms = 0.0f;
    float max1 = 0.0f, max2 = 0.0f;

    if (g_perf.qpc_freq.QuadPart == 0)
        QueryPerformanceFrequency(&g_perf.qpc_freq);

    QueryPerformanceCounter(&now);
    if (!g_perf.have_last) {
        g_perf.last_qpc  = now;
        g_perf.have_last = 1;
        return;
    }

    dt_ms = (g_perf.qpc_freq.QuadPart > 0)
          ? ((double)(now.QuadPart - g_perf.last_qpc.QuadPart) * 1000.0 / (double)g_perf.qpc_freq.QuadPart)
          : 16.67;
    g_perf.last_qpc = now;

    /* Ignore huge stalls (menu/HUD was previously off or alt-tabbed) */
    if (dt_ms < 0.05 || dt_ms > 500.0)
        return;

    g_perf.ft_ms[g_perf.ft_head] = (float)dt_ms;
    g_perf.ft_head = (g_perf.ft_head + 1) % OV_FT_HIST_LEN;
    if (g_perf.ft_count < OV_FT_HIST_LEN)
        g_perf.ft_count++;

    /* Smooth average over most recent 24 frames */
    avg_n = (g_perf.ft_count < 24) ? g_perf.ft_count : 24;
    for (i = 0; i < avg_n; i++) {
        int idx = (g_perf.ft_head - 1 - i + OV_FT_HIST_LEN) % OV_FT_HIST_LEN;
        sum_ms += g_perf.ft_ms[idx];
    }
    if (avg_n > 0) {
        g_perf.cur_ms  = sum_ms / (float)avg_n;
        g_perf.cur_fps = (g_perf.cur_ms > 0.05f) ? (1000.0f / g_perf.cur_ms) : 0.0f;
    }

    /* Approximate 1% low from the 2 slowest frames in the 120-frame window */
    n = g_perf.ft_count;
    for (i = 0; i < n; i++) {
        float v = g_perf.ft_ms[i];
        if (v >= max1) {
            max2 = max1;
            max1 = v;
        } else if (v > max2) {
            max2 = v;
        }
    }
    if (n >= 4) {
        float slow_ms = (max2 > 0.05f) ? (0.5f * (max1 + max2)) : max1;
        g_perf.low1_fps = (slow_ms > 0.05f) ? (1000.0f / slow_ms) : 0.0f;
    } else {
        g_perf.low1_fps = g_perf.cur_fps;
    }
}

/* Returns vertical pixels occupied by the top-right PerfHUD (for Toast avoidance). */
static float render_perf_hud(void)
{
    const ui_theme_t *th;
    float s, bb_w, pad, bx, by, bw, bh;
    char line1[96];

    if (g_ov_cfg.perf_hud <= 0)
        return 0.0f;

    th   = ui_theme_get(g_ov_cfg.theme);
    s    = ui_gfx_scale();
    bb_w = (float)ui_gfx_bb_w();
    pad  = 16.0f * s;

    ui_gfx_set_layer(UI_LAYER_POPUP);
    ui_gfx_set_global_alpha(1.0f);

    if (g_ov_cfg.perf_hud == 1) {
        float tw, lh;
        _snprintf(line1, sizeof(line1), "%.1f FPS  |  %.2f ms",
                  g_perf.cur_fps, g_perf.cur_ms);
        line1[sizeof(line1) - 1] = '\0';

        tw = ui_font_measure_width(UI_FONT_SMALL, line1);
        lh = ui_font_line_height(UI_FONT_SMALL);
        bw = tw + 20.0f * s;
        bh = lh + 12.0f * s;
        bx = bb_w - bw - pad;
        by = pad;

        ui_gfx_round_rect(bx, by, bw, bh, 6.0f * s,
                          ui_color_with_alpha(th->panel_bg, 210u), 1.0f, th->panel_border);
        ui_font_draw(UI_FONT_SMALL, bx + 10.0f * s, by + 6.0f * s, th->accent_bright, line1);
        return bh + pad;
    }

    /* Mode 2: Compact telemetry + 120-frame anti-aliased frametime graph */
    bw = 236.0f * s;
    bh = 78.0f * s;
    bx = bb_w - bw - pad;
    by = pad;

    ui_gfx_shadow(bx, by, bw, bh, 8.0f * s, 10.0f * s, th->shadow);
    ui_gfx_round_rect(bx, by, bw, bh, 8.0f * s,
                      ui_color_with_alpha(th->panel_bg, 216u), 1.0f, th->panel_border);

    _snprintf(line1, sizeof(line1), "%.1f FPS  %.2fms  1%%:%.0f",
              g_perf.cur_fps, g_perf.cur_ms, g_perf.low1_fps);
    line1[sizeof(line1) - 1] = '\0';
    ui_font_draw_clipped(UI_FONT_SMALL, bx + 10.0f * s, by + 6.0f * s,
                         bw - 20.0f * s, th->accent_bright, line1);

    /* Frametime graph area: 0..33.33 ms vertical scale, 16.67 ms reference line */
    {
        float gx = bx + 10.0f * s;
        float gy = by + 26.0f * s;
        float gw = bw - 20.0f * s;
        float gh = bh - 34.0f * s;
        float ref_y = gy + gh * 0.5f; /* 16.67 ms = half of 33.33 ms */
        int n = g_perf.ft_count;
        int i;

        ui_gfx_round_rect(gx, gy, gw, gh, 4.0f * s,
                          ui_color_with_alpha(th->ctrl_bg, 180u), 1.0f, th->divider);
        ui_gfx_rect(gx + 1.0f, ref_y, gw - 2.0f, 1.0f,
                    ui_color_with_alpha(th->accent, 90u));

        if (n >= 2) {
            float step_x = gw / (float)(OV_FT_HIST_LEN - 1);
            int start_slot = (g_perf.ft_head - n + OV_FT_HIST_LEN) % OV_FT_HIST_LEN;
            float prev_x = 0.0f, prev_y = 0.0f;

            for (i = 0; i < n; i++) {
                int slot = (start_slot + i) % OV_FT_HIST_LEN;
                float ms = g_perf.ft_ms[slot];
                float norm = ui_clampf(ms / 33.33f, 0.0f, 1.0f);
                float x = gx + (float)(OV_FT_HIST_LEN - n + i) * step_x;
                float y = gy + gh - 2.0f - norm * (gh - 4.0f);
                if (i > 0) {
                    uint32_t col = (ms <= 17.5f) ? th->badge_live
                                 : (ms <= 26.0f) ? th->accent_bright
                                 : th->badge_restart;
                    ui_gfx_line(prev_x, prev_y, x, y, 1.4f * s, col);
                }
                prev_x = x;
                prev_y = y;
            }
        }
    }

    return bh + pad;
}

/* ============================================================================
 * 2. In-Memory Snapshot & Two-Phase Transactional Save / Discard (§1.3)
 * ============================================================================ */
static int param_is_snapshottable(const sm5_param_t *p)
{
    if (!p || !p->value_ptr)
        return 0;
    if (p->flags & (SM5_PF_READONLY | SM5_PF_NO_SAVE))
        return 0;
    if (p->type == SM5_PARAM_ACTION || p->type == SM5_PARAM_TABLE)
        return 0;
    return 1;
}

static gfx_stage_table_view_t *get_stage_table_view(void)
{
    const sm5_param_t *tp = sm5_param_find("StageProfile", "StageTable");
    if (!tp || tp->type != SM5_PARAM_TABLE || !tp->value_ptr)
        return NULL;
    return (gfx_stage_table_view_t *)tp->value_ptr;
}

static void snap_free(void)
{
    if (g_snap.entries) {
        free(g_snap.entries);
        g_snap.entries = NULL;
    }
    g_snap.count          = 0u;
    g_snap.captured       = 0;
    g_snap.has_group_snap = 0;
    g_snap.has_stage_snap = 0;
}

static void snap_capture(void)
{
    uint32_t n = sm5_param_count();
    uint32_t i;
    gfx_stage_table_view_t *tv;

    if (n == 0u)
        return;

    if (!g_snap.entries || g_snap.count != n) {
        free(g_snap.entries);
        g_snap.entries = (ov_param_snap_t *)calloc(n, sizeof(ov_param_snap_t));
        g_snap.count   = g_snap.entries ? n : 0u;
    }
    if (!g_snap.entries)
        return;

    for (i = 0u; i < n; i++) {
        const sm5_param_t *p = sm5_param_at(i);
        ov_param_snap_t *e = &g_snap.entries[i];
        memset(e, 0, sizeof(*e));
        if (!param_is_snapshottable(p))
            continue;

        e->valid = 1u;
        switch (p->type) {
        case SM5_PARAM_BOOL:
        case SM5_PARAM_INT:
        case SM5_PARAM_ENUM:
            e->i_val = *(const int *)p->value_ptr;
            break;
        case SM5_PARAM_FLOAT:
            e->f_val = *(const float *)p->value_ptr;
            break;
        case SM5_PARAM_HOTKEY:
            e->u_val = *(const uint32_t *)p->value_ptr;
            break;
        case SM5_PARAM_COLOR3: {
            const float *rgb = (const float *)p->value_ptr;
            e->c_val[0] = rgb[0];
            e->c_val[1] = rgb[1];
            e->c_val[2] = rgb[2];
            break;
        }
        case SM5_PARAM_STRING:
            strncpy(e->s_val, (const char *)p->value_ptr, sizeof(e->s_val) - 1);
            e->s_val[sizeof(e->s_val) - 1] = '\0';
            break;
        default:
            e->valid = 0u;
            break;
        }
    }

    tv = get_stage_table_view();
    if (tv && tv->group_rows && tv->group_count >= GFX_STAGE_GROUP_MAX) {
        memcpy(g_snap.group_rows, tv->group_rows, sizeof(g_snap.group_rows));
        g_snap.has_group_snap = 1;
    } else {
        g_snap.has_group_snap = 0;
    }
    if (tv && tv->rows && tv->row_count >= GFX_STAGE_COUNT) {
        memcpy(g_snap.stage_rows, tv->rows, sizeof(g_snap.stage_rows));
        g_snap.has_stage_snap = 1;
    } else {
        g_snap.has_stage_snap = 0;
    }

    g_snap.captured = 1;
}

static int param_differs_from_snap(const sm5_param_t *p, const ov_param_snap_t *e)
{
    if (!e->valid || !param_is_snapshottable(p))
        return 0;

    switch (p->type) {
    case SM5_PARAM_BOOL:
    case SM5_PARAM_INT:
    case SM5_PARAM_ENUM:
        return (*(const int *)p->value_ptr != e->i_val);
    case SM5_PARAM_FLOAT:
        return (fabsf(*(const float *)p->value_ptr - e->f_val) > 1e-6f);
    case SM5_PARAM_HOTKEY:
        return (*(const uint32_t *)p->value_ptr != e->u_val);
    case SM5_PARAM_COLOR3: {
        const float *rgb = (const float *)p->value_ptr;
        return (fabsf(rgb[0] - e->c_val[0]) > 1e-5f ||
                fabsf(rgb[1] - e->c_val[1]) > 1e-5f ||
                fabsf(rgb[2] - e->c_val[2]) > 1e-5f);
    }
    case SM5_PARAM_STRING:
        return (strcmp((const char *)p->value_ptr, e->s_val) != 0);
    default:
        return 0;
    }
}

static int stage_rec_differs(const gfx_stage_rec_t *a, const gfx_stage_rec_t *b)
{
    if (a->fog_mode != b->fog_mode || a->clarity_preset != b->clarity_preset)
        return 1;
    if ((a->water_clarity < 0.0f) != (b->water_clarity < 0.0f) ||
        (a->water_clarity >= 0.0f && fabsf(a->water_clarity - b->water_clarity) > 1e-5f))
        return 1;
    if ((a->pbr_stage_fill < 0.0f) != (b->pbr_stage_fill < 0.0f) ||
        (a->pbr_stage_fill >= 0.0f && fabsf(a->pbr_stage_fill - b->pbr_stage_fill) > 1e-5f))
        return 1;
    if ((a->pbr_hemi_strength < 0.0f) != (b->pbr_hemi_strength < 0.0f) ||
        (a->pbr_hemi_strength >= 0.0f && fabsf(a->pbr_hemi_strength - b->pbr_hemi_strength) > 1e-5f))
        return 1;
    return 0;
}

static int stage_table_differs_from_snap(void)
{
    gfx_stage_table_view_t *tv;
    int i;
    if (!g_snap.has_stage_snap && !g_snap.has_group_snap)
        return 0;
    tv = get_stage_table_view();
    if (!tv)
        return 0;
    if (g_snap.has_group_snap && tv->group_rows && tv->group_count >= GFX_STAGE_GROUP_MAX) {
        for (i = 0; i < GFX_STAGE_GROUP_MAX; i++) {
            if (stage_rec_differs(&tv->group_rows[i], &g_snap.group_rows[i]))
                return 1;
        }
    }
    if (g_snap.has_stage_snap && tv->rows && tv->row_count >= GFX_STAGE_COUNT) {
        for (i = 0; i < GFX_STAGE_COUNT; i++) {
            if (stage_rec_differs(&tv->rows[i], &g_snap.stage_rows[i]))
                return 1;
        }
    }
    return 0;
}

static void snap_dirty_summary(int *out_dirty, int *out_restart)
{
    int dirty = 0, restart = 0;
    uint32_t i;

    if (g_snap.captured && g_snap.entries) {
        uint32_t n = sm5_param_count();
        if (n > g_snap.count) n = g_snap.count;
        for (i = 0u; i < n; i++) {
            const sm5_param_t *p = sm5_param_at(i);
            if (param_differs_from_snap(p, &g_snap.entries[i])) {
                dirty++;
                if (p->apply == SM5_APPLY_RESTART)
                    restart++;
            }
        }
        if (stage_table_differs_from_snap())
            dirty++;
    }

    if (out_dirty)   *out_dirty   = dirty;
    if (out_restart) *out_restart = restart;
}

static void snap_save_config(void)
{
    int ok_cfg, ok_stage = 1;
    int stage_dirty = g_ui_ctx.table.dirty || stage_table_differs_from_snap();
    char toast[200];

    ok_cfg = sm5_config_save_current();
    if (stage_dirty) {
        ok_stage = gfx_stage_prof_save_overrides();
        if (ok_stage)
            g_ui_ctx.table.dirty = 0;
    }

    if (ok_cfg && ok_stage) {
        const char *target = sm5_config_get_save_target();
        const char *fname = target ? strrchr(target, '\\') : NULL;
        fname = fname ? (fname + 1) : (target ? target : "sm5mod.ini");

        snap_capture();
        if (sm5_config_has_local_ini()) {
            _snprintf(toast, sizeof(toast), "%s: %s (Diff)",
                      ui_i18n_ui("toast.saved_diff", "Saved overrides"), fname);
        } else {
            _snprintf(toast, sizeof(toast), "%s: %s",
                      ui_i18n_ui("toast.saved", "Saved configuration"), fname);
        }
        toast[sizeof(toast) - 1] = '\0';
        ui_overlay_toast(toast, 2.6f);
    } else {
        ui_overlay_toast(ui_i18n_ui("toast.save_fail", "Failed to save configuration!"), 3.0f);
    }
}

/* Two-phase transactional rollback (§1.3):
 *   Phase 1: Restore all modified values in memory without firing callbacks
 *            (avoids intermediate mutual-exclusion collisions).
 *   Phase 2: Fire deduplicated on_change callbacks in two passes:
 *            Pass A = items transitioning to 0/empty (turn off first),
 *            Pass B = items transitioning to non-zero / adjusted values. */
static void snap_discard_two_phase(void)
{
    uint32_t changed_idx[SM5_MAX_PARAMS];
    uint8_t  becoming_off[SM5_MAX_PARAMS];
    uint32_t changed_cnt = 0u;
    sm5_param_change_fn fired_cbs[128];
    uint32_t fired_cnt = 0u;
    uint32_t i, n;
    int pass;
    int stage_changed = 0;

    if (!g_snap.captured || !g_snap.entries)
        return;

    n = sm5_param_count();
    if (n > g_snap.count) n = g_snap.count;

    /* Phase 1: silent in-memory restore */
    for (i = 0u; i < n; i++) {
        const sm5_param_t *p = sm5_param_at(i);
        const ov_param_snap_t *e = &g_snap.entries[i];
        int is_off = 0;

        if (!param_differs_from_snap(p, e))
            continue;

        switch (p->type) {
        case SM5_PARAM_BOOL:
            sm5_param_set_bool(p, e->i_val, 0);
            is_off = (e->i_val == 0);
            break;
        case SM5_PARAM_INT:
        case SM5_PARAM_ENUM:
            sm5_param_set_int(p, e->i_val, 0);
            is_off = (e->i_val == 0);
            break;
        case SM5_PARAM_FLOAT:
            sm5_param_set_float(p, e->f_val, 0);
            is_off = (fabsf(e->f_val) < 1e-6f);
            break;
        case SM5_PARAM_HOTKEY:
            sm5_param_set_hotkey(p, e->u_val, 0);
            is_off = (e->u_val == 0u);
            break;
        case SM5_PARAM_COLOR3:
            sm5_param_set_color3(p, e->c_val, 0);
            is_off = 0;
            break;
        case SM5_PARAM_STRING:
            sm5_param_set_string(p, e->s_val, 0);
            is_off = (e->s_val[0] == '\0');
            break;
        default:
            break;
        }

        if (changed_cnt < SM5_MAX_PARAMS) {
            changed_idx[changed_cnt]  = i;
            becoming_off[changed_cnt] = (uint8_t)is_off;
            changed_cnt++;
        }
    }

    if (stage_table_differs_from_snap()) {
        gfx_stage_table_view_t *tv = get_stage_table_view();
        if (tv) {
            if (g_snap.has_group_snap && tv->group_rows && tv->group_count >= GFX_STAGE_GROUP_MAX)
                memcpy(tv->group_rows, g_snap.group_rows, sizeof(g_snap.group_rows));
            if (g_snap.has_stage_snap && tv->rows && tv->row_count >= GFX_STAGE_COUNT)
                memcpy(tv->rows, g_snap.stage_rows, sizeof(g_snap.stage_rows));
            if (tv->on_table_edited)
                tv->on_table_edited();
            g_ui_ctx.table.dirty = 0;
            stage_changed = 1;
        }
    }

    /* Phase 2: ordered deduplicated callbacks (off-first, then on/adjusted) */
    for (pass = 0; pass < 2; pass++) {
        uint8_t want_off = (pass == 0) ? 1u : 0u;
        for (i = 0u; i < changed_cnt; i++) {
            const sm5_param_t *p = sm5_param_at(changed_idx[i]);
            uint32_t k;
            int already = 0;

            if (!p || !p->on_change || becoming_off[i] != want_off)
                continue;
            for (k = 0u; k < fired_cnt; k++) {
                if (fired_cbs[k] == p->on_change) {
                    already = 1;
                    break;
                }
            }
            if (already)
                continue;
            if (fired_cnt < SM5_ARRAY_LEN(fired_cbs))
                fired_cbs[fired_cnt++] = p->on_change;
            p->on_change(p);
        }
    }

    if (changed_cnt > 0u || stage_changed) {
        ui_overlay_toast(ui_i18n_ui("toast.discarded", "Unsaved changes discarded"), 2.2f);
    }
}

/* One-Click Restore Defaults: resets all tuneable parameters to sm5mod.ini defaults
 * using the same two-phase transactional callback order (off-first, then on/adjusted)
 * while preserving user/auto-detected path & override settings (SM5_PF_NO_BULK_RESET). */
static void restore_all_defaults_two_phase(void)
{
    uint32_t changed_idx[SM5_MAX_PARAMS];
    uint8_t  becoming_off[SM5_MAX_PARAMS];
    uint32_t changed_cnt = 0u;
    sm5_param_change_fn fired_cbs[128];
    uint32_t fired_cnt = 0u;
    uint32_t i, n;
    int pass;
    int stage_changed = 0;

    n = sm5_param_count();
    if (n > SM5_MAX_PARAMS) n = SM5_MAX_PARAMS;

    /* Phase 1: silent in-memory reset to compiled sm5mod.ini baseline */
    for (i = 0u; i < n; i++) {
        const sm5_param_t *p = sm5_param_at(i);
        int is_off = 0;

        if (!p || !p->value_ptr)
            continue;
        if (p->type == SM5_PARAM_ACTION || p->type == SM5_PARAM_TABLE)
            continue;
        if (p->flags & (SM5_PF_READONLY | SM5_PF_NO_SAVE | SM5_PF_NO_BULK_RESET))
            continue;
        if (sm5_param_is_default(p))
            continue;

        if (!sm5_param_reset_one(p, 0))
            continue;

        switch (p->type) {
        case SM5_PARAM_BOOL:
        case SM5_PARAM_INT:
        case SM5_PARAM_ENUM:
            is_off = ((int)p->def_val == 0);
            break;
        case SM5_PARAM_FLOAT:
            is_off = (fabs(p->def_val) < 1e-6);
            break;
        case SM5_PARAM_HOTKEY:
            is_off = ((uint32_t)p->def_val == 0u);
            break;
        case SM5_PARAM_STRING:
            is_off = (!p->def_str || !p->def_str[0]);
            break;
        default:
            is_off = 0;
            break;
        }

        if (changed_cnt < SM5_MAX_PARAMS) {
            changed_idx[changed_cnt]  = i;
            becoming_off[changed_cnt] = (uint8_t)is_off;
            changed_cnt++;
        }
    }

    if (gfx_stage_prof_reset_defaults()) {
        g_ui_ctx.table.dirty = 1;
        stage_changed = 1;
    }

    /* Phase 2: ordered deduplicated callbacks (off-first, then on/adjusted) */
    for (pass = 0; pass < 2; pass++) {
        uint8_t want_off = (pass == 0) ? 1u : 0u;
        for (i = 0u; i < changed_cnt; i++) {
            const sm5_param_t *p = sm5_param_at(changed_idx[i]);
            uint32_t k;
            int already = 0;

            if (!p || !p->on_change || becoming_off[i] != want_off)
                continue;
            for (k = 0u; k < fired_cnt; k++) {
                if (fired_cbs[k] == p->on_change) {
                    already = 1;
                    break;
                }
            }
            if (already)
                continue;
            if (fired_cnt < SM5_ARRAY_LEN(fired_cbs))
                fired_cbs[fired_cnt++] = p->on_change;
            p->on_change(p);
        }
    }

    g_menu.last_applied_preset = -1;

    if (changed_cnt > 0u || stage_changed) {
        char toast[200];
        _snprintf(toast, sizeof(toast), "%s (%u)",
                  ui_i18n_ui("toast.defaults_restored", "Restored defaults (paths preserved)"),
                  (unsigned)(changed_cnt + (stage_changed ? 1u : 0u)));
        toast[sizeof(toast) - 1] = '\0';
        ui_overlay_toast(toast, 2.6f);
    } else {
        ui_overlay_toast(ui_i18n_ui("toast.already_defaults", "All settings are already at defaults"), 2.0f);
    }
}

static char *preset_trim(char *s)
{
    char *end;
    while (*s && isspace((unsigned char)*s)) s++;
    end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) *--end = '\0';
    return s;
}

static void preset_strip_comment(char *s)
{
    int in_quotes = 0;
    char *p;
    for (p = s; *p; p++) {
        if (*p == '"') {
            in_quotes = !in_quotes;
        } else if (!in_quotes && (*p == ';' || *p == '#')) {
            if (p == s || isspace((unsigned char)p[-1])) {
                *p = '\0';
                return;
            }
        }
    }
}

static int preset_str_ieq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
        a++;
        b++;
    }
    return (*a == '\0' && *b == '\0');
}

static int preset_parse_value(const sm5_param_t *p, const char *text, ov_preset_kv_t *out)
{
    char *endp = NULL;
    memset(out, 0, sizeof(*out));
    out->param = p;

    switch (p->type) {
    case SM5_PARAM_BOOL:
        if (preset_str_ieq(text, "true") || preset_str_ieq(text, "on") || preset_str_ieq(text, "yes"))
            out->i_val = 1;
        else if (preset_str_ieq(text, "false") || preset_str_ieq(text, "off") || preset_str_ieq(text, "no"))
            out->i_val = 0;
        else {
            long n = strtol(text, &endp, 0);
            if (endp == text) return 0;
            out->i_val = (n != 0) ? 1 : 0;
        }
        return 1;
    case SM5_PARAM_INT: {
        long n = strtol(text, &endp, 0);
        if (endp == text) return 0;
        if (p->max_val > p->min_val) {
            if ((double)n < p->min_val) n = (long)p->min_val;
            if ((double)n > p->max_val) n = (long)p->max_val;
        }
        out->i_val = (int)n;
        return 1;
    }
    case SM5_PARAM_ENUM: {
        int i;
        for (i = 0; i < p->enum_count && p->enum_names; i++) {
            if (preset_str_ieq(text, p->enum_names[i])) {
                out->i_val = sm5_param_enum_value(p, i);
                return 1;
            }
        }
        {
            long n = strtol(text, &endp, 0);
            if (endp == text) return 0;
            if (p->enum_values && p->enum_count > 0) {
                int idx = sm5_param_enum_index(p, (int)n);
                out->i_val = p->enum_values[idx];
            } else {
                if (n < 0) n = 0;
                if (p->enum_count > 0 && n >= p->enum_count) n = p->enum_count - 1;
                out->i_val = (int)n;
            }
            return 1;
        }
    }
    case SM5_PARAM_FLOAT: {
        double v = strtod(text, &endp);
        if (endp == text || isnan(v) || isinf(v)) return 0;
        if (p->max_val > p->min_val) {
            if (v < p->min_val) v = p->min_val;
            if (v > p->max_val) v = p->max_val;
        }
        out->f_val = (float)v;
        return 1;
    }
    case SM5_PARAM_COLOR3: {
        float c[3];
        int i;
        if (sscanf(text, "%f,%f,%f", &c[0], &c[1], &c[2]) != 3)
            return 0;
        for (i = 0; i < 3; i++) {
            double v = (double)c[i];
            if (isnan(v) || isinf(v)) return 0;
            if (p->max_val > p->min_val) {
                if (v < p->min_val) v = p->min_val;
                if (v > p->max_val) v = p->max_val;
            }
            out->c_val[i] = (float)v;
        }
        return 1;
    }
    case SM5_PARAM_HOTKEY: {
        unsigned long n = strtoul(text, &endp, 0);
        if (endp == text) return 0;
        out->u_val = (uint32_t)n;
        return 1;
    }
    case SM5_PARAM_STRING: {
        size_t max_len = sizeof(out->s_val) - 1u;
        if (p->str_cap == 0u) return 0;
        if ((size_t)(p->str_cap - 1u) < max_len)
            max_len = (size_t)(p->str_cap - 1u);
        strncpy(out->s_val, text, max_len);
        out->s_val[max_len] = '\0';
        return 1;
    }
    default:
        return 0;
    }
}

static void preset_cache_free_one(ov_preset_cache_t *pc)
{
    free(pc->entries);
    pc->entries = NULL;
    pc->count   = 0u;
    pc->cap     = 0u;
    pc->loaded  = 0;
}

static void preset_cache_free_all(void)
{
    int i;
    for (i = 0; i < OV_PRESET_COUNT; i++)
        preset_cache_free_one(&g_presets[i]);
    g_presets_need_reload = 1;
}

static void preset_cache_upsert(ov_preset_cache_t *pc, const ov_preset_kv_t *kv)
{
    uint32_t i;
    for (i = 0u; i < pc->count; i++) {
        if (pc->entries[i].param == kv->param) {
            pc->entries[i] = *kv;
            return;
        }
    }
    if (pc->count >= pc->cap) {
        uint32_t ncap = pc->cap ? (pc->cap * 2u) : 64u;
        ov_preset_kv_t *ne = (ov_preset_kv_t *)realloc(pc->entries, (size_t)ncap * sizeof(ov_preset_kv_t));
        if (!ne) return;
        pc->entries = ne;
        pc->cap     = ncap;
    }
    pc->entries[pc->count++] = *kv;
}

static void preset_cache_load_one(ov_preset_cache_t *pc, const char *file_stem)
{
    char path[MAX_PATH];
    HANDLE fh;
    LARGE_INTEGER fsz;
    DWORD to_read, got = 0u;
    char *buf, *cursor;
    char cur_sec[64] = "";
    int first_line = 1;

    preset_cache_free_one(pc);
    if (!file_stem || !file_stem[0])
        return;

    _snprintf(path, sizeof(path), "%s\\config\\presets\\%s.ini", g_sm5_mod_dir, file_stem);
    path[sizeof(path) - 1] = '\0';

    fh = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                     NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh == INVALID_HANDLE_VALUE)
        return;
    if (!GetFileSizeEx(fh, &fsz) || fsz.QuadPart <= 0 || fsz.QuadPart > (4 * 1024 * 1024)) {
        CloseHandle(fh);
        return;
    }
    to_read = (DWORD)fsz.QuadPart;
    buf = (char *)malloc((size_t)to_read + 1u);
    if (!buf) {
        CloseHandle(fh);
        return;
    }
    if (!ReadFile(fh, buf, to_read, &got, NULL)) {
        free(buf);
        CloseHandle(fh);
        return;
    }
    CloseHandle(fh);
    buf[got] = '\0';

    cursor = buf;
    while (*cursor) {
        char *eol = cursor;
        char *p;
        while (*eol && *eol != '\n' && *eol != '\r')
            eol++;
        if (*eol) {
            *eol++ = '\0';
            while (*eol == '\n' || *eol == '\r')
                eol++;
        }
        p = cursor;
        cursor = eol;

        if (first_line) {
            first_line = 0;
            if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF)
                p += 3;
        }
        p = preset_trim(p);
        if (!p[0] || p[0] == ';' || p[0] == '#')
            continue;
        if (p[0] == '[') {
            char *rb = strchr(p, ']');
            if (rb) {
                *rb = '\0';
                lstrcpynA(cur_sec, preset_trim(p + 1), (int)sizeof(cur_sec));
            }
            continue;
        }
        {
            char *eq = strchr(p, '=');
            char *key, *val;
            const sm5_param_t *param;
            ov_preset_kv_t kv;
            if (!eq || !cur_sec[0])
                continue;
            *eq = '\0';
            key = preset_trim(p);
            val = eq + 1;
            preset_strip_comment(val);
            val = preset_trim(val);
            param = sm5_param_find(cur_sec, key);
            if (param && param_is_snapshottable(param) && preset_parse_value(param, val, &kv))
                preset_cache_upsert(pc, &kv);
        }
    }

    free(buf);
    pc->loaded = (pc->count > 0u) ? 1 : 0;
}

static void preset_cache_ensure_loaded(void)
{
    int i;
    if (!g_presets_need_reload)
        return;
    for (i = 0; i < OV_PRESET_COUNT; i++)
        preset_cache_load_one(&g_presets[i], k_presets[i].file_stem);
    g_presets_need_reload = 0;
}

static int preset_kv_matches_live(const ov_preset_kv_t *kv)
{
    const sm5_param_t *p = kv->param;
    if (!p || !p->value_ptr)
        return 0;

    switch (p->type) {
    case SM5_PARAM_BOOL:
        return ((*(const int *)p->value_ptr != 0) == (kv->i_val != 0));
    case SM5_PARAM_INT:
    case SM5_PARAM_ENUM:
        return (*(const int *)p->value_ptr == kv->i_val);
    case SM5_PARAM_FLOAT: {
        float cur = *(const float *)p->value_ptr;
        float tol = 1e-5f * (1.0f + fabsf(kv->f_val));
        return (fabsf(cur - kv->f_val) <= tol);
    }
    case SM5_PARAM_HOTKEY:
        return (*(const uint32_t *)p->value_ptr == kv->u_val);
    case SM5_PARAM_COLOR3: {
        const float *rgb = (const float *)p->value_ptr;
        int c;
        for (c = 0; c < 3; c++) {
            float tol = 1e-5f * (1.0f + fabsf(kv->c_val[c]));
            if (fabsf(rgb[c] - kv->c_val[c]) > tol)
                return 0;
        }
        return 1;
    }
    case SM5_PARAM_STRING:
        return (strcmp((const char *)p->value_ptr, kv->s_val) == 0);
    default:
        return 0;
    }
}

static int preset_get_active_index(void)
{
    int i, best_idx = -1;
    uint32_t best_cnt = 0u;
    uint8_t matched[OV_PRESET_COUNT] = { 0 };

    preset_cache_ensure_loaded();

    for (i = 0; i < OV_PRESET_COUNT; i++) {
        const ov_preset_cache_t *pc = &g_presets[i];
        uint32_t k;
        int all_ok = 1;
        if (!pc->loaded || pc->count == 0u)
            continue;
        for (k = 0u; k < pc->count; k++) {
            if (!preset_kv_matches_live(&pc->entries[k])) {
                all_ok = 0;
                break;
            }
        }
        if (all_ok) {
            matched[i] = 1u;
            if (pc->count > best_cnt) {
                best_cnt = pc->count;
                best_idx = i;
            }
        }
    }

    if (g_menu.last_applied_preset >= 0 &&
        g_menu.last_applied_preset < OV_PRESET_COUNT &&
        matched[g_menu.last_applied_preset]) {
        return g_menu.last_applied_preset;
    }
    return best_idx;
}

static void apply_preset_file(int preset_idx)
{
    const ov_preset_def_t *pr;
    char path[MAX_PATH];
    char toast[200];
    int applied;

    if (preset_idx < 0 || preset_idx >= OV_PRESET_COUNT)
        return;
    pr = &k_presets[preset_idx];

    _snprintf(path, sizeof(path), "%s\\config\\presets\\%s.ini",
              g_sm5_mod_dir, pr->file_stem);
    path[sizeof(path) - 1] = '\0';

    applied = sm5_config_load_ini_ex(path, 1);
    if (applied >= 0) {
        g_menu.last_applied_preset = preset_idx;
        preset_cache_load_one(&g_presets[preset_idx], pr->file_stem);
        _snprintf(toast, sizeof(toast), "%s: %s (%d)",
                  ui_i18n_ui("toast.preset_applied", "Preset applied"),
                  ui_i18n_ui(pr->i18n_key, pr->fallback_label), applied);
        toast[sizeof(toast) - 1] = '\0';
        ui_overlay_toast(toast, 2.6f);
    } else {
        g_presets[preset_idx].loaded = 0;
        _snprintf(toast, sizeof(toast), "%s: %s.ini",
                  ui_i18n_ui("toast.preset_missing", "Preset file not found"),
                  pr->file_stem);
        toast[sizeof(toast) - 1] = '\0';
        ui_overlay_toast(toast, 2.8f);
    }
}

/* ============================================================================
 * 3. Multi-Token Fuzzy & Offline Pinyin Search Helper
 * ============================================================================ */
static int substr_ci(const char *haystack, const char *needle, size_t nlen)
{
    size_t i;
    if (!haystack || !haystack[0] || !needle || nlen == 0u)
        return 0;

    for (; *haystack; haystack++) {
        for (i = 0u; i < nlen; i++) {
            unsigned char hc = (unsigned char)haystack[i];
            unsigned char nc = (unsigned char)needle[i];
            if (hc == '\0')
                return 0;
            if (hc >= 'A' && hc <= 'Z') hc = (unsigned char)(hc - 'A' + 'a');
            if (nc >= 'A' && nc <= 'Z') nc = (unsigned char)(nc - 'A' + 'a');
            if (hc != nc)
                break;
        }
        if (i == nlen)
            return 1;
    }
    return 0;
}

static int param_matches_search(const sm5_param_t *p, const char *query)
{
    const char *q = query;
    const char *loc_lbl;
    const char *loc_sec;
    const char *sidx;
    char sec_key[160];

    if (!p || !query || !query[0])
        return 1;

    loc_lbl = ui_i18n_param_label(p);
    loc_sec = ui_i18n_section(p->section);
    sidx    = ui_i18n_search_index(p);
    _snprintf(sec_key, sizeof(sec_key), "%s.%s",
              p->section ? p->section : "", p->key ? p->key : "");
    sec_key[sizeof(sec_key) - 1] = '\0';

    while (*q) {
        const char *tok;
        size_t tlen = 0u;
        int matched = 0;

        while (*q == ' ' || *q == '\t') q++;
        if (!*q) break;
        tok = q;
        while (*q && *q != ' ' && *q != '\t') {
            q++;
            tlen++;
        }

        if (substr_ci(p->label, tok, tlen) ||
            substr_ci(sec_key, tok, tlen) ||
            substr_ci(loc_lbl, tok, tlen) ||
            substr_ci(loc_sec, tok, tlen) ||
            (sidx && substr_ci(sidx, tok, tlen))) {
            matched = 1;
        }
        if (!matched)
            return 0;
    }
    return 1;
}

/* ============================================================================
 * 4. Category & Section Helpers
 * ============================================================================ */
static int section_is_mapped_to_any_cat(const char *sec)
{
    int c, s;
    if (!sec) return 0;
    for (c = 0; c < OV_CAT_COUNT; c++) {
        for (s = 0; s < k_categories[c].sec_count; s++) {
            if (_stricmp(k_categories[c].sections[s], sec) == 0)
                return 1;
        }
    }
    return 0;
}

static int count_visible_params_in_section(const char *sec, int show_adv)
{
    uint32_t i, n = sm5_param_count();
    int cnt = 0;
    for (i = 0u; i < n; i++) {
        const sm5_param_t *p = sm5_param_at(i);
        if (!p || !p->section || (p->flags & SM5_PF_HIDDEN))
            continue;
        if (!show_adv && (p->flags & SM5_PF_ADVANCED))
            continue;
        if (_stricmp(p->section, sec) == 0)
            cnt++;
    }
    return cnt;
}

static void render_menghuo_optional_note(ui_ctx_t *ctx, const sm5_param_t *p)
{
    content_menghuo_status_t mh_st;
    const ui_theme_t *th;
    const ui_input_frame_t *in;
    float s, x, w, sy = 0.0f, cy = 0.0f, row_h;
    const char *badge_lbl, *msg;
    float badge_w, text_x, text_w;
    uint32_t info_col, info_bg, info_border;

    content_menghuo_get_status(&mh_st);
    if (!mh_st.enabled_cfg || !mh_st.pack_absent)
        return;

    th    = ctx->theme;
    in    = ctx->in;
    s     = ctx->scale;
    row_h = 24.0f * s;
    if (!ui_layout_alloc_row(&ctx->lay, row_h + 4.0f * s, &sy, &cy))
        return;

    x           = ctx->lay.view_x + 12.0f * s;
    w           = ctx->lay.view_w - 30.0f * s;
    info_col    = th->accent;
    info_bg     = ui_color_with_alpha(info_col, 18u);
    info_border = ui_color_with_alpha(info_col, 96u);
    badge_lbl   = ui_i18n_ui("info.optional_badge", "OPTIONAL");
    msg         = ui_i18n_ui("info.menghuo_pack_absent",
                             "Optional PSP Meng Huo pack not installed (running standard 2-ISO 41-officer Special mode).");
    badge_w     = ui_font_measure_width(UI_FONT_SMALL, badge_lbl) + 12.0f * s;
    text_x      = x + 10.0f * s;
    text_w      = w - 20.0f * s;

    ui_gfx_round_rect(x, sy + 1.0f * s, w, row_h - 2.0f * s, 5.0f * s, info_bg, 1.0f, info_border);
    ui_widget_badge(ctx, text_x, sy + 4.0f * s, info_col, badge_lbl);
    ui_font_draw_clipped(UI_FONT_SMALL, text_x + badge_w + 8.0f * s, sy + 5.0f * s,
                         text_w - badge_w - 8.0f * s, th->text_dim, msg);

    if (!ui_ctx_base_input_blocked(ctx) && ui_input_hit(in, x, sy, w, row_h)) {
        ctx->tooltip.active   = 1;
        ctx->tooltip.anchor_x = x;
        ctx->tooltip.anchor_y = sy;
        ctx->tooltip.anchor_w = w;
        ctx->tooltip.anchor_h = row_h;
        strncpy(ctx->tooltip.title, ui_i18n_param_label(p),
                sizeof(ctx->tooltip.title) - 1);
        ctx->tooltip.title[sizeof(ctx->tooltip.title) - 1] = '\0';
        strncpy(ctx->tooltip.body, msg, sizeof(ctx->tooltip.body) - 1);
        ctx->tooltip.body[sizeof(ctx->tooltip.body) - 1] = '\0';
        ctx->tooltip.extra[0] = '\0';
    }
}

static void render_section_card(ui_ctx_t *ctx, int card_slot, const char *sec, int show_adv)
{
    int cnt = count_visible_params_in_section(sec, show_adv);
    uint32_t i, n;
    int *collapsed_ptr;

    if (cnt <= 0)
        return;

    if (card_slot < 0 || card_slot >= OV_MAX_CARDS)
        card_slot = OV_MAX_CARDS - 1;
    collapsed_ptr = &g_menu.card_collapsed[card_slot];

    ui_widget_card_header(ctx, UI_WID_CARD(card_slot), ui_i18n_section(sec), cnt, collapsed_ptr);
    if (*collapsed_ptr)
        return;

    n = sm5_param_count();
    /* Pass 1: Interactive controls */
    for (i = 0u; i < n; i++) {
        const sm5_param_t *p = sm5_param_at(i);
        if (!p || !p->section || (p->flags & SM5_PF_HIDDEN))
            continue;
        if (p->flags & SM5_PF_READONLY)
            continue;
        if (!show_adv && (p->flags & SM5_PF_ADVANCED))
            continue;
        if (_stricmp(p->section, sec) == 0) {
            ui_widget_param_row(ctx, p);
            if (_stricmp(sec, "Content") == 0 && p->key && _stricmp(p->key, "EnableMengHuo") == 0)
                render_menghuo_optional_note(ctx, p);
        }
    }
    /* Pass 2: Read-only telemetry rows grouped cleanly at card bottom */
    for (i = 0u; i < n; i++) {
        const sm5_param_t *p = sm5_param_at(i);
        if (!p || !p->section || (p->flags & SM5_PF_HIDDEN))
            continue;
        if (!(p->flags & SM5_PF_READONLY))
            continue;
        if (!show_adv && (p->flags & SM5_PF_ADVANCED))
            continue;
        if (_stricmp(p->section, sec) == 0)
            ui_widget_param_row(ctx, p);
    }
}

/* ============================================================================
 * 5. External URL Launcher, Missing Asset Pack Diagnostics & Overview Cards
 * ============================================================================ */
typedef HINSTANCE (WINAPI *pfn_ShellExecuteA_t)(
    HWND hwnd, LPCSTR lpOperation, LPCSTR lpFile,
    LPCSTR lpParameters, LPCSTR lpDirectory, INT nShowCmd);
typedef HRESULT (WINAPI *pfn_CoInitializeEx_t)(LPVOID pvReserved, DWORD dwCoInit);
typedef void    (WINAPI *pfn_CoUninitialize_t)(void);

static DWORD WINAPI open_url_worker(LPVOID param)
{
    char *url = (char *)param;
    HMODULE h_ole;
    HMODULE h_shell;
    pfn_CoInitializeEx_t pfn_coinit = NULL;
    pfn_CoUninitialize_t pfn_couninit = NULL;
    pfn_ShellExecuteA_t  pfn_shell = NULL;
    int com_init = 0;

    if (!url)
        return 0;

    h_ole = GetModuleHandleA("ole32.dll");
    if (!h_ole)
        h_ole = LoadLibraryA("ole32.dll");
    if (h_ole) {
        pfn_coinit   = (pfn_CoInitializeEx_t)(void *)GetProcAddress(h_ole, "CoInitializeEx");
        pfn_couninit = (pfn_CoUninitialize_t)(void *)GetProcAddress(h_ole, "CoUninitialize");
        if (pfn_coinit) {
            /* COINIT_APARTMENTTHREADED (0x2) | COINIT_DISABLE_OLE1DDE (0x4) */
            HRESULT hr = pfn_coinit(NULL, 0x2u | 0x4u);
            if (SUCCEEDED(hr))
                com_init = 1;
        }
    }

    h_shell = GetModuleHandleA("shell32.dll");
    if (!h_shell)
        h_shell = LoadLibraryA("shell32.dll");
    if (h_shell)
        pfn_shell = (pfn_ShellExecuteA_t)(void *)GetProcAddress(h_shell, "ShellExecuteA");

    if (!pfn_shell) {
        SM5_LOGW("ui_ov", "ShellExecuteA unavailable; cannot open %s", url);
    } else {
        HINSTANCE res = pfn_shell(NULL, "open", url, NULL, NULL, SW_SHOWNORMAL);
        if ((INT_PTR)res <= 32)
            SM5_LOGW("ui_ov", "ShellExecuteA failed (%ld) for %s", (long)(INT_PTR)res, url);
    }

    if (com_init && pfn_couninit)
        pfn_couninit();

    HeapFree(GetProcessHeap(), 0, url);
    return 0;
}

static int open_external_url(const char *url)
{
    size_t len;
    char *copy;
    HANDLE h_thr;

    if (!url || strncmp(url, "https://", 8) != 0)
        return 0;

    len = strlen(url);
    copy = (char *)HeapAlloc(GetProcessHeap(), 0, len + 1u);
    if (!copy) {
        SM5_LOGW("ui_ov", "HeapAlloc failed when opening %s", url);
        return 0;
    }
    memcpy(copy, url, len + 1u);

    h_thr = CreateThread(NULL, 0, open_url_worker, copy, 0, NULL);
    if (!h_thr) {
        HeapFree(GetProcessHeap(), 0, copy);
        SM5_LOGW("ui_ov", "CreateThread failed (%lu) for %s",
                 (unsigned long)GetLastError(), url);
        return 0;
    }
    CloseHandle(h_thr);
    return 1;
}

typedef struct ov_asset_warn_s {
    int      missing_hd;
    int      missing_portpak;
    int      missing_menghuo;
    uint32_t menghuo_missing_vid;
    int      total_count;
} ov_asset_warn_t;

static int read_bool_param(const char *sec, const char *key, int fallback)
{
    const sm5_param_t *p = sm5_param_find(sec, key);
    if (p && p->value_ptr)
        return (*(const int *)p->value_ptr != 0) ? 1 : 0;
    return fallback;
}

static void collect_asset_warnings(ov_asset_warn_t *out)
{
    hd_vfs_status_t          hd_st;
    vfs_portpak_status_t     pp_st;
    content_menghuo_status_t mh_st;
    int mod_hd, hd_en;
    int mod_vfs, vfs_en, packs_en;
    int mod_cnt, mh_en;

    memset(out, 0, sizeof(*out));
    hd_vfs_get_status(&hd_st);
    vfs_portpak_get_status(&pp_st);
    content_menghuo_get_status(&mh_st);

    mod_hd   = read_bool_param("Modules", "HDAssets", 1);
    hd_en    = read_bool_param("HD", "Enable", 1);
    mod_vfs  = read_bool_param("Modules", "VFS", 1);
    vfs_en   = read_bool_param("VFS", "EnablePortVfs", 1);
    packs_en = read_bool_param("VFS", "EnablePacks", 1);
    mod_cnt  = read_bool_param("Modules", "ContentPort", 1);
    mh_en    = read_bool_param("Content", "EnableMengHuo", 1);

    /* 1. HD Textures enabled, initialized, yet 0 .sm5pak archives & 0 loose/companion DDS slots mounted */
    if (mod_hd && hd_en && hd_st.initialized &&
        hd_st.pak_count == 0u && hd_st.active_slots == 0u &&
        hd_st.companion_nrm_slots == 0u) {
        out->missing_hd = 1;
    }

    /* 2. PortPak enabled on a ContentPort-capable EXE, yet not installed or 0 mounted entries */
    if (mod_vfs && vfs_en && (packs_en || mod_cnt) &&
        sm5_exe_has_cap(SM5_CAP_CONTENT_PORT) &&
        (!pp_st.installed ||
         (pp_st.override_entries == 0u && pp_st.virtual_entries == 0u &&
          pp_st.loose_entries == 0u))) {
        out->missing_portpak = 1;
    }

    /* 3. Meng Huo enabled on a B3-capable EXE, yet required asset VIDs are missing
     *    (suppressed when pack_absent=1, i.e. standard 2-ISO mode without optional PSP pack). */
    if (mod_cnt && mh_en && sm5_exe_has_cap(SM5_CAP_CONTENT_B3) &&
        mh_st.missing_assets && !mh_st.pack_absent) {
        out->missing_menghuo     = 1;
        out->menghuo_missing_vid = mh_st.missing_vid;
    }

    out->total_count = out->missing_hd + out->missing_portpak + out->missing_menghuo;
}

static void render_asset_warning_card(ui_ctx_t *ctx, int show_hd, int show_portpak,
                                      int show_menghuo, uint32_t mh_missing_vid)
{
    const ui_theme_t *th = ctx->theme;
    const ui_input_frame_t *in = ctx->in;
    float s = ctx->scale;
    float x = ctx->lay.view_x;
    float w = ctx->lay.view_w - 14.0f * s;
    float sy = 0.0f, cy = 0.0f;
    int item_cnt = (show_hd ? 1 : 0) + (show_portpak ? 1 : 0) + (show_menghuo ? 1 : 0);
    float item_h = 22.0f * s;
    float card_h;

    if (item_cnt <= 0)
        return;

    card_h = 32.0f * s + (float)item_cnt * item_h + 10.0f * s;
    if (!ui_layout_alloc_row(&ctx->lay, card_h + 10.0f * s, &sy, &cy))
        return;

    {
        uint32_t warn_col    = th->badge_conflict;
        uint32_t warn_bg     = ui_color_with_alpha(warn_col, 24u);
        uint32_t warn_border = ui_color_with_alpha(warn_col, 150u);
        float    text_x      = x + 16.0f * s;
        float    text_w      = w - 28.0f * s;
        float    ry          = sy + 32.0f * s;
        const char *badge_lbl = ui_i18n_ui("warn.badge", "WARN");
        float    badge_w     = ui_font_measure_width(UI_FONT_SMALL, badge_lbl) + 12.0f * s;

        ui_gfx_round_rect(x, sy, w, card_h, 8.0f * s, th->card_bg, 0.0f, 0u);
        ui_gfx_round_rect(x, sy, w, card_h, 8.0f * s, warn_bg, 1.0f, warn_border);
        ui_gfx_round_rect(x, sy + 5.0f * s, 3.0f * s, card_h - 10.0f * s, 1.5f * s,
                          warn_col, 0.0f, 0u);

        ui_widget_badge(ctx, text_x, sy + 7.0f * s, warn_col, badge_lbl);
        ui_font_draw_clipped(UI_FONT_BODY, text_x + badge_w + 8.0f * s, sy + 7.0f * s,
                             text_w - badge_w - 8.0f * s, warn_col,
                             ui_i18n_ui("warn.missing_assets.title",
                                        "Missing Asset Packs Detected"));

        if (show_hd) {
            const char *msg = ui_i18n_ui("warn.missing_hd",
                "HD Textures enabled, but no .sm5pak packs or loose DDS textures were found (check HD.PackDir / packs/).");
            ui_font_draw_clipped(UI_FONT_SMALL, text_x, ry, text_w, th->text_main, msg);
            if (!ui_ctx_base_input_blocked(ctx) && ui_input_hit(in, text_x, ry - 2.0f * s, text_w, item_h)) {
                ctx->tooltip.active   = 1;
                ctx->tooltip.anchor_x = text_x;
                ctx->tooltip.anchor_y = ry;
                ctx->tooltip.anchor_w = text_w;
                ctx->tooltip.anchor_h = item_h;
                strncpy(ctx->tooltip.title, ui_i18n_ui("warn.missing_assets.title", "Missing Asset Packs Detected"),
                        sizeof(ctx->tooltip.title) - 1);
                ctx->tooltip.title[sizeof(ctx->tooltip.title) - 1] = '\0';
                strncpy(ctx->tooltip.body, msg, sizeof(ctx->tooltip.body) - 1);
                ctx->tooltip.body[sizeof(ctx->tooltip.body) - 1] = '\0';
                ctx->tooltip.extra[0] = '\0';
            }
            ry += item_h;
        }

        if (show_portpak) {
            const char *msg = ui_i18n_ui("warn.missing_portpak",
                "PortPak VFS enabled, but no .portpak archives were found (check VFS.PacksDir / packs/).");
            ui_font_draw_clipped(UI_FONT_SMALL, text_x, ry, text_w, th->text_main, msg);
            if (!ui_ctx_base_input_blocked(ctx) && ui_input_hit(in, text_x, ry - 2.0f * s, text_w, item_h)) {
                ctx->tooltip.active   = 1;
                ctx->tooltip.anchor_x = text_x;
                ctx->tooltip.anchor_y = ry;
                ctx->tooltip.anchor_w = text_w;
                ctx->tooltip.anchor_h = item_h;
                strncpy(ctx->tooltip.title, ui_i18n_ui("warn.missing_assets.title", "Missing Asset Packs Detected"),
                        sizeof(ctx->tooltip.title) - 1);
                ctx->tooltip.title[sizeof(ctx->tooltip.title) - 1] = '\0';
                strncpy(ctx->tooltip.body, msg, sizeof(ctx->tooltip.body) - 1);
                ctx->tooltip.body[sizeof(ctx->tooltip.body) - 1] = '\0';
                ctx->tooltip.extra[0] = '\0';
            }
            ry += item_h;
        }

        if (show_menghuo) {
            char msg_buf[256];
            const char *fmt_msg = ui_i18n_ui("warn.missing_menghuo",
                "Meng Huo enabled, but required asset pack entries are missing (check menghuo .portpak).");
            if (mh_missing_vid != 0u) {
                _snprintf(msg_buf, sizeof(msg_buf), "%s [VID %u]", fmt_msg, (unsigned)mh_missing_vid);
            } else {
                _snprintf(msg_buf, sizeof(msg_buf), "%s", fmt_msg);
            }
            msg_buf[sizeof(msg_buf) - 1] = '\0';
            ui_font_draw_clipped(UI_FONT_SMALL, text_x, ry, text_w, th->text_main, msg_buf);
            if (!ui_ctx_base_input_blocked(ctx) && ui_input_hit(in, text_x, ry - 2.0f * s, text_w, item_h)) {
                ctx->tooltip.active   = 1;
                ctx->tooltip.anchor_x = text_x;
                ctx->tooltip.anchor_y = ry;
                ctx->tooltip.anchor_w = text_w;
                ctx->tooltip.anchor_h = item_h;
                strncpy(ctx->tooltip.title, ui_i18n_ui("warn.missing_assets.title", "Missing Asset Packs Detected"),
                        sizeof(ctx->tooltip.title) - 1);
                ctx->tooltip.title[sizeof(ctx->tooltip.title) - 1] = '\0';
                strncpy(ctx->tooltip.body, msg_buf, sizeof(ctx->tooltip.body) - 1);
                ctx->tooltip.body[sizeof(ctx->tooltip.body) - 1] = '\0';
                ctx->tooltip.extra[0] = '\0';
            }
        }
    }
}

static void render_overview_cards(ui_ctx_t *ctx, const ov_asset_warn_t *aw)
{
    const ui_theme_t *th = ctx->theme;
    const ui_input_frame_t *in = ctx->in;
    float s = ctx->scale;
    float x = ctx->lay.view_x;
    float w = ctx->lay.view_w - 14.0f * s;
    float sy = 0.0f, cy = 0.0f;

    /* ---- Card 0: Missing Asset Packs Warning (if any enabled pack is missing) ---- */
    if (aw && aw->total_count > 0) {
        render_asset_warning_card(ctx, aw->missing_hd, aw->missing_portpak,
                                  aw->missing_menghuo, aw->menghuo_missing_vid);
    }

    /* ---- Card A: Live Runtime Telemetry Summary ---- */
    {
        float card_h = 92.0f * s;
        if (ui_layout_alloc_row(&ctx->lay, card_h + 10.0f * s, &sy, &cy)) {
            d3d_pipe_mode_t pm = d3d_scene_pipe_cur_mode();
            const char *mode_str = (pm == D3D_PIPE_MODE_DLSS) ? "DLSS/DLAA"
                                 : (pm == D3D_PIPE_MODE_MSAA) ? "MSAA"
                                 : "Native";
            int sid = gfx_stage_prof_id();
            const char *st_name = (sid >= 0)
                ? ui_i18n_stage_name(sid, gfx_stage_prof_name(sid))
                : ui_i18n_ui("table.not_in_battle", "Menu / None");
            const sm5_exe_info_t *exe = sm5_exe_get_info();
            const char *exe_tag = (exe && exe->profile && exe->profile->lang_tag)
                                ? exe->profile->lang_tag : "?";
            const sm5_param_t *hd_p = sm5_param_find("HD", "Enable");
            int hd_on = (hd_p && hd_p->value_ptr) ? (*(const int *)hd_p->value_ptr != 0) : 0;

            float cell_w = (w - 28.0f * s) * 0.25f;
            float cx0 = x + 14.0f * s;
            float row1_y = sy + 12.0f * s;
            float row2_y = sy + 48.0f * s;
            char b0[64], b1[64], b2[64], b3[64];

            ui_gfx_round_rect(x, sy, w, card_h, 8.0f * s, th->card_bg, 1.0f, th->card_border);

            /* Row 1: FPS | Resolution | Render Mode | Active Stage */
            _snprintf(b0, sizeof(b0), "%.1f FPS (%.1fms)", g_perf.cur_fps, g_perf.cur_ms);
            _snprintf(b1, sizeof(b1), "%ux%u", ctx->bb_w, ctx->bb_h);
            _snprintf(b2, sizeof(b2), "%s", mode_str);
            _snprintf(b3, sizeof(b3), "%s", st_name);
            b0[sizeof(b0) - 1] = b1[sizeof(b1) - 1] = b2[sizeof(b2) - 1] = b3[sizeof(b3) - 1] = '\0';

            ui_font_draw_clipped(UI_FONT_SMALL, cx0 + cell_w * 0.0f, row1_y, cell_w - 8.0f * s,
                                 th->text_dim, ui_i18n_ui("ov.stat_fps", "Framerate"));
            ui_font_draw_clipped(UI_FONT_BODY,  cx0 + cell_w * 0.0f, row1_y + 16.0f * s, cell_w - 8.0f * s,
                                 th->accent_bright, b0);

            ui_font_draw_clipped(UI_FONT_SMALL, cx0 + cell_w * 1.0f, row1_y, cell_w - 8.0f * s,
                                 th->text_dim, ui_i18n_ui("ov.stat_res", "Resolution"));
            ui_font_draw_clipped(UI_FONT_BODY,  cx0 + cell_w * 1.0f, row1_y + 16.0f * s, cell_w - 8.0f * s,
                                 th->text_main, b1);

            ui_font_draw_clipped(UI_FONT_SMALL, cx0 + cell_w * 2.0f, row1_y, cell_w - 8.0f * s,
                                 th->text_dim, ui_i18n_ui("ov.stat_mode", "Render Pipeline"));
            ui_font_draw_clipped(UI_FONT_BODY,  cx0 + cell_w * 2.0f, row1_y + 16.0f * s, cell_w - 8.0f * s,
                                 th->badge_live, b2);

            ui_font_draw_clipped(UI_FONT_SMALL, cx0 + cell_w * 3.0f, row1_y, cell_w - 8.0f * s,
                                 th->text_dim, ui_i18n_ui("ov.stat_stage", "Active Stage"));
            ui_font_draw_clipped(UI_FONT_BODY,  cx0 + cell_w * 3.0f, row1_y + 16.0f * s, cell_w - 8.0f * s,
                                 th->text_main, b3);

            /* Row 2: 1% Low | HD Assets | EXE Profile | Overlay Perf */
            {
                ui_gfx_stats_t gs;
                ui_gfx_get_stats(&gs);
                int hd_missing = (aw && aw->missing_hd);
                _snprintf(b0, sizeof(b0), "%.1f FPS", g_perf.low1_fps);
                _snprintf(b1, sizeof(b1), "%s",
                          hd_missing ? ui_i18n_ui("ov.stat_hd_missing", "ON (No Packs)")
                                     : (hd_on ? ui_i18n_ui("common.on", "ON")
                                              : ui_i18n_ui("common.off", "OFF")));
                _snprintf(b2, sizeof(b2), "EXE:%s | %s", exe_tag, ui_i18n_active_code());
                _snprintf(b3, sizeof(b3), "%u DC / %u us", gs.draw_calls, gs.last_cpu_us);
                b0[sizeof(b0) - 1] = b1[sizeof(b1) - 1] = b2[sizeof(b2) - 1] = b3[sizeof(b3) - 1] = '\0';

                ui_font_draw_clipped(UI_FONT_SMALL, cx0 + cell_w * 0.0f, row2_y, cell_w - 8.0f * s,
                                     th->text_dim, ui_i18n_ui("ov.stat_low1", "1% Low FPS"));
                ui_font_draw_clipped(UI_FONT_SMALL, cx0 + cell_w * 0.0f, row2_y + 16.0f * s, cell_w - 8.0f * s,
                                     th->text_main, b0);

                ui_font_draw_clipped(UI_FONT_SMALL, cx0 + cell_w * 1.0f, row2_y, cell_w - 8.0f * s,
                                     th->text_dim, ui_i18n_ui("ov.stat_hd", "HD Textures"));
                ui_font_draw_clipped(UI_FONT_SMALL, cx0 + cell_w * 1.0f, row2_y + 16.0f * s, cell_w - 8.0f * s,
                                     hd_missing ? th->badge_conflict : (hd_on ? th->badge_live : th->text_sub), b1);

                ui_font_draw_clipped(UI_FONT_SMALL, cx0 + cell_w * 2.0f, row2_y, cell_w - 8.0f * s,
                                     th->text_dim, ui_i18n_ui("ov.stat_profile", "Host & Language"));
                ui_font_draw_clipped(UI_FONT_SMALL, cx0 + cell_w * 2.0f, row2_y + 16.0f * s, cell_w - 8.0f * s,
                                     th->text_main, b2);

                ui_font_draw_clipped(UI_FONT_SMALL, cx0 + cell_w * 3.0f, row2_y, cell_w - 8.0f * s,
                                     th->text_dim, ui_i18n_ui("ov.stat_ui", "Menu Cost"));
                ui_font_draw_clipped(UI_FONT_SMALL, cx0 + cell_w * 3.0f, row2_y + 16.0f * s, cell_w - 8.0f * s,
                                     th->text_sub, b3);
            }
        }
    }

    /* ---- Card B: One-Click Quality Presets (4 presets, exact-match highlight) ---- */
    {
        float inner_w = w - 28.0f * s;
        float gap = 8.0f * s;
        float bh = 30.0f * s;
        float row_gap = 6.0f * s;
        float max_lbl_w = 0.0f;
        int cols, rows, i;
        float card_h;

        for (i = 0; i < OV_PRESET_COUNT; i++) {
            const char *lbl = ui_i18n_ui(k_presets[i].i18n_key, k_presets[i].fallback_label);
            float lw = ui_font_measure_width(UI_FONT_BODY, lbl);
            if (lw > max_lbl_w) max_lbl_w = lw;
        }
        cols = (inner_w >= (max_lbl_w + 22.0f * s) * (float)OV_PRESET_COUNT +
                           gap * (float)(OV_PRESET_COUNT - 1))
               ? OV_PRESET_COUNT : 2;
        rows = (OV_PRESET_COUNT + cols - 1) / cols;
        card_h = 28.0f * s + (float)rows * bh + (float)(rows - 1) * row_gap + 10.0f * s;

        if (ui_layout_alloc_row(&ctx->lay, card_h + 12.0f * s, &sy, &cy)) {
            float bw = (inner_w - gap * (float)(cols - 1)) / (float)cols;
            int active_preset = preset_get_active_index();

            ui_gfx_round_rect(x, sy, w, card_h, 8.0f * s, th->card_bg, 1.0f, th->card_border);
            ui_font_draw(UI_FONT_SMALL, x + 14.0f * s, sy + 8.0f * s, th->text_sub,
                         ui_i18n_ui("ov.presets_title", "Quick Presets (config/presets/*.ini)"));

            for (i = 0; i < OV_PRESET_COUNT; i++) {
                int r = i / cols;
                int c = i % cols;
                float bx = x + 14.0f * s + (float)c * (bw + gap);
                float by = sy + 28.0f * s + (float)r * (bh + row_gap);
                const char *lbl = ui_i18n_ui(k_presets[i].i18n_key, k_presets[i].fallback_label);
                int hov = !ui_ctx_base_input_blocked(ctx) && ui_input_hit(in, bx, by, bw, bh);

                if (hov) {
                    ctx->tooltip.active   = 1;
                    ctx->tooltip.anchor_x = bx;
                    ctx->tooltip.anchor_y = by;
                    ctx->tooltip.anchor_w = bw;
                    ctx->tooltip.anchor_h = bh;
                    strncpy(ctx->tooltip.title, lbl, sizeof(ctx->tooltip.title) - 1);
                    ctx->tooltip.title[sizeof(ctx->tooltip.title) - 1] = '\0';
                    strncpy(ctx->tooltip.body,
                            ui_i18n_ui(k_presets[i].tip_key, k_presets[i].tip_fallback),
                            sizeof(ctx->tooltip.body) - 1);
                    ctx->tooltip.body[sizeof(ctx->tooltip.body) - 1] = '\0';
                    ctx->tooltip.extra[0] = '\0';
                }

                if (ui_widget_button(ctx, UI_WID_PRESET_BASE + (uint32_t)i,
                                     bx, by, bw, bh, lbl, (i == active_preset), 0, 0)) {
                    apply_preset_file(i);
                }
            }
        }
    }
}

/* ============================================================================
 * 6. Full 9-Category Main Menu Frame Renderer
 * ============================================================================ */
static void cycle_active_language(void)
{
    uint32_t cnt = ui_i18n_lang_count();
    int cur, next;
    const ui_lang_info_t *info;
    const sm5_param_t *lp;

    if (cnt <= 1u)
        return;

    cur  = ui_i18n_active_index();
    next = (cur + 1) % (int)cnt;
    info = ui_i18n_lang_at((uint32_t)next);
    if (!info)
        return;

    lp = sm5_param_find("Overlay", "Language");
    if (lp) {
        sm5_param_set_string(lp, info->code, 1);
    } else {
        strncpy(g_ov_cfg.language, info->code, sizeof(g_ov_cfg.language) - 1);
        g_ov_cfg.language[sizeof(g_ov_cfg.language) - 1] = '\0';
        ui_i18n_request_language(g_ov_cfg.language);
    }
}

static void render_main_menu(const ui_input_frame_t *in)
{
    ui_ctx_t *ctx = &g_ui_ctx;
    const ui_theme_t *th;
    uint32_t bb_w, bb_h;
    float s, panel_w, panel_h, px, py, side_w;
    float content_x, content_w, content_y, content_h;
    float top_h, foot_h;
    uint32_t panel_bg;
    int dirty_cnt = 0, restart_cnt = 0;
    int i, search_active;
    ov_asset_warn_t aw;

    collect_asset_warnings(&aw);

    if (InterlockedExchange(&g_ov.reset_transient, 0) != 0) {
        ui_ctx_reset_transient(ctx);
        g_menu.search_focused = 0;
        g_menu.fade_alpha     = 1.0f;
        g_presets_need_reload = 1;
        ui_input_set_text_focus(0);
    }

    if (g_menu.search_focused && !ui_input_is_text_focus())
        g_menu.search_focused = 0;

    if (!g_snap.captured)
        snap_capture();

    /* Alt / L3 live preview fade easing (1 - exp(-16*dt)); suppressed during Alt+F4 */
    {
        float eff_peek = compute_clamped_peek_opacity(g_ov_cfg.opacity, g_ov_cfg.peek_opacity);
        if (in->key_down[VK_F4] || in->key_pressed[VK_F4]) {
            g_menu.fade_alpha = 1.0f;
        } else {
            float target = in->preview_fade_held ? eff_peek : 1.0f;
            float k = 1.0f - expf(-16.0f * in->dt);
            g_menu.fade_alpha += (target - g_menu.fade_alpha) * k;
            if (fabsf(target - g_menu.fade_alpha) < 0.002f)
                g_menu.fade_alpha = target;
        }
    }

    ui_ctx_begin_frame(ctx, in, g_ov_cfg.theme, g_ov_cfg.opacity, g_menu.fade_alpha);
    th   = ctx->theme;
    bb_w = ctx->bb_w;
    bb_h = ctx->bb_h;
    s    = ctx->scale;

    snap_dirty_summary(&dirty_cnt, &restart_cnt);

    /* Global menu shortcuts when no popup/exclusive input is active */
    if (!ui_ctx_base_input_blocked(ctx) && !g_menu.search_focused && !ui_input_is_text_focus()) {
        if (in->nav_search) {
            g_menu.search_focused = 1;
            ui_input_set_text_focus(1);
            ctx->popup_consumed_input = 1;
        } else if (in->nav_tab_prev) {
            g_menu.active_cat = (g_menu.active_cat + OV_CAT_COUNT - 1) % OV_CAT_COUNT;
            ctx->lay.scroll_y = ctx->lay.scroll_target = 0.0f;
            ctx->focus_wid = UI_WID_NONE;
            ctx->nav_need_scroll = 0;
        } else if (in->nav_tab_next) {
            g_menu.active_cat = (g_menu.active_cat + 1) % OV_CAT_COUNT;
            ctx->lay.scroll_y = ctx->lay.scroll_target = 0.0f;
            ctx->focus_wid = UI_WID_NONE;
            ctx->nav_need_scroll = 0;
        } else if (in->pad_pressed & UI_PAD_Y) {
            g_menu.show_advanced = !g_menu.show_advanced;
            ctx->nav_need_scroll = 0;
        } else if (in->pad_pressed & UI_PAD_START) {
            if (dirty_cnt > 0)
                snap_save_config();
        }
    }

    /* Responsive centered panel (§2.2: max 1260x800*s, ultrawide safe) */
    panel_w = (float)bb_w * 0.86f;
    panel_h = (float)bb_h * 0.84f;
    if (panel_w > 1260.0f * s) panel_w = 1260.0f * s;
    if (panel_h >  800.0f * s) panel_h =  800.0f * s;
    px = floorf(((float)bb_w - panel_w) * 0.5f);
    py = floorf(((float)bb_h - panel_h) * 0.5f);

    side_w    = floorf(216.0f * s);
    top_h     = floorf(56.0f * s);
    foot_h    = floorf(66.0f * s);
    content_x = px + side_w + 16.0f * s;
    content_w = panel_w - side_w - 28.0f * s;
    content_y = py + top_h + 6.0f * s;
    content_h = panel_h - top_h - foot_h - 10.0f * s;

    panel_bg = ui_color_with_alpha(th->panel_bg, (uint8_t)(ctx->opacity * 255.0f + 0.5f));

    ui_gfx_set_layer(UI_LAYER_BASE);
    ui_gfx_set_global_alpha(ctx->global_alpha);

    /* 1. Scrim + main glass panel */
    ui_gfx_rect(0.0f, 0.0f, (float)bb_w, (float)bb_h, th->scrim);
    ui_gfx_shadow(px, py, panel_w, panel_h, 12.0f * s, 22.0f * s, th->shadow);
    ui_gfx_round_rect(px, py, panel_w, panel_h, 12.0f * s, panel_bg, 1.0f, th->panel_border);

    /* 2. Left 9-Category Sidebar */
    ui_gfx_round_rect(px + 1.0f, py + 1.0f, side_w, panel_h - 2.0f, 11.0f * s,
                      th->sidebar_bg, 0.0f, 0u);
    ui_gfx_rect(px + side_w, py + 1.0f, 1.0f, panel_h - 2.0f, th->divider);

    /* Brand header: SM5MOD + version pill, author wxhwz + clickable GitHub link */
    {
        float bx = px + 14.0f * s;
        float by = py + 12.0f * s;
        float bw = side_w - 28.0f * s;
        const char *brand_str = SM5_MOD_NAME_STR;
        const char *ver_str   = "v" SM5_MOD_VERSION_STR;
        float brand_w = ui_font_measure_width(UI_FONT_TITLE, brand_str);
        float title_h = ui_font_line_height(UI_FONT_TITLE);
        float small_h = ui_font_line_height(UI_FONT_SMALL);
        float ver_w   = ui_font_measure_width(UI_FONT_SMALL, ver_str);
        float pill_w  = ver_w + 10.0f * s;
        float pill_h  = small_h + 4.0f * s;
        float pill_x  = bx + brand_w + 8.0f * s;
        float pill_y  = by + (title_h - pill_h) * 0.5f;

        int   pill_drawn = 0;

        ui_font_draw(UI_FONT_TITLE, bx, by, th->accent_bright, brand_str);
        if (pill_x + pill_w <= bx + bw + 2.0f * s) {
            ui_gfx_round_rect(pill_x, pill_y, pill_w, pill_h, 4.0f * s,
                              ui_color_with_alpha(th->accent, 34u), 1.0f,
                              ui_color_with_alpha(th->accent, 110u));
            ui_font_draw(UI_FONT_SMALL, pill_x + 5.0f * s, pill_y + 2.0f * s,
                         th->accent_bright, ver_str);
            pill_drawn = 1;
        }

        /* Second line: "by wxhwz" (with version fallback if row 1 is narrow) + clickable "GitHub" link */
        {
            char author_buf[64];
            const char *gh_lbl = "GitHub";
            float row2_y  = py + 41.0f * s;
            float gh_tw   = ui_font_measure_width(UI_FONT_SMALL, gh_lbl);
            float gh_pad  = 5.0f * s;
            float gh_w    = gh_tw + gh_pad * 2.0f;
            float gh_h    = small_h + 4.0f * s;
            float gh_x    = bx + bw - gh_w;
            float gh_y    = row2_y - 2.0f * s;
            float auth_mw = gh_x - bx - 6.0f * s;
            int   gh_hov  = !ui_ctx_base_input_blocked(ctx) && !g_menu.search_focused &&
                            ui_input_hit(in, gh_x, gh_y, gh_w, gh_h);
            uint32_t gh_col = gh_hov ? th->accent_bright : th->accent;

            if (pill_drawn) {
                _snprintf(author_buf, sizeof(author_buf), "%s %s",
                          ui_i18n_ui("menu.author_by", "by"), SM5_MOD_AUTHOR_STR);
            } else {
                _snprintf(author_buf, sizeof(author_buf), "%s | %s %s",
                          ver_str, ui_i18n_ui("menu.author_by", "by"), SM5_MOD_AUTHOR_STR);
            }
            author_buf[sizeof(author_buf) - 1] = '\0';

            if (auth_mw > 24.0f * s) {
                ui_font_draw_clipped(UI_FONT_SMALL, bx, row2_y, auth_mw,
                                     th->text_sub, author_buf);
            }

            if (gh_hov) {
                ui_gfx_round_rect(gh_x, gh_y, gh_w, gh_h, 4.0f * s,
                                  th->row_hover_bg, 1.0f,
                                  ui_color_with_alpha(th->accent, 120u));
                ctx->tooltip.active   = 1;
                ctx->tooltip.anchor_x = gh_x;
                ctx->tooltip.anchor_y = gh_y;
                ctx->tooltip.anchor_w = gh_w;
                ctx->tooltip.anchor_h = gh_h;
                strncpy(ctx->tooltip.title, "GitHub", sizeof(ctx->tooltip.title) - 1);
                ctx->tooltip.title[sizeof(ctx->tooltip.title) - 1] = '\0';
                strncpy(ctx->tooltip.body,
                        ui_i18n_ui("menu.github.tip", "Open project repository in browser"),
                        sizeof(ctx->tooltip.body) - 1);
                ctx->tooltip.body[sizeof(ctx->tooltip.body) - 1] = '\0';
                strncpy(ctx->tooltip.extra, SM5_MOD_GITHUB_URL, sizeof(ctx->tooltip.extra) - 1);
                ctx->tooltip.extra[sizeof(ctx->tooltip.extra) - 1] = '\0';

                if (in->mouse_pressed[UI_MOUSE_LEFT]) {
                    if (open_external_url(SM5_MOD_GITHUB_URL)) {
                        ui_overlay_toast(
                            ui_i18n_ui("toast.github_opened", "Opening GitHub in browser..."),
                            2.6f);
                    } else {
                        ui_overlay_toast(
                            ui_i18n_ui("toast.github_failed", "Failed to open GitHub link"),
                            3.0f);
                    }
                }
            }
            ui_font_draw(UI_FONT_SMALL, gh_x + gh_pad, row2_y, gh_col, gh_lbl);
            ui_gfx_rect(gh_x + gh_pad, row2_y + small_h - 1.0f, gh_tw, 1.0f,
                        ui_color_with_alpha(gh_col, gh_hov ? 230u : 150u));
        }
    }
    ui_gfx_rect(px + 14.0f * s, py + 64.0f * s, side_w - 28.0f * s, 1.0f, th->divider);

    /* Sidebar zone keyboard/gamepad navigation */
    if (!ui_ctx_base_input_blocked(ctx) && !g_menu.search_focused &&
        ctx->focus_zone == UI_ZONE_SIDEBAR) {
        if (in->nav_up) {
            g_menu.active_cat = (g_menu.active_cat + OV_CAT_COUNT - 1) % OV_CAT_COUNT;
            ctx->lay.scroll_y = ctx->lay.scroll_target = 0.0f;
            ctx->focus_wid = UI_WID_NONE;
            ctx->nav_need_scroll = 0;
        } else if (in->nav_down) {
            g_menu.active_cat = (g_menu.active_cat + 1) % OV_CAT_COUNT;
            ctx->lay.scroll_y = ctx->lay.scroll_target = 0.0f;
            ctx->focus_wid = UI_WID_NONE;
            ctx->nav_need_scroll = 0;
        } else if (in->nav_right || in->nav_confirm) {
            ctx->focus_zone = UI_ZONE_CONTENT;
            ctx->focus_wid  = UI_WID_NONE;
            ctx->nav_need_scroll = 0;
            ctx->popup_consumed_input = 1;
        }
    }

    {
        float cat_top = py + 72.0f * s;
        float cat_avail = panel_h - 150.0f * s;
        float row_step = floorf(cat_avail / (float)OV_CAT_COUNT);
        float ih;
        if (row_step > 42.0f * s) row_step = 42.0f * s;
        if (row_step < 28.0f * s) row_step = 28.0f * s;
        ih = row_step - 4.0f * s;

        for (i = 0; i < OV_CAT_COUNT; i++) {
            float iy = cat_top + (float)i * row_step;
            float ix = px + 10.0f * s;
            float iw = side_w - 20.0f * s;
            int sel = (g_menu.active_cat == i && !g_menu.search_buf[0]);
            int focused = (ctx->focus_zone == UI_ZONE_SIDEBAR && g_menu.active_cat == i);
            int hov = !ui_ctx_base_input_blocked(ctx) && !g_menu.search_focused &&
                      ui_input_hit(in, ix, iy, iw, ih);

            if (hov && in->mouse_pressed[UI_MOUSE_LEFT]) {
                g_menu.active_cat = i;
                g_menu.search_buf[0] = '\0';
                ctx->lay.scroll_y = ctx->lay.scroll_target = 0.0f;
                ctx->focus_zone = UI_ZONE_CONTENT;
                ctx->focus_wid = UI_WID_NONE;
                ctx->nav_need_scroll = 0;
                sel = 1;
            }
            if (sel || focused) {
                ui_gfx_round_rect_grad(ix, iy, iw, ih, 6.0f * s,
                                       th->accent_hl_top, th->accent_hl_bot,
                                       1.0f, focused ? th->accent_bright : th->card_border);
                ui_gfx_round_rect(ix, iy + 5.0f * s, 3.0f * s, ih - 10.0f * s, 1.5f * s,
                                  th->accent_bar, 0.0f, 0u);
            } else if (hov) {
                ui_gfx_round_rect(ix, iy, iw, ih, 6.0f * s, th->row_hover_bg, 0.0f, 0u);
            }
            int cat_warn = (i == 0 && aw.total_count > 0) ||
                           (i == 5 && aw.missing_hd) ||
                           (i == 8 && (aw.missing_portpak || aw.missing_menghuo));
            float text_max_w = cat_warn ? (iw - 34.0f * s) : (iw - 18.0f * s);
            ui_font_draw_clipped(UI_FONT_BODY, ix + 13.0f * s,
                                 iy + (ih - ui_font_line_height(UI_FONT_BODY)) * 0.5f,
                                 text_max_w,
                                 (sel || focused) ? th->accent_bright : th->text_main,
                                 ui_i18n_ui(k_categories[i].i18n_key, k_categories[i].fallback_name));
            if (cat_warn) {
                float dot_h = 16.0f * s;
                float dot_w = 16.0f * s;
                float dot_x = ix + iw - dot_w - 6.0f * s;
                float dot_y = iy + (ih - dot_h) * 0.5f;
                ui_gfx_round_rect(dot_x, dot_y, dot_w, dot_h, dot_h * 0.5f,
                                  ui_color_with_alpha(th->badge_conflict, 44u), 1.0f,
                                  th->badge_conflict);
                ui_widget_draw_text_centered_clipped(UI_FONT_SMALL, dot_x, dot_y, dot_w, dot_h,
                                                     1.0f, th->badge_conflict, "!");
            }
        }
    }

    /* Sidebar bottom: quick language cycle button + active input mode badge */
    {
        float lby = py + panel_h - 68.0f * s;
        float lbw = side_w - 24.0f * s;
        float lbh = 26.0f * s;
        char lbuf[64];
        _snprintf(lbuf, sizeof(lbuf), "%s", ui_i18n_active_name());
        lbuf[sizeof(lbuf) - 1] = '\0';
        if (ui_widget_button(ctx, UI_WID_LANG_CYCLE, px + 12.0f * s, lby, lbw, lbh,
                             lbuf, 0, ui_i18n_lang_count() <= 1u, 0) &&
            !g_menu.search_focused) {
            cycle_active_language();
        }
        ui_widget_badge(ctx, px + 12.0f * s, py + panel_h - 34.0f * s,
                        (in->active_mode == UI_INPUT_MODE_PAD) ? th->badge_stage : th->badge_live,
                        (in->active_mode == UI_INPUT_MODE_PAD)
                            ? ui_i18n_ui("mode.pad", "GAMEPAD")
                            : ui_i18n_ui("mode.kbm", "KBM"));
    }

    /* 3. Top Header Bar (Category Title + Live Search Box + Basic/Advanced Toggle) */
    {
        float hdr_y = py + 12.0f * s;
        float ctrl_h = 30.0f * s;
        float adv_w = 112.0f * s;
        float adv_x = content_x + content_w - adv_w;
        float search_w = 270.0f * s;
        float search_x = adv_x - search_w - 10.0f * s;
        float title_max_w = search_x - content_x - 10.0f * s;
        const char *hdr_title;

        if (search_x < content_x + 140.0f * s) {
            search_w = 180.0f * s;
            search_x = adv_x - search_w - 8.0f * s;
            title_max_w = search_x - content_x - 8.0f * s;
        }

        search_active = (g_menu.search_buf[0] != '\0');
        hdr_title = search_active
            ? ui_i18n_ui("search.title", "Search Results")
            : ui_i18n_ui(k_categories[g_menu.active_cat].i18n_key,
                         k_categories[g_menu.active_cat].fallback_name);

        if (title_max_w > 24.0f * s) {
            ui_font_draw_clipped(UI_FONT_SUBTITLE, content_x,
                                 hdr_y + (ctrl_h - ui_font_line_height(UI_FONT_SUBTITLE)) * 0.5f,
                                 title_max_w, th->accent_bright, hdr_title);
        }

        /* Search Box (I4 text input + Ctrl+V UTF-8 paste + Pinyin SearchIndex) */
        {
            int s_hov = (!ui_ctx_base_input_blocked(ctx) || g_menu.search_focused) &&
                        ui_input_hit(in, search_x, hdr_y, search_w, ctrl_h);
            float clr_w = search_active ? 24.0f * s : 0.0f;
            float clr_x = search_x + search_w - clr_w;
            int clr_hov = search_active && ui_input_hit(in, clr_x, hdr_y, clr_w, ctrl_h);

            if (g_menu.search_focused) {
                uint32_t res = ui_input_edit_text(in, g_menu.search_buf, sizeof(g_menu.search_buf));
                if (res & UI_TEXT_EDITED) {
                    ctx->lay.scroll_y = ctx->lay.scroll_target = 0.0f;
                    ctx->focus_wid = UI_WID_NONE;
                    ctx->nav_need_scroll = 0;
                }
                if (res & UI_TEXT_CANCELLED) {
                    g_menu.search_buf[0]  = '\0';
                    g_menu.search_focused = 0;
                    ui_input_set_text_focus(0);
                    ctx->lay.scroll_y = ctx->lay.scroll_target = 0.0f;
                    ctx->focus_wid = UI_WID_NONE;
                    ctx->nav_need_scroll = 0;
                    ctx->popup_consumed_input = 1;
                } else if ((res & UI_TEXT_SUBMITTED) ||
                           (in->mouse_pressed[UI_MOUSE_LEFT] && !s_hov)) {
                    g_menu.search_focused = 0;
                    ui_input_set_text_focus(0);
                    ctx->popup_consumed_input = 1;
                }
                if (clr_hov && in->mouse_pressed[UI_MOUSE_LEFT]) {
                    g_menu.search_buf[0]  = '\0';
                    g_menu.search_focused = 0;
                    ui_input_set_text_focus(0);
                    ctx->lay.scroll_y = ctx->lay.scroll_target = 0.0f;
                    ctx->focus_wid = UI_WID_NONE;
                    ctx->nav_need_scroll = 0;
                    ctx->popup_consumed_input = 1;
                }
            } else if (!ui_ctx_base_input_blocked(ctx)) {
                if (clr_hov && in->mouse_pressed[UI_MOUSE_LEFT]) {
                    g_menu.search_buf[0] = '\0';
                    ctx->lay.scroll_y = ctx->lay.scroll_target = 0.0f;
                    ctx->focus_wid = UI_WID_NONE;
                    ctx->nav_need_scroll = 0;
                    ctx->popup_consumed_input = 1;
                } else if (s_hov && in->mouse_pressed[UI_MOUSE_LEFT]) {
                    g_menu.search_focused = 1;
                    ui_input_set_text_focus(1);
                    ctx->popup_consumed_input = 1;
                }
            }

            ui_gfx_round_rect(search_x, hdr_y, search_w, ctrl_h, 6.0f * s,
                              g_menu.search_focused ? th->ctrl_focus_bg : th->ctrl_bg,
                              1.0f,
                              (g_menu.search_focused || s_hov) ? th->accent_bright : th->ctrl_border);

            {
                const char *disp = g_menu.search_buf[0]
                    ? g_menu.search_buf
                    : ui_i18n_ui("search.placeholder", "Search (Ctrl+F / Pinyin)...");
                uint32_t col = g_menu.search_buf[0] ? th->text_main : th->text_dim;
                float tx = search_x + 10.0f * s;
                float ty = hdr_y + (ctrl_h - ui_font_line_height(UI_FONT_SMALL)) * 0.5f;
                float max_tw = search_w - 20.0f * s - clr_w;
                ui_font_draw_clipped(UI_FONT_SMALL, tx, ty, max_tw, col, disp);

                if (g_menu.search_focused && fmodf(ctx->caret_blink, 1.0f) < 0.55f) {
                    float cw = g_menu.search_buf[0]
                             ? ui_font_measure_width(UI_FONT_SMALL, g_menu.search_buf)
                             : 0.0f;
                    if (cw > max_tw) cw = max_tw;
                    ui_gfx_rect(tx + cw + 1.0f, hdr_y + 6.0f * s, 1.5f * s, ctrl_h - 12.0f * s,
                                th->accent_bright);
                }
            }

            if (search_active) {
                float xlh = ui_font_line_height(UI_FONT_SMALL);
                ui_font_draw(UI_FONT_SMALL, clr_x + 7.0f * s, hdr_y + (ctrl_h - xlh) * 0.5f,
                             clr_hov ? th->accent_bright : th->text_sub, "x");
            }
        }

        /* Basic / Advanced Mode Toggle Button */
        {
            const char *adv_lbl = g_menu.show_advanced
                ? ui_i18n_ui("topbar.advanced_on",  "Advanced: ON")
                : ui_i18n_ui("topbar.advanced_off", "Basic View");
            if (ui_widget_button(ctx, UI_WID_ADV_TOGGLE, adv_x, hdr_y, adv_w, ctrl_h,
                                 adv_lbl, g_menu.show_advanced, 0, 0)) {
                g_menu.show_advanced = !g_menu.show_advanced;
                ctx->nav_need_scroll = 0;
            }
        }

        ui_gfx_rect(content_x, py + top_h - 1.0f, content_w, 1.0f, th->divider);
    }

    /* 4. Single-Pass Fixed-Row Scrollable Content Area (§2.5.1) */
    ui_layout_begin(ctx, content_x, content_y, content_w, content_h);

    search_active = (g_menu.search_buf[0] != '\0');
    if (search_active) {
        /* Global search across all non-hidden params (includes Advanced params) */
        uint32_t n = sm5_param_count();
        uint32_t idx;
        int match_cnt = 0;

        for (idx = 0u; idx < n; idx++) {
            const sm5_param_t *p = sm5_param_at(idx);
            if (!p || (p->flags & SM5_PF_HIDDEN))
                continue;
            if (param_matches_search(p, g_menu.search_buf)) {
                ui_widget_param_row(ctx, p);
                match_cnt++;
            }
        }

        if (match_cnt == 0) {
            float sy = 0.0f, cy = 0.0f;
            if (ui_layout_alloc_row(&ctx->lay, 48.0f * s, &sy, &cy)) {
                ui_font_draw(UI_FONT_BODY, content_x + 12.0f * s, sy + 14.0f * s,
                             th->text_dim,
                             ui_i18n_ui("search.no_results", "No matching parameters found."));
            }
        }
    } else {
        const ov_category_t *cat = &k_categories[g_menu.active_cat];
        int card_slot = g_menu.active_cat * OV_MAX_SECS_CAT;

        if (g_menu.active_cat == 0)
            render_overview_cards(ctx, &aw);
        else if (g_menu.active_cat == 5 && aw.missing_hd)
            render_asset_warning_card(ctx, 1, 0, 0, 0u);
        else if (g_menu.active_cat == 8 && (aw.missing_portpak || aw.missing_menghuo))
            render_asset_warning_card(ctx, 0, aw.missing_portpak, aw.missing_menghuo, aw.menghuo_missing_vid);

        for (i = 0; i < cat->sec_count; i++) {
            render_section_card(ctx, card_slot + i, cat->sections[i], g_menu.show_advanced);
        }

        /* Fallback on last tab (Content & Menu): surface any unmapped future sections */
        if (g_menu.active_cat == OV_CAT_COUNT - 1) {
            const char *seen[16];
            int seen_cnt = 0;
            uint32_t n = sm5_param_count();
            uint32_t pi;
            for (pi = 0u; pi < n; pi++) {
                const sm5_param_t *p = sm5_param_at(pi);
                int k, dup = 0;
                if (!p || !p->section || (p->flags & SM5_PF_HIDDEN))
                    continue;
                if (section_is_mapped_to_any_cat(p->section))
                    continue;
                for (k = 0; k < seen_cnt; k++) {
                    if (_stricmp(seen[k], p->section) == 0) { dup = 1; break; }
                }
                if (!dup && seen_cnt < (int)SM5_ARRAY_LEN(seen)) {
                    int fb_slot;
                    seen[seen_cnt++] = p->section;
                    fb_slot = OV_CAT_COUNT * OV_MAX_SECS_CAT + seen_cnt - 1;
                    if (fb_slot < OV_MAX_CARDS) {
                        render_section_card(ctx, fb_slot,
                                            p->section, g_menu.show_advanced);
                    }
                }
            }
        }
    }

    ui_layout_end(ctx);

    /* 5. Footer: Save Target / Dirty & Restart Banner + Save / Discard Buttons + Hints */
    {
        float fy = py + panel_h - foot_h;
        float btn_h = 28.0f * s;
        float btn_y = fy + 8.0f * s;
        const char *rst_lbl = ui_i18n_ui("footer.restore_defaults", "Restore Defaults");
        float rst_w  = ui_font_measure_width(UI_FONT_BODY, rst_lbl) + 22.0f * s;
        float disc_w = 108.0f * s;
        float save_w = 122.0f * s;
        float save_x = content_x + content_w - save_w;
        float disc_x = save_x - disc_w - 8.0f * s;
        float rst_x;
        char status_buf[192];

        if (rst_w < 118.0f * s) rst_w = 118.0f * s;
        if (rst_w > 176.0f * s) rst_w = 176.0f * s;
        rst_x = disc_x - rst_w - 8.0f * s;

        ui_gfx_rect(content_x, fy, content_w, 1.0f, th->divider);

        /* Target file & dirty/restart summary */
        {
            char tgt_buf[96];
            const char *save_path = sm5_config_get_save_target();
            const char *sl1 = save_path ? strrchr(save_path, '\\') : NULL;
            const char *sl2 = save_path ? strrchr(save_path, '/') : NULL;
            const char *sep = (sl1 && sl2) ? (sl1 > sl2 ? sl1 : sl2) : (sl1 ? sl1 : sl2);
            const char *fname = sep ? (sep + 1) : (save_path && save_path[0] ? save_path : "sm5mod.ini");
            if (sm5_config_has_local_ini())
                _snprintf(tgt_buf, sizeof(tgt_buf), "%s (Diff)", fname);
            else
                _snprintf(tgt_buf, sizeof(tgt_buf), "%s", fname);
            tgt_buf[sizeof(tgt_buf) - 1] = '\0';
            const char *tgt = tgt_buf;
            if (restart_cnt > 0) {
                _snprintf(status_buf, sizeof(status_buf), "%s: %s  |  %s: %d (%s: %d)",
                          ui_i18n_ui("footer.target", "Target"), tgt,
                          ui_i18n_ui("footer.unsaved", "Unsaved"), dirty_cnt,
                          ui_i18n_ui("footer.restart_req", "Restart Required"), restart_cnt);
            } else if (dirty_cnt > 0) {
                _snprintf(status_buf, sizeof(status_buf), "%s: %s  |  %s: %d",
                          ui_i18n_ui("footer.target", "Target"), tgt,
                          ui_i18n_ui("footer.unsaved", "Unsaved"), dirty_cnt);
            } else {
                _snprintf(status_buf, sizeof(status_buf), "%s: %s  |  %s",
                          ui_i18n_ui("footer.target", "Target"), tgt,
                          ui_i18n_ui("footer.clean", "All changes saved"));
            }
            status_buf[sizeof(status_buf) - 1] = '\0';

            ui_font_draw_clipped(UI_FONT_SMALL, content_x,
                                 btn_y + (btn_h - ui_font_line_height(UI_FONT_SMALL)) * 0.5f,
                                 rst_x - content_x - 10.0f * s,
                                 (restart_cnt > 0) ? th->badge_restart
                                 : (dirty_cnt > 0) ? th->accent_bright
                                 : th->text_sub,
                                 status_buf);
        }

        if (!ui_ctx_base_input_blocked(ctx) &&
            (ui_input_hit(in, rst_x, btn_y, rst_w, btn_h) || ctx->focus_wid == UI_WID_BTN_RESTORE)) {
            ctx->tooltip.active   = 1;
            ctx->tooltip.anchor_x = rst_x;
            ctx->tooltip.anchor_y = btn_y;
            ctx->tooltip.anchor_w = rst_w;
            ctx->tooltip.anchor_h = btn_h;
            strncpy(ctx->tooltip.title, rst_lbl, sizeof(ctx->tooltip.title) - 1);
            ctx->tooltip.title[sizeof(ctx->tooltip.title) - 1] = '\0';
            strncpy(ctx->tooltip.body,
                    ui_i18n_ui("footer.restore_defaults.tip",
                               "Reset all tuneable settings to sm5mod.ini defaults (preserves HD/VFS/Audio/Save paths)"),
                    sizeof(ctx->tooltip.body) - 1);
            ctx->tooltip.body[sizeof(ctx->tooltip.body) - 1] = '\0';
            ctx->tooltip.extra[0] = '\0';
        }
        if (ui_widget_button(ctx, UI_WID_BTN_RESTORE, rst_x, btn_y, rst_w, btn_h,
                             rst_lbl, 0, 0, 0)) {
            restore_all_defaults_two_phase();
        }
        if (ui_widget_button(ctx, UI_WID_BTN_DISCARD, disc_x, btn_y, disc_w, btn_h,
                             ui_i18n_ui("footer.discard", "Discard"),
                             0, (dirty_cnt == 0), 0)) {
            snap_discard_two_phase();
        }
        if (ui_widget_button(ctx, UI_WID_BTN_SAVE, save_x, btn_y, save_w, btn_h,
                             ui_i18n_ui("footer.save", "Save Config"),
                             (dirty_cnt > 0), 0, 0)) {
            snap_save_config();
        }

        /* Bottom dynamic KBM / Gamepad hint strip */
        {
            const char *hint = (in->active_mode == UI_INPUT_MODE_PAD)
                ? ui_i18n_ui("footer.hint_pad",
                             "[LB/RB] Category   [D-Pad] Navigate   [A] Edit   [X] Reset   [Y] Advanced   [Start] Save   [L3] Preview   [B] Close")
                : ui_i18n_ui("footer.hint_kbm",
                             "[Ctrl+F] Search   [Wheel/Arrows] Navigate   [DblClick] Exact Num   [RightClick] Reset   [Alt] Preview   [Esc] Close");
            ui_font_draw_clipped(UI_FONT_SMALL, content_x, fy + foot_h - 22.0f * s,
                                 content_w, th->text_dim, hint);
        }
    }

    /* 6. Render deferred popups / 35-stage drawer / edge-clamped tooltip on UI_LAYER_POPUP */
    ui_ctx_end_frame(ctx);

    /* Close menu on Esc/B only if no popup/text/hotkey/search consumed it this frame */
    if (!ui_ctx_base_input_blocked(ctx) && !g_menu.search_focused && !ui_input_is_text_focus() &&
        (in->nav_cancel || in->gamepad_toggle_triggered)) {
        ui_overlay_set_open(0);
    }

    ui_gfx_set_global_alpha(1.0f);
}

/* ============================================================================
 * 7. Corner Toast & PresentFrame Callback
 * ============================================================================ */
static void render_toast_if_active(float y_offset)
{
    char msg[256];
    DWORD now = GetTickCount();
    int active = 0;

    if (!InterlockedCompareExchange(&g_ov.toast_active, 0, 0))
        return;

    AcquireSRWLockShared(&g_ov.toast_lock);
    if ((int32_t)(g_ov.toast_expire_ms - now) > 0 && g_ov.toast_msg[0]) {
        strncpy(msg, g_ov.toast_msg, sizeof(msg) - 1);
        msg[sizeof(msg) - 1] = '\0';
        active = 1;
    }
    ReleaseSRWLockShared(&g_ov.toast_lock);

    if (!active) {
        int cleared = 0;
        AcquireSRWLockExclusive(&g_ov.toast_lock);
        now = GetTickCount();
        if (!((int32_t)(g_ov.toast_expire_ms - now) > 0 && g_ov.toast_msg[0])) {
            InterlockedExchange(&g_ov.toast_active, 0);
            cleared = 1;
        }
        ReleaseSRWLockExclusive(&g_ov.toast_lock);
        if (cleared)
            sync_present_cb();
        return;
    }

    ui_widget_render_toast_ex(ui_theme_get(g_ov_cfg.theme), ui_gfx_scale(),
                              ui_gfx_bb_w(), y_offset, msg);
}

static uint32_t current_mod_bits(void)
{
    uint32_t m = 0u;
    if (GetKeyState(VK_CONTROL) & 0x8000) m |= WIN_MOD_CTRL;
    if (GetKeyState(VK_MENU)    & 0x8000) m |= WIN_MOD_ALT;
    if (GetKeyState(VK_SHIFT)   & 0x8000) m |= WIN_MOD_SHIFT;
    return m;
}

static int on_overlay_toggle_msg(UINT msg, WPARAM wp, LPARAM lp)
{
    uint32_t packed, want_vk, want_mods;

    if (msg != WM_KEYDOWN && msg != WM_SYSKEYDOWN)
        return 0;
    if (lp & (1 << 30))
        return 0;

    packed    = g_ov_cfg.toggle_hotkey;
    want_vk   = packed & 0xFFFFu;
    want_mods = (packed >> 16) & 0x7u;
    if (want_vk == 0u)
        return 0;

    if ((uint32_t)wp == want_vk && current_mod_bits() == want_mods) {
        ui_overlay_toggle();
        return 1;
    }
    return 0;
}

static void on_overlay_sys_msg(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp)
{
    ui_input_on_sys_msg(hWnd, msg, wp, lp);

    if (msg == WM_KILLFOCUS || (msg == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE)) {
        InterlockedExchange(&g_ov.reset_transient, 1);
    } else if (msg == WM_CLOSE) {
        InterlockedExchange(&g_ov.reset_transient, 1);
        ui_overlay_set_open(0);
    } else if (msg == WM_DESTROY) {
        InterlockedExchange(&g_ov.shutting_down, 1);
        InterlockedExchange(&g_ov.reset_transient, 1);
        ui_overlay_set_open(0);
        InterlockedExchange(&g_ov.toast_active, 0);
        InterlockedExchange(&g_ov.boot_warn_pending, 0);
        sync_present_cb();
    }
}

static void on_gfx_size_changed(uint32_t bb_w, uint32_t bb_h, float eff_scale)
{
    ui_ctx_reset_transient(&g_ui_ctx);
    g_menu.search_focused = 0;
    ui_input_set_text_focus(0);
    ui_font_on_scale_changed(eff_scale);
    SM5_LOGI("ui_ov", "BackBuffer/scale changed -> %ux%u (eff_scale=%.2f)",
             bb_w, bb_h, eff_scale);
}

static void on_overlay_present(void *id3d_dev, void *ksg_dev)
{
    void *atlas_tex;
    int is_open;
    int has_toast;
    int has_hud;
    float hud_h = 0.0f;
    (void)ksg_dev;

    if (InterlockedCompareExchange(&g_ov.shutting_down, 0, 0) != 0)
        return;

    is_open   = (InterlockedCompareExchange(&g_ov.open, 0, 0) != 0);
    has_toast = (InterlockedCompareExchange(&g_ov.toast_active, 0, 0) != 0);
    has_hud   = (g_ov_cfg.perf_hud != 0);

    if (!is_open) {
        if (g_ov_cfg.gamepad_toggle && ui_input_poll_closed_gamepad_toggle()) {
            ui_overlay_set_open(1);
            is_open = (InterlockedCompareExchange(&g_ov.open, 0, 0) != 0);
        }
        if (!is_open && !has_toast && !has_hud &&
            InterlockedCompareExchange(&g_ov.boot_warn_pending, 0, 0) == 0)
            return;
    }

    if (is_open || has_hud)
        perf_sample_frame();

    /* Apply any staged language hot-switch safely on render thread before font_begin_frame */
    ui_i18n_sync_render_thread();

    /* Fire one-shot boot warning toast on first presented frame if any asset pack is missing */
    if (InterlockedExchange(&g_ov.boot_warn_pending, 0) != 0) {
        ov_asset_warn_t bw;
        collect_asset_warnings(&bw);
        if (bw.total_count > 0) {
            char items[160];
            char toast[256];
            items[0] = '\0';
            if (bw.missing_hd) {
                strncat(items, ui_i18n_ui("warn.item_hd", "HD Textures"),
                        sizeof(items) - strlen(items) - 1);
            }
            if (bw.missing_portpak) {
                if (items[0]) strncat(items, ", ", sizeof(items) - strlen(items) - 1);
                strncat(items, ui_i18n_ui("warn.item_portpak", "PortPak"),
                        sizeof(items) - strlen(items) - 1);
            }
            if (bw.missing_menghuo) {
                if (items[0]) strncat(items, ", ", sizeof(items) - strlen(items) - 1);
                strncat(items, ui_i18n_ui("warn.item_menghuo", "Meng Huo"),
                        sizeof(items) - strlen(items) - 1);
            }
            _snprintf(toast, sizeof(toast), "%s: %s",
                      ui_i18n_ui("toast.missing_assets", "Missing asset packs"), items);
            toast[sizeof(toast) - 1] = '\0';
            ui_overlay_toast(toast, 6.0f);
            has_toast = 1;
        } else {
            sync_present_cb();
            if (!is_open && !has_toast && !has_hud)
                return;
        }
    }

    if (!ui_gfx_begin_frame(id3d_dev, g_ov_cfg.ui_scale))
        return;

    if (!ui_font_begin_frame(id3d_dev, ui_gfx_scale())) {
        ui_gfx_end_frame(id3d_dev, NULL);
        return;
    }

    if (is_open) {
        ui_input_frame_t in;
        ui_input_begin_frame(ui_gfx_bb_w(), ui_gfx_bb_h(), &in);
        render_main_menu(&in);
    }

    if (has_hud)
        hud_h = render_perf_hud();

    render_toast_if_active(hud_h > 0.0f ? (hud_h - 16.0f * ui_gfx_scale()) : 0.0f);

    atlas_tex = ui_font_flush_atlas(id3d_dev);
    ui_gfx_end_frame(id3d_dev, atlas_tex);
}

/* ============================================================================
 * 8. Public API
 * ============================================================================ */
void ui_overlay_register_params(void)
{
    sm5_param_register_list(k_overlay_params, SM5_ARRAY_LEN(k_overlay_params));
}

int ui_overlay_install(void)
{
    if (InterlockedCompareExchange(&g_ov.installed, 1, 0) != 0)
        return 1;

    InitializeSRWLock(&g_ov.cb_lock);
    InitializeSRWLock(&g_ov.toast_lock);
    InterlockedExchange(&g_ov.open, 0);
    InterlockedExchange(&g_ov.shutting_down, 0);
    InterlockedExchange(&g_ov.toast_active, 0);
    InterlockedExchange(&g_ov.boot_warn_pending, 0);
    InterlockedExchange(&g_ov.reset_transient, 0);

    if (!ui_gfx_init() || !ui_font_init() || !ui_input_init()) {
        SM5_LOGE("ui_ov", "Failed to initialize overlay gfx/font/input backend");
        ui_input_shutdown(0);
        ui_font_shutdown(0);
        ui_gfx_shutdown(0);
        InterlockedExchange(&g_ov.installed, 0);
        return 0;
    }

    perf_reset();
    clamp_peek_below_opacity();
    g_presets_need_reload      = 1;
    g_menu.last_applied_preset = -1;
    g_menu.fade_alpha          = 1.0f;
    ui_i18n_init(g_ov_cfg.language);
    ui_ctx_init(&g_ui_ctx);

    ui_gfx_set_size_changed_cb(on_gfx_size_changed);
    win_input_set_overlay_toggle_cb(on_overlay_toggle_msg);
    win_input_set_overlay_wndproc(ui_input_on_wndmsg);
    win_input_set_overlay_sys_cb(on_overlay_sys_msg);

    {
        ov_asset_warn_t bw;
        collect_asset_warnings(&bw);
        if (bw.total_count > 0) {
            SM5_LOGW("ui_ov", "Missing asset pack warning at boot (hd=%d portpak=%d menghuo=%d vid=%u)",
                     bw.missing_hd, bw.missing_portpak, bw.missing_menghuo,
                     (unsigned)bw.menghuo_missing_vid);
            InterlockedExchange(&g_ov.boot_warn_pending, 1);
        }
    }

    sync_present_cb();

    SM5_LOGI("ui_ov", "Overlay Phase 7E installed (ToggleHotkey=0x%08X, Theme=%s, Lang=%s, PerfHud=%d)",
             g_ov_cfg.toggle_hotkey, ui_theme_name(g_ov_cfg.theme),
             ui_i18n_active_code(), g_ov_cfg.perf_hud);
    return 1;
}

void ui_overlay_shutdown(int proc_term)
{
    if (InterlockedCompareExchange(&g_ov.installed, 0, 1) == 0)
        return;

    InterlockedExchange(&g_ov.shutting_down, 1);
    InterlockedExchange(&g_ov.open, 0);
    InterlockedExchange(&g_ov.toast_active, 0);
    InterlockedExchange(&g_ov.boot_warn_pending, 0);

    AcquireSRWLockExclusive(&g_ov.cb_lock);
    d3d_hub_set_overlay_cb(NULL);
    ReleaseSRWLockExclusive(&g_ov.cb_lock);
    win_input_set_overlay_toggle_cb(NULL);
    win_input_set_overlay_wndproc(NULL);
    win_input_set_overlay_sys_cb(NULL);
    win_input_set_overlay_capture(0, 0, 0);

    if (!proc_term) {
        snap_free();
        preset_cache_free_all();
    }

    ui_i18n_shutdown(proc_term);
    ui_input_shutdown(proc_term);
    ui_font_shutdown(proc_term);
    ui_gfx_shutdown(proc_term);
}

int ui_overlay_is_open(void)
{
    return (InterlockedCompareExchange(&g_ov.open, 0, 0) != 0);
}

void ui_overlay_set_open(int open)
{
    LONG want = open ? 1 : 0;
    LONG prev;

    if (!InterlockedCompareExchange(&g_ov.installed, 0, 0))
        return;
    if (want && InterlockedCompareExchange(&g_ov.shutting_down, 0, 0))
        want = 0;

    prev = InterlockedExchange(&g_ov.open, want);
    if (prev == want)
        return;

    InterlockedExchange(&g_ov.reset_transient, 1);
    ui_input_on_overlay_open_changed(want ? 1 : 0);
    win_input_set_overlay_capture(want ? 1 : 0, want ? 1 : 0, want ? 1 : 0);
    sync_present_cb();
}

void ui_overlay_toggle(void)
{
    ui_overlay_set_open(!ui_overlay_is_open());
}

void ui_overlay_toast(const char *utf8_msg, float duration_sec)
{
    DWORD dur_ms;
    if (!InterlockedCompareExchange(&g_ov.installed, 0, 0))
        return;
    if (!utf8_msg || !utf8_msg[0])
        return;

    if (duration_sec < 0.5f) duration_sec = 0.5f;
    if (duration_sec > 15.0f) duration_sec = 15.0f;
    dur_ms = (DWORD)(duration_sec * 1000.0f);

    AcquireSRWLockExclusive(&g_ov.toast_lock);
    strncpy(g_ov.toast_msg, utf8_msg, sizeof(g_ov.toast_msg) - 1);
    g_ov.toast_msg[sizeof(g_ov.toast_msg) - 1] = '\0';
    g_ov.toast_expire_ms = GetTickCount() + dur_ms;
    InterlockedExchange(&g_ov.toast_active, 1);
    ReleaseSRWLockExclusive(&g_ov.toast_lock);

    sync_present_cb();
}
