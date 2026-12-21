/* ============================================================================
 * depth_intz.h - INTZ Hardware Depth Buffer, Soft Particles, Lens Flare
 *                Occlusion & PS3/Custom Depth-of-Field Pipeline
 *
 * Inverted dependency design:
 *   External modules that require a readable INTZ depth texture (HDR, Water,
 *   DLSS/DLAA) call gfx_depth_request_intz() before gfx_depth_install().
 *   DLSS registers its internal render-resolution provider via
 *   gfx_depth_set_render_dim_cb() so INTZ matches internal render dimensions.
 * ============================================================================ */
#ifndef SM5_GFX_DEPTH_INTZ_H
#define SM5_GFX_DEPTH_INTZ_H

#include "sm5_core.h"

/* Optional render-dimension callback (e.g. DLSS internal resolution).
 * Return non-zero if *out_w / *out_h were populated with custom dimensions. */
typedef int (*gfx_depth_render_dim_cb_t)(uint32_t *out_w, uint32_t *out_h);

void gfx_depth_register_params(void);

/* Request INTZ depth buffer creation from an external consumer (e.g. "hdr",
 * "water", "dlss"). Must be called before gfx_depth_install(). */
void gfx_depth_request_intz(const char *consumer);

/* Register an optional render-dimension override callback (e.g. DLSS). */
void gfx_depth_set_render_dim_cb(gfx_depth_render_dim_cb_t cb);

int  gfx_depth_install(void);
void gfx_depth_shutdown(void);

int  gfx_depth_is_active(void);
int  gfx_depth_is_dof_enabled(void);

#endif /* SM5_GFX_DEPTH_INTZ_H */
