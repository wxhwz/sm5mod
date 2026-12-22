/* ============================================================================
 * video_render.h - Aspect-Ratio Fit Engine & D3D9Ex YUV/BGRA Presenter
 * ============================================================================ */
#ifndef SM5_VIDEO_RENDER_H
#define SM5_VIDEO_RENDER_H

#ifndef COBJMACROS
#define COBJMACROS
#endif
#include "sm5_core.h"
#include "sm5_codecs.h"
#include <d3d9.h>

typedef enum vid_aspect_mode_e {
    VID_ASPECT_FIT     = 0,
    VID_ASPECT_COVER   = 1,
    VID_ASPECT_STRETCH = 2
} vid_aspect_mode_t;

typedef enum vid_render_path_e {
    VID_RENDER_SHADER = 0,
    VID_RENDER_SWS    = 1
} vid_render_path_t;

typedef struct vid_rect_s {
    int x, y, w, h;
} vid_rect_t;

void vid_render_register_params(void);
int  vid_render_get_aspect_mode(void);

void vid_render_compute_fit_rect(int vp_w, int vp_h, double video_dar,
                                 int aspect_mode, vid_rect_t *out_rect);
int  vid_render_init(void);
void vid_render_shutdown(void);
void vid_render_on_device_lost(void);
int  vid_render_has_frame(void);
int  vid_render_upload_frame(IDirect3DDevice9 *dev, const sm5_vframe_t *frame);
int  vid_render_draw_quad(IDirect3DDevice9 *dev, int vp_w, int vp_h, double video_dar);

#endif /* SM5_VIDEO_RENDER_H */
