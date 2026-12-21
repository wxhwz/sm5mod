/* ============================================================================
 * video_render.c - Aspect-Ratio Fit Engine & D3D9Ex YUV/BGRA Presenter
 *
 * Uses precompiled PS 2.0 shader from shaders/compiled/video_yuv_shader.h for
 * Y/U/V L8 planar uploads (D3DPOOL_DEFAULT + D3DUSAGE_DYNAMIC -> D3D9Ex/FLIPEX
 * native) and delegates BGRA fallback conversion to sm5codecs.dll sws_to_bgra.
 * ============================================================================ */
#include "video_render.h"
#include "compiled/video_yuv_shader.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"

#include <math.h>
#include <string.h>

static int g_cfg_aspect_mode = VID_ASPECT_FIT;
static int g_cfg_render_path = VID_RENDER_SHADER;

static const char *const k_aspect_names[] = { "fit", "cover", "stretch" };
static const char *const k_rpath_names[]  = { "shader", "sws" };

static const sm5_param_t k_vid_ren_params[] = {
    { "Video", "AspectMode", "SM5MEDIA_ASPECT", "Video Aspect Mode",
      "fit = preserve DAR with pillar/letterbox, cover = crop to fill, stretch = vanilla",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg_aspect_mode, 0, 0.0, 0.0, 2.0, 1.0,
      NULL, k_aspect_names, 3, "Video.Enable", NULL, NULL },
    { "Video", "RenderPath", "SM5MEDIA_RPATH",  "Video Color Path",
      "shader = Y/U/V L8 + PS 2.0 (lowest CPU/bandwidth), sws = CPU BGRA fallback",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg_render_path, 0, 0.0, 0.0, 1.0, 1.0,
      NULL, k_rpath_names, 2, "Video.Enable", NULL, NULL },
};

void vid_render_register_params(void)
{
    sm5_param_register_list(k_vid_ren_params, SM5_ARRAY_LEN(k_vid_ren_params));
}

int vid_render_get_aspect_mode(void)
{
    return g_cfg_aspect_mode;
}

typedef struct vid_quad_vtx_s {
    float x, y, z, rhw;
    float u, v;
} vid_quad_vtx_t;

typedef struct vid_render_state_s {
    IDirect3DDevice9      *owner_dev;
    IDirect3DPixelShader9 *ps_yuv;
    int                    ps_failed;

    IDirect3DTexture9     *tex_y;
    IDirect3DTexture9     *tex_u;
    IDirect3DTexture9     *tex_v;
    int                    yuv_w;
    int                    yuv_h;

    IDirect3DTexture9     *tex_bgra;
    int                    bgra_w;
    int                    bgra_h;
    sm5_sws_t             *sws;

    int                    has_frame;
    int                    active_is_yuv;
    float                  yuv_consts[12];
} vid_render_state_t;

static vid_render_state_t g_ren;

static void clear_engine_stage_cache(int max_stages)
{
    if (!g_va.d3d.dat_dx9dev_ptr) return;
    uint8_t *ksg_dev = *(uint8_t * const *)g_va.d3d.dat_dx9dev_ptr;
    if (!sm5_is_valid_ptr(ksg_dev)) return;
    for (int s = 0; s < max_stages && s < 8; s++) {
        uint8_t *row = ksg_dev + SM5_OFF_DX9DEV_STAGE_CACHE + (size_t)s * 32u;
        *(void **)(row + 0u)  = NULL;
        *(void **)(row + 24u) = NULL;
    }
}

static void release_gpu_resources(IDirect3DDevice9 *dev)
{
    if (dev) {
        IDirect3DDevice9_SetTexture(dev, 0, NULL);
        IDirect3DDevice9_SetTexture(dev, 1, NULL);
        IDirect3DDevice9_SetTexture(dev, 2, NULL);
    }
    clear_engine_stage_cache(3);

    if (g_ren.tex_y)    { IDirect3DTexture9_Release(g_ren.tex_y);      g_ren.tex_y    = NULL; }
    if (g_ren.tex_u)    { IDirect3DTexture9_Release(g_ren.tex_u);      g_ren.tex_u    = NULL; }
    if (g_ren.tex_v)    { IDirect3DTexture9_Release(g_ren.tex_v);      g_ren.tex_v    = NULL; }
    if (g_ren.tex_bgra) { IDirect3DTexture9_Release(g_ren.tex_bgra);   g_ren.tex_bgra = NULL; }
    if (g_ren.ps_yuv)   { IDirect3DPixelShader9_Release(g_ren.ps_yuv); g_ren.ps_yuv   = NULL; }

    g_ren.yuv_w = g_ren.yuv_h = g_ren.bgra_w = g_ren.bgra_h = 0;
    g_ren.has_frame = g_ren.active_is_yuv = 0;
    g_ren.owner_dev = NULL;
}

