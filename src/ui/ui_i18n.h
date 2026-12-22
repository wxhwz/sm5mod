/* ============================================================================
 * ui_i18n.h - UTF-8 External Multi-Language Translation Engine
 *
 * Features:
 *   - Auto-discovers UTF-8 language packs in <mod_dir>\config\lang\*.ini
 *     with built-in "en-US" fallback when no external packs are present.
 *   - Single contiguous string pool + FNV-1a open-addressing hash table
 *     for O(1) (~20 ns) lookups across [UI], [Section], [Param], [Stage],
 *     and [SearchIndex] (offline ASCII pinyin / phonetic search tokens).
 *   - Supports Overlay.Language=auto (resolved via host EXE profile lang_tag
 *     and GetUserDefaultUILanguage()) and live hot-switching with automatic
 *     render-thread glyph atlas font-family rebuild.
 * ============================================================================ */
#ifndef UI_I18N_H
#define UI_I18N_H

#include "sm5_core.h"

struct sm5_param_s;

#define UI_I18N_MAX_LANGS 32u

typedef struct ui_lang_info_s {
    char    code[32];          /* e.g. "en-US", "zh-CN", "zh-TW" */
    char    display_name[64];  /* e.g. "English", "简体中文" */
    wchar_t font_primary[64];
    wchar_t font_fb1[64];
    wchar_t font_fb2[64];
    int     is_builtin;
} ui_lang_info_t;

/* Lifecycle (init scans config\lang\*.ini and loads initial language). */
int  ui_i18n_init(const char *initial_lang);
void ui_i18n_shutdown(int proc_term);

/* Rescan <mod_dir>\config\lang\*.ini for newly added language packs. */
void ui_i18n_rescan(void);

/* Enumerate discovered language packs (index 0 .. count-1). */
uint32_t              ui_i18n_lang_count(void);
const ui_lang_info_t *ui_i18n_lang_at(uint32_t idx);
int                   ui_i18n_active_index(void);
const char           *ui_i18n_active_code(void);
const char           *ui_i18n_active_name(void);

/* Request live language switch ("auto" or exact code such as "zh-CN").
 * Thread-safe: when called outside init, stages the switch so the render
 * thread applies it atomically at frame start (zero UAF on returned pointers). */
void ui_i18n_request_language(const char *code_or_auto);

/* Render-thread frame-start hook: applies any staged language switch and
 * pushes [Meta] font fallback families to ui_overlay_font.
 * Returns 1 if active language changed this frame, 0 otherwise. */
int  ui_i18n_sync_render_thread(void);

/* Monotonic counter incremented each time active language pack changes. */
uint32_t ui_i18n_generation(void);

/* ---- O(1) Lookup API (render thread; never returns NULL except search_index) ---- */
const char *ui_i18n_ui(const char *key, const char *fallback);
const char *ui_i18n_section(const char *section);
const char *ui_i18n_param_label(const struct sm5_param_s *p);
const char *ui_i18n_param_tip(const struct sm5_param_s *p);
const char *ui_i18n_param_enum(const struct sm5_param_s *p, int idx);
const char *ui_i18n_stage_name(int stage_id, const char *fallback);
const char *ui_i18n_search_index(const struct sm5_param_s *p);

#endif /* UI_I18N_H */
