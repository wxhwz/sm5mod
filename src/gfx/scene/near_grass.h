/* ============================================================================
 * near_grass.h - B73: Remove <2000 Near-Hide for COpl Tier-0 Objects
 *
 * Patches RG_SceneObj_ClassifyVisibility_AppendRef_R101 (0x4952D2):
 *   jbe 0x495383 -> jmp 0x495383; nop
 * so grass/props under the player's feet stay visible instead of disappearing.
 * ============================================================================ */
#ifndef GFX_SCENE_NEAR_GRASS_H
#define GFX_SCENE_NEAR_GRASS_H

#include "sm5_core.h"

void gfx_near_grass_register_params(void);
int  gfx_near_grass_install(void);
int  gfx_near_grass_is_active(void);

#endif /* GFX_SCENE_NEAR_GRASS_H */
