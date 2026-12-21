/* ============================================================================
 * shadow_edge.h - Stage HQ Shadow Force, Alpha Floor & Edge Culling Rescue
 *
 * 1) ForceStageHQ (1P only): forces scene+0x2B56D/+0x2B56E = 1 before
 *    RG_Stage_InitManagers so low-shadow stages load the HQ shadow pipeline,
 *    with optional ground-shadow alpha floor (ForceAlphaFloor).
 * 2) EdgeFix: fixes vanilla camera-edge / behind-camera shadow & unit pop-out:
 *    - Static Gate 2 (Grid + LargeListA): behind-near-plane shadow sweep rescue
 *      + tree_billboard Fix B 3D AABB rescue
 *    - Static Gate 3 (ClassifyVisibility): off-screen shadow caster b_culled=1
 *      rescue + tree_billboard Fix B frustum rescue
 *    - Unit Gate U1..U4: Gribb-Hartmann frustum plane normalization, 3D unit
 *      AABB + shadow-sweep rescue, tight camera-to-player sightline near-fade
 *      restriction, and Loop 3 ShadowCloth preservation during fade.
 * ============================================================================ */
#ifndef GFX_SHADOW_EDGE_H
#define GFX_SHADOW_EDGE_H

#include "sm5_core.h"

void gfx_shadow_edge_register_params(void);
int  gfx_shadow_edge_install(void);
void gfx_shadow_edge_shutdown(void);

int  gfx_shadow_edge_is_active(void);

/* Per-frame safeguard (called by shadow_cascade in Phase 5E) to keep forced
 * hq==0 stage ground-shadow alpha clamped across scripted weather lerps. */
void gfx_shadow_edge_maintain_alpha(void);

#endif /* GFX_SHADOW_EDGE_H */
