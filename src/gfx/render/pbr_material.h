/* ============================================================================
 * pbr_material.h - Per-Pixel GGX PBR, Hemisphere Ambient, Analytical IBL &
 *                  Companion BC5 Normal Mapping (51 Offline SM3.0 Shaders)
 *
 * Uses d3d_hub matched VS+PS pair resolution so all stock game shader handles
 * remain untouched (compatible with MSAA Z-Replay, DLSS velocity, and cascade
 * shadows).
 *
 * Exposes:
 *   - Native Phase 6 companion normal map registration API (lock-free reader)
 *   - Phase 5I super-resolution mip-bias callback slot
 * ============================================================================ */
#ifndef SM5_GFX_PBR_MATERIAL_H
#define SM5_GFX_PBR_MATERIAL_H

#include "sm5_core.h"

typedef float (*gfx_pbr_sr_mipbias_cb_t)(void);

void gfx_pbr_register_params(void);
int  gfx_pbr_install(void);
void gfx_pbr_shutdown(int proc_term);

int  gfx_pbr_is_active(void);

/* Native Phase 6 companion BC5 normal map registry (thread-safe writer,
 * lock-free seqlock render-thread reader).
 * NOTE: Callers releasing D3DPOOL_DEFAULT normal textures before Device::Reset
 * MUST invoke gfx_pbr_clear_normal_maps() on the render/reset thread so s8..s10
 * are unbound immediately; off-thread calls defer unbinding to the next view. */
void gfx_pbr_register_normal_map(void *albedo_tex, void *normal_tex);
void gfx_pbr_unregister_normal_map(void *albedo_tex);
void gfx_pbr_clear_normal_maps(void);

/* Optional super-resolution mip-bias provider (registered by Phase 5I DLSS). */
void gfx_pbr_set_sr_mipbias_cb(gfx_pbr_sr_mipbias_cb_t cb);

#endif /* SM5_GFX_PBR_MATERIAL_H */