static void compute_yuv_matrix(int is_bt709, int is_full, float out_c[12])
{
    double kr = is_bt709 ? 0.2126 : 0.2990;
    double kb = is_bt709 ? 0.0722 : 0.1140;
    double kg = 1.0 - kr - kb;

    double rv =  2.0 * (1.0 - kr);
    double bu =  2.0 * (1.0 - kb);
    double gu = -2.0 * kb * (1.0 - kb) / kg;
    double gv = -2.0 * kr * (1.0 - kr) / kg;

    double ys  = is_full ? 1.0 : (255.0 / 219.0);
    double cs  = is_full ? 1.0 : (255.0 / 224.0);
    double yb  = is_full ? 0.0 : (-ys * (16.0 / 255.0));
    double uvc = 128.0 / 255.0;

    out_c[0]  = (float)ys; out_c[1]  = 0.0f;           out_c[2]  = (float)(cs * rv); out_c[3]  = (float)(yb - cs * rv * uvc);
    out_c[4]  = (float)ys; out_c[5]  = (float)(cs*gu); out_c[6]  = (float)(cs * gv); out_c[7]  = (float)(yb - cs * (gu + gv) * uvc);
    out_c[8]  = (float)ys; out_c[9]  = (float)(cs*bu); out_c[10] = 0.0f;             out_c[11] = (float)(yb - cs * bu * uvc);
}

static int ensure_yuv_resources(IDirect3DDevice9 *dev, int w, int h)
{
    if (g_ren.ps_failed) return 0;
    if (g_ren.owner_dev != dev) {
        release_gpu_resources(g_ren.owner_dev);
        g_ren.owner_dev = dev;
    }
    if (!g_ren.ps_yuv) {
        HRESULT hr = IDirect3DDevice9_CreatePixelShader(dev, k_video_yuv420p_ps20_bytecode, &g_ren.ps_yuv);
        if (FAILED(hr) || !g_ren.ps_yuv) {
            SM5_LOGW("video", "CreatePixelShader failed hr=0x%08X, falling back to sws", (unsigned)hr);
            g_ren.ps_failed = 1;
            return 0;
        }
    }

    int cw = (w + 1) / 2, ch = (h + 1) / 2;
    if (g_ren.tex_y && g_ren.tex_u && g_ren.tex_v && g_ren.yuv_w == w && g_ren.yuv_h == h)
        return 1;

    if (g_ren.tex_y) { IDirect3DTexture9_Release(g_ren.tex_y); g_ren.tex_y = NULL; }
    if (g_ren.tex_u) { IDirect3DTexture9_Release(g_ren.tex_u); g_ren.tex_u = NULL; }
    if (g_ren.tex_v) { IDirect3DTexture9_Release(g_ren.tex_v); g_ren.tex_v = NULL; }

    HRESULT hr_y = IDirect3DDevice9_CreateTexture(dev, (UINT)w,  (UINT)h,  1, D3DUSAGE_DYNAMIC, D3DFMT_L8, D3DPOOL_DEFAULT, &g_ren.tex_y, NULL);
    HRESULT hr_u = IDirect3DDevice9_CreateTexture(dev, (UINT)cw, (UINT)ch, 1, D3DUSAGE_DYNAMIC, D3DFMT_L8, D3DPOOL_DEFAULT, &g_ren.tex_u, NULL);
    HRESULT hr_v = IDirect3DDevice9_CreateTexture(dev, (UINT)cw, (UINT)ch, 1, D3DUSAGE_DYNAMIC, D3DFMT_L8, D3DPOOL_DEFAULT, &g_ren.tex_v, NULL);
    if (FAILED(hr_y) || FAILED(hr_u) || FAILED(hr_v) || !g_ren.tex_y || !g_ren.tex_u || !g_ren.tex_v) {
        if (g_ren.tex_y) { IDirect3DTexture9_Release(g_ren.tex_y); g_ren.tex_y = NULL; }
        if (g_ren.tex_u) { IDirect3DTexture9_Release(g_ren.tex_u); g_ren.tex_u = NULL; }
        if (g_ren.tex_v) { IDirect3DTexture9_Release(g_ren.tex_v); g_ren.tex_v = NULL; }
        g_ren.ps_failed = 1;
        return 0;
    }

    g_ren.yuv_w = w;
    g_ren.yuv_h = h;
    SM5_LOGI("video", "Created D3D9Ex dynamic L8 YUV420P textures (%dx%d, chroma %dx%d)", w, h, cw, ch);
    return 1;
}

