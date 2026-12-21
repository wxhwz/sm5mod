/* ============================================================================
 * shadow_coverage.h - Shadow Distance, Fade & Cascade Frustum Bounds
 *
 * Manages shadow projection coverage gates (capacity owned by slot_pools.c):
 *   - L1  Shadow far / expand / fade-start / fade-end (plus receiver NoFade)
 *   - L1b Static scene-object reference distance gate (when slot_pools ref table active)
 *   - L1c Oplw pass distance gate (when slot_pools ref table active)
 *   - L1d Shadow projection vertical tan() clamp angle
 *   - L1e Pre-vf4 full clip_box coverage + on-screen A-object accumulation
 * ============================================================================ */
#ifndef GFX_SHADOW_COVERAGE_H
#define GFX_SHADOW_COVERAGE_H

#include "sm5_core.h"

void  gfx_shadow_cov_register_params(void);
int   gfx_shadow_cov_install(void);
void  gfx_shadow_cov_shutdown(void);

int   gfx_shadow_cov_is_active(void);
float gfx_shadow_cov_get_ref_dist(void);

#endif /* GFX_SHADOW_COVERAGE_H */
