/* ============================================================================
 * unit_lod_perf.h - Unit LOD (B1 + Smart LOD + Shadow LOD) & Animation Perf
 *
 * Includes:
 *   - B1 Force High Unit LOD / Smart Distance Unit LOD (0x508A60)
 *   - Smart Shadow LOD (0x508B70)
 *   - SSE2 Cubic Channel Sampler (0x66B280)
 *   - 4-Thread Worker Channel Load Balancer (0x505A90) + Worker NoSleep (0x688DE9)
 * ============================================================================ */
#ifndef SM5_GFX_UNIT_LOD_PERF_H
#define SM5_GFX_UNIT_LOD_PERF_H

#include "sm5_core.h"

typedef int (*gfx_unit_dist_fn_t)(const void *act, float *out_dist);

void gfx_unit_lod_register_params(void);
int  gfx_unit_lod_install(void);
int  gfx_unit_lod_is_smart_active(void);

/* Optional hook for Phase 5D (B74 shadow unit pool) to supply last-known distance */
void gfx_unit_lod_set_dist_fallback(gfx_unit_dist_fn_t fn);

#endif /* SM5_GFX_UNIT_LOD_PERF_H */
