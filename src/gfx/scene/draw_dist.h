/* ============================================================================
 * draw_dist.h - Scene Draw Distance, Quality Zone, Tree Fade & AF16x
 *
 * Consolidates verified production patches from legacy sm5gfxmod.c:
 *   - G2:   16x Anisotropic Filtering (Options + ApplyVideoMode + LUT floor;
 *           survives D3D9 device reset / Alt-Tab with 0 runtime cost)
 *   - B20:  Model grid scan cut-off A-list (distant buildings, default 150k)
 *   - B22:  Stage object activation radius (scene+0x2B53C/40, default 150k)
 *   - B24:  Clipmap cell-gate bypass (A+B masks -> 0xFF; aux +176C off)
 *   - B61:  Disable 6-tier object distance ladder (0x49516B mov ebx, 6 -> 0)
 *   - OQ#4: ComputeDistanceZone distance -> 0.0f (0x494E23)
 *   - B45:  Pure-ASM v0-null fallback emitted into trampoline arena (0x494E5E)
 *   - B62:  Tree/grass C-slot fade radius (0x490CFF pure GPR asm, default 150k)
 *   - B29:  Fallback matrix arena expansion (only if slot_pools didn't claim it)
 * ============================================================================ */
#ifndef GFX_SCENE_DRAW_DIST_H
#define GFX_SCENE_DRAW_DIST_H

#include "sm5_core.h"

void gfx_draw_dist_register_params(void);
int  gfx_draw_dist_install(void);
void gfx_draw_dist_shutdown(void);

#endif /* GFX_SCENE_DRAW_DIST_H */
