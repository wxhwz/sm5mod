/* ============================================================================
 * velocity_m1.h - Selective Dynamic-Object Velocity Buffer Pass (Skinned /
 *                 Rigid / Cloth) & Scoped SR Negative MipLODBias Tracker
 *
 * Integrates exclusively through d3d_hub (shader + scoped tracker) and
 * sm5_hook (4 pure-GPR scene scope hooks). Zero buffers allocated when DLSS
 * is disabled.
 * ============================================================================ */
#ifndef SM5_GFX_VELOCITY_M1_H
#define SM5_GFX_VELOCITY_M1_H

#include "sm5_core.h"

typedef struct gfx_vel_m1_stats_s {
    uint32_t draws_recorded;     /* Total dynamic draws recorded in DrawPlayerView */
    uint32_t draws_replayed;     /* Moving dynamic draws actually replayed */
    uint32_t draws_skipped_same; /* Skipped because cur==prev pose (handled by 64-bit M0) */
    uint32_t draws_skipped_dist; /* Skipped because beyond max_dist (handled by 64-bit M0) */
    uint32_t draws_skin;         /* Type A skinned draws replayed */
    uint32_t draws_rigid;        /* Type B rigid draws replayed */
    uint32_t draws_cloth;        /* Type C cloth draws replayed */
    uint32_t draws_stage_dyn;    /* Moving stage objects (ships/gates/catapults) recorded */
    uint32_t draws_new_obj;      /* New objects without prev-frame history */
    uint32_t hist_entries;       /* Entries stored in current frame history bank */
    uint32_t arena_vec4_used;    /* Float4 slots used in current frame arena */
    uint32_t overflows;          /* Overflow counter (should stay 0) */
    uint32_t rec_us;             /* Replay CPU submission time (us) */
} gfx_vel_m1_stats_t;

/* Returns 1 if all required VAs and d3d_hub are ready for M1 velocity hooks. */
int  gfx_vel_m1_can_install(void);

/* Installs 4 pure-GPR dynamic-scope hooks, allocates double-buffered history
 * banks lazily, and registers with d3d_hub. */
int  gfx_vel_m1_install(void);
void gfx_vel_m1_shutdown(int proc_term);

/* Device / lifecycle management (rawdev = IDirect3DDevice9*) */
void gfx_vel_m1_ensure_device(void *rawdev);
void gfx_vel_m1_release_device(int full_release);

/* Scoped negative MipLODBias during SR DrawPlayerView (stages 0..7) */
void  gfx_vel_m1_set_sr_mipbias(void *rawdev, int active, float bias_delta);
float gfx_vel_m1_get_sr_mipbias(void);

/* Per-frame scene bracket around RG_BattleFrame_DrawPlayerView_R112 */
void gfx_vel_m1_begin_frame(void *rawdev, void *expected_rt0,
                            int enable_m1, int include_stage_dyn,
                            int include_nozwrite, int skip_static,
                            const float cam_eye[3], float max_dist);
void gfx_vel_m1_end_record(void);

/* Replay moving dynamic draws into T_mv_dyn (A16B16G16R16F) with Early-Z against ds_surf.
 * Returns 1 if T_mv_dyn contains valid dynamic pixels for host CS, 0 if skipped/empty. */
int  gfx_vel_m1_replay(void *rawdev,
                       void *mv_dyn_surf,
                       void *ds_surf,
                       int w, int h,
                       int reset_flag,
                       float depth_bias,
                       const float jit_vp[16],
                       const float unjit_vp[16],
                       const float prev_unjit_vp[16],
                       gfx_vel_m1_stats_t *out_stats);

#endif /* SM5_GFX_VELOCITY_M1_H */
