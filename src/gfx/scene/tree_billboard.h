/* ============================================================================
 * tree_billboard.h - B97: Tree Billboard Z-Push (Offline VS) & 3D AABB Rescue
 *
 * Fix A:
 *   Replaces STD-B0/B1 VS (CRC 0xAF433FB7) via offline-precompiled bytecode
 *   (zero d3dx9_36.dll dependency) with branchless c210.x oPos.z depth push
 *   along -c13 (+CamForward) for giant backdrop forest-wall billboards.
 * Fix B:
 *   Slow-path 3D world AABB + foliage billboard-Z frustum rescue helpers
 *   consumed by shadow_coverage (Phase 5D) on Gate 2 / Gate 3 miss paths.
 * ============================================================================ */
#ifndef GFX_SCENE_TREE_BILLBOARD_H
#define GFX_SCENE_TREE_BILLBOARD_H

#include "sm5_core.h"

void gfx_tree_bb_register_params(void);
int  gfx_tree_bb_install(void);
void gfx_tree_bb_shutdown(void);

/* Fix B slow-path rescue helpers (called by shadow_coverage in Phase 5D) */
int gfx_tree_bb_cull_fix_active(void);
int gfx_tree_bb_gate2_rescue(const void *obj_p, const void *scene_p, uint32_t view);
int gfx_tree_bb_classify_rescue(uint32_t view, void *scene_p, void *obj_p,
                                const float *p_dist, uint32_t prev_cnt,
                                uint32_t after_cnt);

#endif /* GFX_SCENE_TREE_BILLBOARD_H */
