/* ============================================================================
 * water_phys.h - Unified Physical Water Pipeline (Water_3_0 & WaterNS_3_0)
 *
 * Depth-aware leak-free refraction, Beer-Lambert depth absorption, in-shader
 * water SSR with 1024x1024 planar sky fallback, physical Schlick Fresnel,
 * dual-lobe GGX sun glints, sunlit shallow caustics, and animated shoreline
 * & obstacle contact foam.
 *
 * Ordering invariants in main.c:
 *   1) Call gfx_water_request_deps() BEFORE gfx_depth_install().
 *   2) Call gfx_water_install() STRICTLY AFTER gfx_lighting_install() so the
 *      opaque/transparent split captures GTAO-lit RT0 and reuses half-res
 *      R32F depth from lighting_gtao at 0 ms.
 * ============================================================================ */
#ifndef SM5_GFX_WATER_PHYS_H
#define SM5_GFX_WATER_PHYS_H

#include "sm5_core.h"

void gfx_water_register_params(void);

/* Must be called after INI/env load and BEFORE gfx_depth_install() so INTZ
 * depth texture creation is requested when [Water].Enable = 1. */
void gfx_water_request_deps(void);

int  gfx_water_install(void);
void gfx_water_shutdown(int proc_term);

int  gfx_water_is_active(void);

#endif /* SM5_GFX_WATER_PHYS_H */
