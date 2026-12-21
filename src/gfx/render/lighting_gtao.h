/* ============================================================================
 * lighting_gtao.h - Opaque-Isolated Screen-Space GTAO, Contact Shadows &
 *                   Shadow-Map Volumetric Sun Shafts
 *
 * Hooks the opaque/transparent scene split via d3d_scene_pipe so fire, weapon
 * trails, smoke, and water are never darkened. Runs in Native, MSAA (with
 * automatic INTZ Z-Replay), and DLSS/DLAA modes.
 *
 * Exports half-resolution linearized R32F depth texture for downstream
 * consumers (e.g. Phase 5H reflective/refractive water).
 * ============================================================================ */
#ifndef SM5_GFX_LIGHTING_GTAO_H
#define SM5_GFX_LIGHTING_GTAO_H

#include "sm5_core.h"

void  gfx_lighting_register_params(void);

/* Must be called after INI/env load and BEFORE gfx_depth_install() so INTZ
 * depth texture creation is requested when [Lighting].Enable = 1. */
void  gfx_lighting_request_deps(void);

int   gfx_lighting_install(void);
void  gfx_lighting_shutdown(int proc_term);

int   gfx_lighting_is_active(void);

/* Returns half-resolution R32F linearized depth texture (IDirect3DTexture9*)
 * populated for the current view, or NULL if not yet generated. */
void *gfx_lighting_get_half_depth_tex(int *out_w, int *out_h,
                                      int *out_vp_w, int *out_vp_h);

#endif /* SM5_GFX_LIGHTING_GTAO_H */