static int ensure_bgra_resources(IDirect3DDevice9 *dev, int w, int h)
{
    if (g_ren.owner_dev != dev) {
        release_gpu_resources(g_ren.owner_dev);
        g_ren.owner_dev = dev;
    }
    if (g_ren.tex_bgra && g_ren.bgra_w == w && g_ren.bgra_h == h) return 1;
    if (g_ren.tex_bgra) { IDirect3DTexture9_Release(g_ren.tex_bgra); g_ren.tex_bgra = NULL; }

    HRESULT hr = IDirect3DDevice9_CreateTexture(dev, (UINT)w, (UINT)h, 1, D3DUSAGE_DYNAMIC,
                                                D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_ren.tex_bgra, NULL);
    if (FAILED(hr) || !g_ren.tex_bgra) {
        SM5_LOGE("video", "Dynamic BGRA texture create failed (%dx%d hr=0x%08X)", w, h, (unsigned)hr);
        return 0;
    }
    g_ren.bgra_w = w;
    g_ren.bgra_h = h;
    return 1;
}

static int upload_plane_l8(IDirect3DTexture9 *tex, const uint8_t *src, int src_stride, int w, int h)
{
    D3DLOCKED_RECT lr;
    HRESULT hr = IDirect3DTexture9_LockRect(tex, 0, &lr, NULL, D3DLOCK_DISCARD);
    if (FAILED(hr) || !lr.pBits) return 0;

    uint8_t *dst = (uint8_t *)lr.pBits;
    if (lr.Pitch == src_stride && lr.Pitch == w) {
        memcpy(dst, src, (size_t)w * (size_t)h);
    } else {
        for (int y = 0; y < h; y++)
            memcpy(dst + (size_t)y * (size_t)lr.Pitch, src + (size_t)y * (size_t)src_stride, (size_t)w);
    }
    IDirect3DTexture9_UnlockRect(tex, 0);
    return 1;
}

void vid_render_compute_fit_rect(int vp_w, int vp_h, double video_dar,
                                 int aspect_mode, vid_rect_t *out_rect)
{
    if (!out_rect) return;
    if (vp_w <= 0 || vp_h <= 0) {
        out_rect->x = 0; out_rect->y = 0; out_rect->w = 1280; out_rect->h = 720;
        return;
    }
    if (video_dar <= 0.1 || aspect_mode == VID_ASPECT_STRETCH) {
        out_rect->x = 0; out_rect->y = 0; out_rect->w = vp_w; out_rect->h = vp_h;
        return;
    }

    double vp_ar = (double)vp_w / (double)vp_h;
    int dst_w = vp_w, dst_h = vp_h;

    if (aspect_mode == VID_ASPECT_COVER) {
        if (vp_ar > video_dar) { dst_w = vp_w; dst_h = (int)floor((double)vp_w / video_dar + 0.5); }
        else                   { dst_h = vp_h; dst_w = (int)floor((double)vp_h * video_dar + 0.5); }
    } else {
        if (fabs(vp_ar - video_dar) < 0.002) {
            dst_w = vp_w; dst_h = vp_h;
        } else if (vp_ar > video_dar) {
            dst_h = vp_h;
            dst_w = (int)floor((double)vp_h * video_dar + 0.5);
            if (dst_w > vp_w) dst_w = vp_w;
        } else {
            dst_w = vp_w;
            dst_h = (int)floor((double)vp_w / video_dar + 0.5);
            if (dst_h > vp_h) dst_h = vp_h;
        }
    }

    out_rect->w = dst_w;
    out_rect->h = dst_h;
    out_rect->x = (vp_w - dst_w) / 2;
    out_rect->y = (vp_h - dst_h) / 2;
}

int vid_render_init(void)
{
    memset(&g_ren, 0, sizeof(g_ren));
    SM5_LOGI("video", "Renderer ready (path=%s aspect=%s)",
             g_cfg_render_path == VID_RENDER_SHADER ? "shader" : "sws",
             k_aspect_names[g_cfg_aspect_mode]);
    return 1;
}

void vid_render_shutdown(void)
{
    const sm5_codecs_api_t *api = sm5_codecs_get();
    release_gpu_resources(g_ren.owner_dev);
    if (g_ren.sws && api) api->sws_free(&g_ren.sws);
}

void vid_render_on_device_lost(void)
{
    release_gpu_resources(g_ren.owner_dev);
}

int vid_render_has_frame(void)
{
    return g_ren.has_frame;
}

