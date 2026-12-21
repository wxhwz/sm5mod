/* ============================================================================
 * atmo_fog.h - Atmospheric Scattering & Fog Control (Sky/World Separation)
 *
 * Hooks KsgCShaderStateManager Vf8ApplyImpl, ComputeScattering, and
 * CSkyPlane::Draw to provide:
 *   - Distance scaling, near-clear zone, density & master world-fog toggle
 *   - Per-stage sunny/non-sunny routing via stage_profile.h
 *   - Rayleigh/Mie clarity preset (soft cap, forward-scatter peak clamp,
 *     world-only haze floor scaling) with clean sky-dome separation
 *   - Live LNDB terrain shadow-fog synchronization helpers
 * ============================================================================ */
#ifndef GFX_RENDER_ATMO_FOG_H
#define GFX_RENDER_ATMO_FOG_H

#include "sm5_core.h"

void  gfx_fog_register_params(void);
int   gfx_fog_install(void);
void  gfx_fog_shutdown(void);

int   gfx_fog_is_active(void);
float gfx_fog_get_clarity_factor(void);
void  gfx_fog_invalidate_stage_cache(void);

/* Terrain shadow-fog (LNDB) synchronization helpers */
void  gfx_fog_sync_lndb_range(int *io_fog_en, float *io_start,
                              float *io_end, float io_cfog[4]);
void  gfx_fog_sync_lndb_scat_inputs(float *io_amb_scale, float io_beta_r[3],
                                    float *io_esun, float io_beta_m[3],
                                    float *io_g);
void  gfx_fog_sync_lndb_scat_post(float io_scat[16]);

#endif /* GFX_RENDER_ATMO_FOG_H */
