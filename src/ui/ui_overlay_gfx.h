/* ============================================================================
 * ui_overlay_gfx.h - D3D9Ex State-Isolated SDF & Glyph Overlay Renderer
 *
 * Renders the in-game mod menu using precompiled SM3.0 shaders
 * (shaders/compiled/overlay_ui_shaders.h) with:
 *   - Dual logical DrawLists (UI_LAYER_BASE + UI_LAYER_POPUP) batched by
 *     identical ScissorRect + texture into a single dynamic D3DPOOL_DEFAULT VB.
 *   - Full D3D9Ex state save/restore via d3d_hub_orig() (zero Pair Resolver
 *     pollution, explicit RT0/RT1..3/DS0/Viewport/Scissor/VDecl/FVF/SS/RS).
 *   - Independent BeginScene()/EndScene() pair inside PresentFrame.
 *   - Automatic BackBuffer size / scale change detection and d3d_hub lifecycle
 *     handling (PreReset / PostReset / Shutdown / proc_term).
 * ============================================================================ */
#ifndef UI_OVERLAY_GFX_H
#define UI_OVERLAY_GFX_H

#include "sm5_core.h"

/* Standard D3DCOLOR (0xAARRGGBB) helper */
#define UI_RGBA(r, g, b, a) \
    ((((uint32_t)(a) & 0xFFu) << 24) | (((uint32_t)(r) & 0xFFu) << 16) | \
     (((uint32_t)(g) & 0xFFu) <<  8) |  ((uint32_t)(b) & 0xFFu))

#define UI_RGB(r, g, b) UI_RGBA((r), (g), (b), 255u)

static inline uint32_t ui_color_with_alpha(uint32_t col, uint8_t a)
{
    return (col & 0x00FFFFFFu) | ((uint32_t)a << 24);
}

static inline uint32_t ui_color_mul_alpha(uint32_t col, float mul)
{
    uint32_t a;
    if (mul <= 0.0f) return (col & 0x00FFFFFFu);
    if (mul >= 1.0f) return col;
    a = (uint32_t)((float)((col >> 24) & 0xFFu) * mul + 0.5f);
    if (a > 255u) a = 255u;
    return (col & 0x00FFFFFFu) | (a << 24);
}

typedef enum ui_layer_e {
    UI_LAYER_BASE  = 0,
    UI_LAYER_POPUP = 1,
    UI_LAYER_COUNT = 2
} ui_layer_t;

typedef struct ui_gfx_stats_s {
    uint32_t bb_w;
    uint32_t bb_h;
    float    eff_scale;
    uint32_t draw_calls;
    uint32_t vtx_count;
    uint32_t last_cpu_us;
} ui_gfx_stats_t;

typedef void (*ui_gfx_size_changed_cb_t)(uint32_t bb_w, uint32_t bb_h, float eff_scale);

/* Initialize / subscribe to d3d_hub lifecycle (call once during boot). */
int  ui_gfx_init(void);
void ui_gfx_shutdown(int proc_term);

/* Register callback fired whenever BackBuffer (w, h) or effective scale changes. */
void ui_gfx_set_size_changed_cb(ui_gfx_size_changed_cb_t cb);

/* Frame begin/end (must run on the render thread inside PresentFrame callback).
 * Returns 1 if ready to accept draw commands, 0 if device unavailable/lost. */
int  ui_gfx_begin_frame(void *rawdev, float user_ui_scale);
void ui_gfx_end_frame(void *rawdev, void *default_atlas_tex);

/* Current frame dimensions & telemetry. */
uint32_t ui_gfx_bb_w(void);
uint32_t ui_gfx_bb_h(void);
float    ui_gfx_scale(void);
void     ui_gfx_get_stats(ui_gfx_stats_t *out);

/* Layer & global alpha control (for Alt/L3 preview fade & open/close easing). */
void ui_gfx_set_layer(ui_layer_t layer);
void ui_gfx_set_global_alpha(float alpha);

/* Scissor clip stack (per active layer; automatically intersected with parent & screen). */
void ui_gfx_push_clip(float x, float y, float w, float h);
void ui_gfx_pop_clip(void);

/* 2D SDF & Glyph Primitives (all coordinates in BackBuffer pixels). */
void ui_gfx_rect(float x, float y, float w, float h, uint32_t col_fill);

void ui_gfx_rect_grad(float x, float y, float w, float h,
                      uint32_t col_tl, uint32_t col_tr,
                      uint32_t col_bl, uint32_t col_br);

void ui_gfx_round_rect(float x, float y, float w, float h,
                       float radius, uint32_t col_fill,
                       float border_px, uint32_t col_border);

void ui_gfx_round_rect_grad(float x, float y, float w, float h,
                            float radius,
                            uint32_t col_top, uint32_t col_bot,
                            float border_px, uint32_t col_border);

void ui_gfx_shadow(float x, float y, float w, float h,
                   float radius, float blur_px, uint32_t col_shadow);

void ui_gfx_line(float x0, float y0, float x1, float y1,
                 float thickness, uint32_t col);

/* Textured A8 glyph quad (uses default_atlas_tex bound at ui_gfx_end_frame). */
void ui_gfx_glyph_quad(float x, float y, float w, float h,
                       float u0, float v0, float u1, float v1,
                       uint32_t col);

/* General RGBA texture quad (tex != NULL triggers its own batch). */
void ui_gfx_tex_quad(void *tex, float x, float y, float w, float h,
                     float u0, float v0, float u1, float v1,
                     uint32_t col);

#endif /* UI_OVERLAY_GFX_H */