int vid_render_upload_frame(IDirect3DDevice9 *dev, const sm5_vframe_t *frame)
{
    if (!dev || !frame || !frame->handle) return 0;
    int w = frame->width, h = frame->height;
    if (w <= 0 || h <= 0) return 0;

    int can_yuv = (g_cfg_render_path == VID_RENDER_SHADER) && frame->is_yuv420p;
    if (can_yuv && ensure_yuv_resources(dev, w, h)) {
        int cw = (w + 1) / 2, ch = (h + 1) / 2;
        if (upload_plane_l8(g_ren.tex_y, frame->data[0], frame->linesize[0], w,  h) &&
            upload_plane_l8(g_ren.tex_u, frame->data[1], frame->linesize[1], cw, ch) &&
            upload_plane_l8(g_ren.tex_v, frame->data[2], frame->linesize[2], cw, ch)) {
            compute_yuv_matrix(frame->is_bt709, frame->is_full_range, g_ren.yuv_consts);
            g_ren.active_is_yuv = 1;
            g_ren.has_frame     = 1;
            return 1;
        }
    }

    const sm5_codecs_api_t *api = sm5_codecs_get();
    if (!api || !ensure_bgra_resources(dev, w, h)) return 0;

    D3DLOCKED_RECT lr;
    HRESULT hr = IDirect3DTexture9_LockRect(g_ren.tex_bgra, 0, &lr, NULL, D3DLOCK_DISCARD);
    if (FAILED(hr) || !lr.pBits) return 0;

    int ok = api->sws_to_bgra(&g_ren.sws, frame, (uint8_t *)lr.pBits, (int)lr.Pitch);
    IDirect3DTexture9_UnlockRect(g_ren.tex_bgra, 0);
    if (!ok) return 0;

    g_ren.active_is_yuv = 0;
    g_ren.has_frame     = 1;
    return 1;
}

