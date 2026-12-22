/* ============================================================================
 * d3d_rt_scale.h - Water Reflection RT & Weather Effect RT Resolution Scaling
 *
 * Liberates legacy hardcoded low-res render targets:
 *   1) Water Reflection RT (256x256 -> configurable up to 2048x2048, clamped
 *      to active depth-surface dimensions so D3D9 DS >= RT always holds).
 *   2) Weather / Low-Res Effect RT (320x180 color + D24S8 depth -> configurable
 *      2x..6x multiplier or auto half display resolution, capped at 1920x1080).
 * ============================================================================ */
#ifndef D3D_RT_SCALE_H
#define D3D_RT_SCALE_H

#include "sm5_core.h"

/* Optional external render-dimension constraint callback (e.g. DLSS SR internal
 * render size < display size). Return non-zero and fill *out_w & *out_h when active. */
typedef int (*d3d_rt_render_dim_cb_t)(int disp_w, int disp_h, int *out_w, int *out_h);

void d3d_rt_scale_register_params(void);
int  d3d_rt_scale_install(void);
void d3d_rt_scale_shutdown(void);
int  d3d_rt_scale_is_active(void);

void d3d_rt_scale_set_render_dim_cb(d3d_rt_render_dim_cb_t cb);

#endif /* D3D_RT_SCALE_H */
