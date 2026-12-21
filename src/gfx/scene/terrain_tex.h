/* ============================================================================
 * terrain_tex.h - B90: 150k Far Terrain Clarity & Build-Once Slot Cache
 *
 * Eliminates the near=1050 alt_layer_scale ramp at 0x4AF810/0x4AFCE2, raises
 * landscape+0x20 (base + 2P mesh) to cover TerrainClarityRange (default 150k),
 * relocates the 25-slot index-stream table to 512/view with a build-once
 * bank-0 cache (50% VRAM, zero per-move/turn Lock/Emit/Unlock rebuilds), and
 * hooks d3d_hub post-reset so recreated empty index buffers rebuild cleanly.
 * ============================================================================ */
#ifndef GFX_SCENE_TERRAIN_TEX_H
#define GFX_SCENE_TERRAIN_TEX_H

#include "sm5_core.h"

void gfx_terrain_tex_register_params(void);
int  gfx_terrain_tex_install(void);
void gfx_terrain_tex_shutdown(void);
int  gfx_terrain_tex_is_active(void);

#endif /* GFX_SCENE_TERRAIN_TEX_H */
