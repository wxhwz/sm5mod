/* ============================================================================
 * dlss_client.h - 32-bit D3D9Ex Temporal Pipeline & 64-bit NGX DLSS/DLAA Client
 *
 * Integrates exclusively through:
 *   - d3d_hub (lifecycle + Present boundary -> eliminates 0x687CB5 conflict)
 *   - d3d_scene_pipe (DLSS backend + StretchRect SR/HDR adaptation)
 *   - d3d_rt_scale (render-dimension clamp callback for water reflection RT)
 *   - depth_intz (requests INTZ depth texture via gfx_depth_request_intz)
 *   - aa_msaa (mutually exclusive: disables MSAA when Upscale.Enable=1)
 *   - pbr_material (provides SR negative MipLODBias callback)
 *   - shadow_cascade (optional shadow-pass begin/end observer)
 *   - postfx_hdr (FP16 HDR scene target & fused final PostFX pass)
 *
 * When [Upscale].Enable = 0 (shipping default): 0 hooks, 0 buffers, 0 host64.
 * ============================================================================ */
#ifndef SM5_GFX_DLSS_CLIENT_H
#define SM5_GFX_DLSS_CLIENT_H

#include "sm5_core.h"

void gfx_dlss_register_params(void);

/* Must be called after INI/env load and BEFORE gfx_depth_install() and
 * gfx_msaa_install() so INTZ is requested and MSAA is mutually excluded when
 * [Upscale].Enable = 1. */
void gfx_dlss_request_deps(void);

int  gfx_dlss_install(void);
void gfx_dlss_shutdown(int proc_term);

int  gfx_dlss_is_active(void);

/* Expected internal render dimensions for a given display resolution
 * (registered with d3d_rt_scale_set_render_dim_cb). */
int  gfx_dlss_get_expected_render_dim(int disp_w, int disp_h, int *out_rw, int *out_rh);

#endif /* SM5_GFX_DLSS_CLIENT_H */
