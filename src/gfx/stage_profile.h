/* ============================================================================
 * stage_profile.h - Per-Weather-Group & Per-Stage (35-Map) Render Profile Router
 *
 * Single source of truth for active battle map ID, weather/sky classification,
 * and 3-tier profile inheritance:
 *
 *   Stage Override (35 maps)  -->  Weather Group (11 groups, G0..G10)  -->  Global INI
 *
 * Covers atmospheric fog (mode + clarity preset), physical water clarity,
 * PBR stage anti-solar backlight fill, and PBR hemisphere ambient strength.
 *
 * Sky-group mapping (0..34):
 *   - 0..22: verified from RG_StageEnv_MapTypeToSkyGroup_R98 (TW: 0x49C2F0)
 *   - 23..34: verified from PS3 Empires / PS2 Special tables (matching content_map)
 *   - G0 (clear noon) / G1 (clear day) -> sunny stages
 *   - G2..G10 -> haze/fog/overcast/night/dusk/dawn/blue/red-dusk/nanman
 *
 * Exposes a structured Weather-Group + 35-Stage table view via SM5_PARAM_TABLE
 * for the in-game overlay menu.
 * ============================================================================ */
#ifndef GFX_STAGE_PROFILE_H
#define GFX_STAGE_PROFILE_H

#include "sm5_core.h"

#define GFX_STAGE_COUNT      35
#define GFX_STAGE_MAX        36
#define GFX_STAGE_GROUP_MAX  11
#define GFX_STAGE_ID_UNKNOWN (-1)

/* Mutable profile record shared by Weather Groups (G0..G10), Per-Stage Overrides
 * (Stage00..Stage34), and the resolved runtime cache.
 * Sentinel conventions:
 *   - fog_mode:          Group: 0=vanilla, 1=custom;
 *                        Stage: -1=inherit group, 0=vanilla, 1=custom
 *   - clarity_preset:    -1=inherit parent (group->global), 0=classic, 1=clarity
 *   - water_clarity:     <0=inherit parent (group->global), else 0.05..20.0
 *   - pbr_stage_fill:    <0=inherit parent (group->global), else 0.00..1.50
 *   - pbr_hemi_strength: <0=inherit parent (group->global), else 0.00..1.50 */
typedef struct gfx_stage_rec_s {
    int32_t fog_mode;
    int32_t clarity_preset;
    float   water_clarity;
    float   pbr_stage_fill;
    float   pbr_hemi_strength;
    float   reserved[3];
} gfx_stage_rec_t;

/* Structured table descriptor exposed via SM5_PARAM_TABLE for overlay menu UI */
typedef struct gfx_stage_table_view_s {
    uint32_t             version;       /* 2 (Weather Groups + Per-Stage Overrides) */
    uint32_t             row_count;     /* GFX_STAGE_COUNT (35) */
    gfx_stage_rec_t     *rows;          /* Mutable per-stage array [row_count] */
    const uint8_t       *sky_groups;    /* Read-only sky group per stage [row_count] */
    const char *const   *stage_names;   /* Read-only stage labels [row_count] */
    const char *const   *group_names;   /* Read-only sky group labels [GFX_STAGE_GROUP_MAX] */
    void               (*on_table_edited)(void); /* Call after editing rows in menu */
    uint32_t             group_count;   /* GFX_STAGE_GROUP_MAX (11) */
    gfx_stage_rec_t     *group_rows;    /* Mutable per-weather-group array [group_count] */
} gfx_stage_table_view_t;

/* ---- Boot, Shutdown & Query API ---- */
void                   gfx_stage_prof_register_params(void);
int                    gfx_stage_prof_install(void);
void                   gfx_stage_prof_shutdown(void);

int                    gfx_stage_prof_is_active(void);
int                    gfx_stage_prof_id(void);
int                    gfx_stage_prof_group(int stage_id);
const char            *gfx_stage_prof_name(int stage_id);
const char            *gfx_stage_prof_group_name(int group_id);
uint32_t               gfx_stage_prof_gen(void);

/* Resolved effective record for active stage (hot path: 1 L1 load + 1 compare).
 * Returns NULL when StageProfile is disabled or stage ID is unknown. */
const gfx_stage_rec_t *gfx_stage_prof_cur(void);
int                    gfx_stage_prof_fog_on(void);
float                  gfx_stage_prof_water_clarity(void);
float                  gfx_stage_prof_pbr_stage_fill(void);
float                  gfx_stage_prof_pbr_hemi_strength(void);
void                   gfx_stage_prof_invalidate_cache(void);

/* Helpers for UI inspection, defaults comparison, and effective-value preview */
void                   gfx_stage_prof_get_group_defaults(int group_id, gfx_stage_rec_t *out);
void                   gfx_stage_prof_get_stage_defaults(int stage_id, gfx_stage_rec_t *out);
int                    gfx_stage_prof_group_is_default(int group_id, const gfx_stage_rec_t *r);
int                    gfx_stage_prof_stage_is_default(int stage_id, const gfx_stage_rec_t *r);
void                   gfx_stage_prof_resolve_stage(int stage_id, gfx_stage_rec_t *out);

/* Persistent override I/O (<mod_dir>\config\stage_profiles.ini).
 * Only non-default weather-group and per-stage rows are saved; loaded during install. */
int                    gfx_stage_prof_load_overrides(void);
int                    gfx_stage_prof_save_overrides(void);
int                    gfx_stage_prof_reset_defaults(void);

#endif /* GFX_STAGE_PROFILE_H */
