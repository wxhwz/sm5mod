/* ============================================================================
 * shadow_cascade.h - Shadow Map Resolution, Dual-Cascade Near/Far & Soft PCSS
 *
 * Consolidates:
 *   - Stock Far shadow map resolution scaling (512..8192, default 4096)
 *   - World-locked texel-snapped orthographic Near cascade (512..8192, default 4096)
 *   - Near stage/unit AABB culling & Far behind-camera/distance culling
 *   - Terrain shadow overlay (LNDB) atmospheric scattering & fog synchronization
 *   - Contact-hardening Vogel/Poisson PCSS soft shadows (ps_2_b, offline-compiled)
 *   - Native direct API for fps_shadow_rate.c (Near-only sub-frame redraw) and
 *     future Phase 5F/5G consumers (gfx_shadow_info_t)
 * ============================================================================ */
#ifndef GFX_SHADOW_CASCADE_H
#define GFX_SHADOW_CASCADE_H

#include "sm5_core.h"

/* Exported live cascade shadow state for downstream volumetric/PBR shaders */
typedef struct gfx_shadow_info_s {
    int   valid;
    void *near_raw_tex;     /* IDirect3DTexture9* (Near cascade depth map) */
    void *far_raw_tex;      /* IDirect3DTexture9* (Far cascade depth map)  */
    float m_near_uv[16];    /* row-vector world -> Near shadow UV matrix   */
    float m_far_uv[16];     /* row-vector world -> Far shadow UV matrix    */
    int   near_size;
    int   far_size;
} gfx_shadow_info_t;

void gfx_shadow_cascade_register_params(void);
int  gfx_shadow_cascade_install(void);
void gfx_shadow_cascade_shutdown(int proc_term);

/* Status & live info queries */
int  gfx_shadow_cascade_is_active(void);
int  gfx_shadow_cascade_is_fog_active(void);
void gfx_shadow_cascade_get_flags(int *out_cascade_ready, int *out_soft_live);
int  gfx_shadow_cascade_get_info(gfx_shadow_info_t *out);
void gfx_shadow_cascade_get_lndb_stats(float *out_base_a, float *out_eff_alpha,
                                       float *out_eff_tint);

/* Native direct interface for fps_shadow_rate.c (zero GetProcAddress overhead) */
void gfx_shadow_cascade_set_unit_cull(int enable);
int  gfx_shadow_cascade_run_near_only(int view_idx);
void gfx_shadow_cascade_get_unit_cull_stats(uint32_t *out_kept, uint32_t *out_total);

/* Optional shadow-pass begin/end observer (e.g. DLSS async collection / GPU profiling) */
void gfx_shadow_cascade_set_pass_cb(void (*on_begin)(void), void (*on_end)(void));

#endif /* GFX_SHADOW_CASCADE_H */
