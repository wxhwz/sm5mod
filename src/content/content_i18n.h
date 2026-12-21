/* ============================================================================
 * content_i18n.h - Multi-Language String Tables for Special Content Port
 *
 * Centralizes all localized ANSI/Big5/Shift-JIS/Latin1 strings injected into
 * the game UI (gallery movie titles, Sound Test scenario labels, SP weapons,
 * Meng Huo strings) so porting to EN / JP / SC EXEs only adds a language table
 * without touching feature logic.
 * ============================================================================ */
#ifndef SM5_CONTENT_I18N_H
#define SM5_CONTENT_I18N_H

#include "sm5_core.h"

#define CONTENT_I18N_MOVIE_EXT_COUNT   64u
#define CONTENT_I18N_BGM_EXT_COUNT      3u
#define CONTENT_I18N_SP_WEAPON_COUNT   18u
#define CONTENT_I18N_FACTION_EXT_COUNT  3u
#define CONTENT_I18N_STAGE_EXT_COUNT    5u
#define CONTENT_I18N_OFFICER_EXT_COUNT  5u

typedef struct content_bgm_label_s {
    const char *line1;
    const char *line2;
} content_bgm_label_t;

typedef struct content_sp_weapon_name_s {
    uint32_t    wid;
    const char *name;
} content_sp_weapon_name_t;

/* Returns localized movie title for movie_id in [192..255] (index = movie_id - 192).
 * Selects table from active sm5_exe_profile()->ansi_codepage (TW Big5 vs EN Latin1 fallback). */
const char *content_i18n_movie_title_ext(uint32_t ext_idx);

/* Returns localized Sound Test battle name for bgm_id in [40..42] (index = bgm_id - 40). */
const char *content_i18n_bgm_scen_ext(uint32_t ext_idx);

/* Returns official 2-line English track title for bgm_id in [40..42] (language-neutral). */
const content_bgm_label_t *content_i18n_bgm_label_ext(uint32_t ext_idx);

/* Returns localized SP weapon name entry (idx in 0..17). */
const content_sp_weapon_name_t *content_i18n_sp_weapon_entry(uint32_t idx);

/* Returns localized Special scenario strings (factions 17..19, stages 24..28, gate25, officers 326..330). */
const char *content_i18n_faction_ext(uint32_t ext_idx);
const char *content_i18n_stage_ext(uint32_t ext_idx);
const char *content_i18n_gate25_name(void);
const char *content_i18n_officer_ext(uint32_t ext_idx);

/* Returns localized Meng Huo / Yi Ji / Meng Huo weapon (tier 0..2) names. */
const char *content_i18n_menghuo_name(void);
const char *content_i18n_yiji_name(void);
const char *content_i18n_menghuo_weapon_name(uint32_t tier);

#endif /* SM5_CONTENT_I18N_H */
