/* ============================================================================
 * ui_overlay_font.h - GDI32 On-Demand Dynamic CJK/Unicode Glyph Atlas
 *
 * Features:
 *   - Pure GDI32 (zero extra DLLs): UTF-8 decode + 3-level HFONT fallback chain
 *     driven by GetGlyphIndicesW(..., GGI_MARK_NONEXISTING_GLYPHS).
 *   - Dynamic 1024x1024 (scale <= 1.25, 1 MB) or 2048x2048 (scale > 1.25, 4 MB)
 *     D3DFMT_A8 SYSTEMMEM -> DEFAULT (Usage=0) atlas with dirty-row AddDirtyRect
 *     + UpdateTexture incremental upload.
 *   - Full-atlas frame-boundary reset (sets pending flag, resets at next frame
 *     start and re-rasterizes only visible glyphs on demand).
 *   - Accurate 65-level GGO_GRAY8_BITMAP scaling ((v * 255 + 32) >> 6) and
 *     fast-path whitespace handling.
 * ============================================================================ */
#ifndef UI_OVERLAY_FONT_H
#define UI_OVERLAY_FONT_H

#include "sm5_core.h"

typedef enum ui_font_slot_e {
    UI_FONT_SMALL    = 0,  /* ~13px @ 1080p: badges, tooltips, telemetry */
    UI_FONT_BODY     = 1,  /* ~16px @ 1080p: labels, values, body text */
    UI_FONT_SUBTITLE = 2,  /* ~18px @ 1080p: section / card headers (SemiBold) */
    UI_FONT_TITLE    = 3,  /* ~22px @ 1080p: main title (Bold) */
    UI_FONT_COUNT    = 4
} ui_font_slot_t;

typedef struct ui_font_stats_s {
    uint32_t atlas_size;
    uint32_t glyph_count;
    uint32_t atlas_resets;
    uint32_t shelf_y_used;
    uint32_t uploads_total;
} ui_font_stats_t;

int  ui_font_init(void);
void ui_font_shutdown(int proc_term);

/* Configure 3-level HFONT family fallback chain (NULL/empty keeps default).
 * Marks atlas for rebuild on next ui_font_begin_frame(). */
void ui_font_set_families(const wchar_t *primary,
                          const wchar_t *fallback1,
                          const wchar_t *fallback2);

/* Rebuild fonts & atlas when effective UI scale changes. */
void ui_font_on_scale_changed(float eff_scale);

/* D3D9Ex lifecycle hooks (called by ui_overlay_gfx). */
void ui_font_on_pre_reset(void);
void ui_font_on_device_shutdown(int proc_term);

/* Per-frame entry & GPU dirty-row upload (render thread). */
int   ui_font_begin_frame(void *rawdev, float eff_scale);
void *ui_font_flush_atlas(void *rawdev);

/* Text metrics & rendering (UTF-8 input). */
float ui_font_line_height(ui_font_slot_t slot);
float ui_font_measure_width(ui_font_slot_t slot, const char *utf8);
void  ui_font_measure(ui_font_slot_t slot, const char *utf8, float *out_w, float *out_h);

void  ui_font_draw(ui_font_slot_t slot, float x, float y, uint32_t col, const char *utf8);
void  ui_font_draw_clipped(ui_font_slot_t slot, float x, float y, float max_w,
                           uint32_t col, const char *utf8);

void  ui_font_get_stats(ui_font_stats_t *out);

/* Shared UTF-8 decoder helper (advances *pp, returns Unicode scalar or 0 at NUL). */
uint32_t ui_utf8_next(const char **pp);

#endif /* UI_OVERLAY_FONT_H */