int vid_render_draw_quad(IDirect3DDevice9 *dev, int vp_w, int vp_h, double video_dar)
{
    if (!dev || !g_ren.has_frame || vp_w <= 0 || vp_h <= 0) return 0;
    if (g_ren.active_is_yuv && (!g_ren.ps_yuv || !g_ren.tex_y || !g_ren.tex_u || !g_ren.tex_v)) return 0;
    if (!g_ren.active_is_yuv && !g_ren.tex_bgra) return 0;

    vid_rect_t dst;
    float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;

    if (g_cfg_aspect_mode == VID_ASPECT_COVER && video_dar > 0.1) {
        double vp_ar = (double)vp_w / (double)vp_h;
        dst.x = 0; dst.y = 0; dst.w = vp_w; dst.h = vp_h;
        if (vp_ar > video_dar) {
            float vis_v = (float)(video_dar / vp_ar);
            v0 = 0.5f * (1.0f - vis_v); v1 = 1.0f - v0;
        } else if (vp_ar < video_dar) {
            float vis_u = (float)(vp_ar / video_dar);
            u0 = 0.5f * (1.0f - vis_u); u1 = 1.0f - u0;
        }
    } else {
        vid_render_compute_fit_rect(vp_w, vp_h, video_dar, g_cfg_aspect_mode, &dst);
    }

    static const D3DRENDERSTATETYPE k_rs[13] = {
        D3DRS_LIGHTING, D3DRS_CULLMODE, D3DRS_ZENABLE, D3DRS_ZWRITEENABLE,
        D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_STENCILENABLE,
        D3DRS_SCISSORTESTENABLE, D3DRS_COLORWRITEENABLE, D3DRS_FILLMODE,
        D3DRS_SRGBWRITEENABLE, D3DRS_FOGENABLE, D3DRS_MULTISAMPLEANTIALIAS
    };
    static const D3DSAMPLERSTATETYPE k_ss[5] = {
        D3DSAMP_MINFILTER, D3DSAMP_MAGFILTER, D3DSAMP_MIPFILTER,
        D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV
    };
    static const D3DTEXTURESTAGESTATETYPE k_ts[4] = {
        D3DTSS_COLOROP, D3DTSS_COLORARG1, D3DTSS_ALPHAOP, D3DTSS_ALPHAARG1
    };

    IDirect3DVertexShader9      *old_vs   = NULL;
    IDirect3DVertexDeclaration9 *old_decl = NULL;
    IDirect3DPixelShader9       *old_ps   = NULL;
    IDirect3DBaseTexture9       *old_tex[3] = { NULL, NULL, NULL };
    DWORD old_fvf = 0, old_rs[13], old_ss[3][5], old_ts[4];
    float old_psc[12];
    int stages = g_ren.active_is_yuv ? 3 : 1;

    IDirect3DDevice9_GetVertexShader(dev, &old_vs);
    IDirect3DDevice9_GetVertexDeclaration(dev, &old_decl);
    IDirect3DDevice9_GetFVF(dev, &old_fvf);
    IDirect3DDevice9_GetPixelShader(dev, &old_ps);
    for (int s = 0; s < stages; s++) {
        IDirect3DDevice9_GetTexture(dev, (DWORD)s, &old_tex[s]);
        for (int k = 0; k < 5; k++)
            IDirect3DDevice9_GetSamplerState(dev, (DWORD)s, k_ss[k], &old_ss[s][k]);
    }
    for (int k = 0; k < 13; k++) IDirect3DDevice9_GetRenderState(dev, k_rs[k], &old_rs[k]);
    for (int k = 0; k < 4; k++)  IDirect3DDevice9_GetTextureStageState(dev, 0, k_ts[k], &old_ts[k]);
    if (g_ren.active_is_yuv) IDirect3DDevice9_GetPixelShaderConstantF(dev, 0, old_psc, 3);

    IDirect3DDevice9_SetVertexShader(dev, NULL);
    IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_TEX1);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, D3DZB_FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_SCISSORTESTENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0x0Fu);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_FILLMODE, D3DFILL_SOLID);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_SRGBWRITEENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_FOGENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_MULTISAMPLEANTIALIAS, FALSE);

    for (int s = 0; s < stages; s++) {
        IDirect3DDevice9_SetSamplerState(dev, (DWORD)s, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        IDirect3DDevice9_SetSamplerState(dev, (DWORD)s, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        IDirect3DDevice9_SetSamplerState(dev, (DWORD)s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        IDirect3DDevice9_SetSamplerState(dev, (DWORD)s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        IDirect3DDevice9_SetSamplerState(dev, (DWORD)s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    }

    if (g_ren.active_is_yuv) {
        IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)g_ren.tex_y);
        IDirect3DDevice9_SetTexture(dev, 1, (IDirect3DBaseTexture9 *)g_ren.tex_u);
        IDirect3DDevice9_SetTexture(dev, 2, (IDirect3DBaseTexture9 *)g_ren.tex_v);
        IDirect3DDevice9_SetPixelShader(dev, g_ren.ps_yuv);
        IDirect3DDevice9_SetPixelShaderConstantF(dev, 0, g_ren.yuv_consts, 3);
    } else {
        IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)g_ren.tex_bgra);
        IDirect3DDevice9_SetPixelShader(dev, NULL);
        IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    }

    float x0 = (float)dst.x - 0.5f, y0 = (float)dst.y - 0.5f;
    float x1 = (float)(dst.x + dst.w) - 0.5f, y1 = (float)(dst.y + dst.h) - 0.5f;
    vid_quad_vtx_t q[4] = {
        { x0, y0, 0.0f, 1.0f, u0, v0 },
        { x1, y0, 0.0f, 1.0f, u1, v0 },
        { x0, y1, 0.0f, 1.0f, u0, v1 },
        { x1, y1, 0.0f, 1.0f, u1, v1 }
    };

    HRESULT hr = IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, q, sizeof(q[0]));

    if (g_ren.active_is_yuv) IDirect3DDevice9_SetPixelShaderConstantF(dev, 0, old_psc, 3);
    IDirect3DDevice9_SetPixelShader(dev, old_ps);
    IDirect3DDevice9_SetVertexShader(dev, old_vs);
    if (old_decl)     IDirect3DDevice9_SetVertexDeclaration(dev, old_decl);
    else if (old_fvf) IDirect3DDevice9_SetFVF(dev, old_fvf);
    for (int s = 0; s < stages; s++) {
        IDirect3DDevice9_SetTexture(dev, (DWORD)s, old_tex[s]);
        for (int k = 0; k < 5; k++)
            IDirect3DDevice9_SetSamplerState(dev, (DWORD)s, k_ss[k], old_ss[s][k]);
        if (old_tex[s]) IDirect3DBaseTexture9_Release(old_tex[s]);
    }
    for (int k = 0; k < 13; k++) IDirect3DDevice9_SetRenderState(dev, k_rs[k], old_rs[k]);
    for (int k = 0; k < 4; k++)  IDirect3DDevice9_SetTextureStageState(dev, 0, k_ts[k], old_ts[k]);

    if (old_vs)   IDirect3DVertexShader9_Release(old_vs);
    if (old_decl) IDirect3DVertexDeclaration9_Release(old_decl);
    if (old_ps)   IDirect3DPixelShader9_Release(old_ps);

    clear_engine_stage_cache(stages);
    return SUCCEEDED(hr) ? 1 : 0;
}
