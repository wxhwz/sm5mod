/* ============================================================================
 * ui_overlay_gfx.c - D3D9Ex State-Isolated SDF & Glyph Overlay Renderer
 *
 * Design notes:
 *   - All D3D9 device calls hooked by d3d_hub go strictly through d3d_hub_orig()
 *     so PBR/Water Pair Resolver and scene trackers never see overlay state.
 *   - Unhooked COM methods (GetBackBuffer, Get/SetScissorRect, Get/SetFVF,
 *     Get/SetStreamSourceFreq, GetSamplerState, CreateVertexBuffer,
 *     CreateVertexDeclaration) call IDirect3DDevice9 directly.
 *   - All D3DPOOL_DEFAULT GPU resources (VB) are released on on_pre_reset and
 *     recreated lazily on the next rendered frame.
 * ============================================================================ */
#include "ui/ui_overlay_gfx.h"
#include "ui/ui_overlay_font.h"
#include "d3d/d3d_hub.h"
#include "core/sm5_log.h"
#include "compiled/overlay_ui_shaders.h"

#include <d3d9.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define UI_GFX_CLIP_STACK_MAX   16
#define UI_GFX_INIT_VTX_CAP     16384u
#define UI_GFX_MAX_VTX_CAP      131072u
#define UI_GFX_INIT_BATCH_CAP   64u

#define UI_MODE_SDF_RECT        0.0f
#define UI_MODE_SDF_SHADOW      1.0f
#define UI_MODE_GLYPH_A8        2.0f
#define UI_MODE_RGBA_TEX        3.0f

/* 48-byte vertex matching vs_overlay_ui (shaders/hlsl/overlay_ui.hlsl) */
typedef struct ui_vtx_s {
    float    x, y;                 /* POSITION   (offset  0, FLOAT2) */
    float    u, v;                 /* TEXCOORD0  (offset  8, FLOAT2) */
    float    rx, ry, rr, rb;       /* TEXCOORD1  (offset 16, FLOAT4) */
    uint32_t col_fill;             /* COLOR0     (offset 32, D3DCOLOR) */
    uint32_t col_border;           /* COLOR1     (offset 36, D3DCOLOR) */
    float    mode;                 /* TEXCOORD2.x(offset 40, FLOAT2) */
    float    aa;                   /* TEXCOORD2.y(offset 44) */
} ui_vtx_t;

typedef struct ui_batch_s {
    RECT     clip;
    void    *tex;       /* NULL = default font atlas texture */
    uint32_t vtx_start;
    uint32_t vtx_count;
} ui_batch_t;

typedef struct ui_drawlist_s {
    ui_vtx_t   *vtx;
    uint32_t    vtx_count;
    uint32_t    vtx_cap;
    ui_batch_t *batches;
    uint32_t    batch_count;
    uint32_t    batch_cap;
    RECT        clip_stack[UI_GFX_CLIP_STACK_MAX];
    int         clip_depth;
} ui_drawlist_t;

/* 19 RenderStates saved & restored around overlay pass (PLAN §1.7) */
static const D3DRENDERSTATETYPE k_saved_rs[] = {
    D3DRS_ZENABLE,
    D3DRS_ZWRITEENABLE,
    D3DRS_CULLMODE,
    D3DRS_ALPHABLENDENABLE,
    D3DRS_SRCBLEND,
    D3DRS_DESTBLEND,
    D3DRS_BLENDOP,
    D3DRS_SEPARATEALPHABLENDENABLE,
    D3DRS_ALPHATESTENABLE,
    D3DRS_STENCILENABLE,
    D3DRS_FOGENABLE,
    D3DRS_LIGHTING,
    D3DRS_SRGBWRITEENABLE,
    D3DRS_MULTISAMPLEANTIALIAS,
    D3DRS_MULTISAMPLEMASK,
    D3DRS_SCISSORTESTENABLE,
    D3DRS_COLORWRITEENABLE,
    D3DRS_FILLMODE,
    D3DRS_CLIPPLANEENABLE
};

static const DWORD k_overlay_rs_vals[SM5_ARRAY_LEN(k_saved_rs)] = {
    D3DZB_FALSE,          /* ZENABLE */
    FALSE,                /* ZWRITEENABLE */
    D3DCULL_NONE,         /* CULLMODE */
    TRUE,                 /* ALPHABLENDENABLE */
    D3DBLEND_SRCALPHA,    /* SRCBLEND */
    D3DBLEND_INVSRCALPHA, /* DESTBLEND */
    D3DBLENDOP_ADD,       /* BLENDOP */
    FALSE,                /* SEPARATEALPHABLENDENABLE */
    FALSE,                /* ALPHATESTENABLE */
    FALSE,                /* STENCILENABLE */
    FALSE,                /* FOGENABLE */
    FALSE,                /* LIGHTING */
    FALSE,                /* SRGBWRITEENABLE */
    FALSE,                /* MULTISAMPLEANTIALIAS */
    0xFFFFFFFFu,          /* MULTISAMPLEMASK */
    TRUE,                 /* SCISSORTESTENABLE */
    0x0Fu,                /* COLORWRITEENABLE */
    D3DFILL_SOLID,        /* FILLMODE */
    0u                    /* CLIPPLANEENABLE */
};

static const D3DSAMPLERSTATETYPE k_saved_ss[] = {
    D3DSAMP_MINFILTER,
    D3DSAMP_MAGFILTER,
    D3DSAMP_MIPFILTER,
    D3DSAMP_ADDRESSU,
    D3DSAMP_ADDRESSV,
    D3DSAMP_SRGBTEXTURE
};

static const DWORD k_overlay_ss_vals[SM5_ARRAY_LEN(k_saved_ss)] = {
    D3DTEXF_POINT,        /* MINFILTER (1:1 aligned texels) */
    D3DTEXF_POINT,        /* MAGFILTER */
    D3DTEXF_NONE,         /* MIPFILTER */
    D3DTADDRESS_CLAMP,    /* ADDRESSU */
    D3DTADDRESS_CLAMP,    /* ADDRESSV */
    FALSE                 /* SRGBTEXTURE = 0 */
};

static const D3DVERTEXELEMENT9 k_vtx_elems[] = {
    { 0,  0, D3DDECLTYPE_FLOAT2,   D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
    { 0,  8, D3DDECLTYPE_FLOAT2,   D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
    { 0, 16, D3DDECLTYPE_FLOAT4,   D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1 },
    { 0, 32, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR,    0 },
    { 0, 36, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR,    1 },
    { 0, 40, D3DDECLTYPE_FLOAT2,   D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 2 },
    D3DDECL_END()
};

/* ---- Module State ---- */
static struct {
    int                        inited;
    int                        in_frame;
    void                      *owner_dev;

    IDirect3DVertexShader9    *vs;
    IDirect3DPixelShader9     *ps;
    IDirect3DVertexDeclaration9 *vdecl;
    IDirect3DVertexBuffer9    *vb;
    uint32_t                   vb_cap;
    int                        gpu_failed;

    ui_drawlist_t              dl[UI_LAYER_COUNT];
    ui_layer_t                 cur_layer;
    float                      global_alpha;

    uint32_t                   bb_w;
    uint32_t                   bb_h;
    float                      eff_scale;
    int                        size_inited;

    ui_gfx_size_changed_cb_t   size_cb;
    ui_gfx_stats_t             stats;
    LARGE_INTEGER              qpc_freq;
    LARGE_INTEGER              frame_t0;
} g_gfx;

static inline void com_release(void *p)
{
    if (p) ((IUnknown *)p)->lpVtbl->Release((IUnknown *)p);
}

/* ---- GPU Resource Management ---- */
static void release_default_resources(int proc_term)
{
    if (!proc_term) {
        if (g_gfx.vb) {
            IDirect3DVertexBuffer9_Release(g_gfx.vb);
        }
    }
    g_gfx.vb     = NULL;
    g_gfx.vb_cap = 0u;
}

static void release_all_gpu_resources(int proc_term)
{
    release_default_resources(proc_term);
    if (!proc_term) {
        if (g_gfx.vs)    IDirect3DVertexShader9_Release(g_gfx.vs);
        if (g_gfx.ps)    IDirect3DPixelShader9_Release(g_gfx.ps);
        if (g_gfx.vdecl) IDirect3DVertexDeclaration9_Release(g_gfx.vdecl);
    }
    g_gfx.vs         = NULL;
    g_gfx.ps         = NULL;
    g_gfx.vdecl      = NULL;
    g_gfx.owner_dev  = NULL;
    g_gfx.gpu_failed = 0;
}

static int ensure_vb(IDirect3DDevice9 *dev, uint32_t need_vtx)
{
    uint32_t cap;
    HRESULT hr;

    if (need_vtx == 0u) return 1;
    if (g_gfx.vb && g_gfx.vb_cap >= need_vtx) return 1;

    cap = g_gfx.vb_cap ? g_gfx.vb_cap : UI_GFX_INIT_VTX_CAP;
    while (cap < need_vtx && cap < UI_GFX_MAX_VTX_CAP)
        cap <<= 1;
    if (cap > UI_GFX_MAX_VTX_CAP)
        cap = UI_GFX_MAX_VTX_CAP;

    if (g_gfx.vb) {
        IDirect3DVertexBuffer9_Release(g_gfx.vb);
        g_gfx.vb = NULL;
        g_gfx.vb_cap = 0u;
    }

    hr = IDirect3DDevice9_CreateVertexBuffer(
        dev,
        cap * (UINT)sizeof(ui_vtx_t),
        D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY,
        0u,
        D3DPOOL_DEFAULT,
        &g_gfx.vb,
        NULL);
    if (FAILED(hr) || !g_gfx.vb) {
        SM5_LOGW("ui_gfx", "CreateVertexBuffer(%u vtx) failed hr=0x%08lX",
                 cap, (unsigned long)hr);
        return 0;
    }
    g_gfx.vb_cap = cap;
    return 1;
}

static int ensure_gpu_resources(void *rawdev, const d3d_hub_orig_t *orig)
{
    IDirect3DDevice9 *dev = (IDirect3DDevice9 *)rawdev;
    HRESULT hr;

    if (g_gfx.owner_dev && g_gfx.owner_dev != rawdev) {
        release_all_gpu_resources(0);
        ui_font_on_device_shutdown(0);
    }
    if (g_gfx.gpu_failed)
        return 0;

    g_gfx.owner_dev = rawdev;

    if (!g_gfx.vs) {
        void *vs_out = NULL;
        hr = orig->CreateVS(rawdev, k_overlay_ui_vs, &vs_out);
        if (FAILED(hr) || !vs_out) {
            SM5_LOGE("ui_gfx", "CreateVertexShader failed hr=0x%08lX", (unsigned long)hr);
            g_gfx.gpu_failed = 1;
            return 0;
        }
        g_gfx.vs = (IDirect3DVertexShader9 *)vs_out;
    }

    if (!g_gfx.ps) {
        void *ps_out = NULL;
        hr = orig->CreatePS(rawdev, k_overlay_ui_ps, &ps_out);
        if (FAILED(hr) || !ps_out) {
            SM5_LOGE("ui_gfx", "CreatePixelShader failed hr=0x%08lX", (unsigned long)hr);
            g_gfx.gpu_failed = 1;
            return 0;
        }
        g_gfx.ps = (IDirect3DPixelShader9 *)ps_out;
    }

    if (!g_gfx.vdecl) {
        hr = IDirect3DDevice9_CreateVertexDeclaration(dev, k_vtx_elems, &g_gfx.vdecl);
        if (FAILED(hr) || !g_gfx.vdecl) {
            SM5_LOGE("ui_gfx", "CreateVertexDeclaration failed hr=0x%08lX", (unsigned long)hr);
            g_gfx.gpu_failed = 1;
            return 0;
        }
    }

    if (!g_gfx.vb) {
        if (!ensure_vb(dev, UI_GFX_INIT_VTX_CAP))
            return 0;
    }

    return 1;
}

/* ---- d3d_hub Lifecycle Callbacks ---- */
static void on_hub_pre_reset(void *ksg_dev, int b_full)
{
    (void)ksg_dev;
    (void)b_full;
    release_default_resources(0);
    ui_font_on_pre_reset();
}

static void on_hub_post_reset(void *ksg_dev)
{
    (void)ksg_dev;
    g_gfx.gpu_failed = 0;
}

static void on_hub_device_shutdown(void *ksg_dev)
{
    (void)ksg_dev;
    release_all_gpu_resources(0);
    ui_font_on_device_shutdown(0);
}

static const d3d_hub_lifecycle_t k_gfx_lc = {
    "ui_overlay_gfx",
    NULL,
    on_hub_pre_reset,
    on_hub_post_reset,
    NULL,
    on_hub_device_shutdown
};

/* ---- DrawList Helpers ---- */
static void dl_reset(ui_drawlist_t *dl, uint32_t bb_w, uint32_t bb_h)
{
    dl->vtx_count   = 0u;
    dl->batch_count = 0u;
    dl->clip_depth  = 1;
    dl->clip_stack[0].left   = 0;
    dl->clip_stack[0].top    = 0;
    dl->clip_stack[0].right  = (LONG)bb_w;
    dl->clip_stack[0].bottom = (LONG)bb_h;
}

static void dl_free(ui_drawlist_t *dl)
{
    free(dl->vtx);
    free(dl->batches);
    memset(dl, 0, sizeof(*dl));
}

static int dl_reserve_vtx(ui_drawlist_t *dl, uint32_t add)
{
    uint32_t need = dl->vtx_count + add;
    uint32_t combined = g_gfx.dl[UI_LAYER_BASE].vtx_count +
                        g_gfx.dl[UI_LAYER_POPUP].vtx_count + add;
    uint32_t ncap;
    ui_vtx_t *nv;

    if (combined > UI_GFX_MAX_VTX_CAP)
        return 0;
    if (need <= dl->vtx_cap)
        return 1;

    ncap = dl->vtx_cap ? (dl->vtx_cap << 1) : 2048u;
    while (ncap < need)
        ncap <<= 1;
    if (ncap > UI_GFX_MAX_VTX_CAP)
        ncap = UI_GFX_MAX_VTX_CAP;

    nv = (ui_vtx_t *)realloc(dl->vtx, (size_t)ncap * sizeof(ui_vtx_t));
    if (!nv) return 0;
    dl->vtx     = nv;
    dl->vtx_cap = ncap;
    return 1;
}

static int dl_append_batch(ui_drawlist_t *dl, const RECT *clip, void *tex, uint32_t add_vtx)
{
    if (dl->batch_count > 0u) {
        ui_batch_t *last = &dl->batches[dl->batch_count - 1u];
        if (last->tex == tex &&
            last->clip.left   == clip->left &&
            last->clip.top    == clip->top &&
            last->clip.right  == clip->right &&
            last->clip.bottom == clip->bottom) {
            last->vtx_count += add_vtx;
            return 1;
        }
    }

    if (dl->batch_count >= dl->batch_cap) {
        uint32_t ncap = dl->batch_cap ? (dl->batch_cap << 1) : UI_GFX_INIT_BATCH_CAP;
        ui_batch_t *nb = (ui_batch_t *)realloc(dl->batches, (size_t)ncap * sizeof(ui_batch_t));
        if (!nb) return 0;
        dl->batches   = nb;
        dl->batch_cap = ncap;
    }

    {
        ui_batch_t *b = &dl->batches[dl->batch_count++];
        b->clip      = *clip;
        b->tex       = tex;
        b->vtx_start = dl->vtx_count;
        b->vtx_count = add_vtx;
    }
    return 1;
}

static ui_vtx_t *dl_alloc_quad(void *tex)
{
    ui_drawlist_t *dl;
    const RECT *clip;
    ui_vtx_t *out;

    if (!g_gfx.in_frame || g_gfx.global_alpha <= 0.0005f) return NULL;
    dl = &g_gfx.dl[g_gfx.cur_layer];
    if (dl->clip_depth <= 0) return NULL;
    clip = &dl->clip_stack[dl->clip_depth - 1];
    if (clip->left >= clip->right || clip->top >= clip->bottom)
        return NULL;

    if (!dl_reserve_vtx(dl, 6u))
        return NULL;
    if (!dl_append_batch(dl, clip, tex, 6u))
        return NULL;

    out = &dl->vtx[dl->vtx_count];
    dl->vtx_count += 6u;
    return out;
}

static uint32_t apply_global_alpha(uint32_t col)
{
    if (g_gfx.global_alpha >= 0.999f) return col;
    return ui_color_mul_alpha(col, g_gfx.global_alpha);
}

static void fill_quad_vtx(ui_vtx_t *q,
                          float x0, float y0, float x1, float y1,
                          float u0, float v0, float u1, float v1,
                          float rx, float ry, float rr, float rb,
                          uint32_t c_tl, uint32_t c_tr, uint32_t c_bl, uint32_t c_br,
                          uint32_t c_border, float mode, float aa)
{
    ui_vtx_t tl, tr, bl, br;
    c_tl     = apply_global_alpha(c_tl);
    c_tr     = apply_global_alpha(c_tr);
    c_bl     = apply_global_alpha(c_bl);
    c_br     = apply_global_alpha(c_br);
    c_border = apply_global_alpha(c_border);

    tl.x = x0; tl.y = y0; tl.u = u0; tl.v = v0;
    tl.rx = rx; tl.ry = ry; tl.rr = rr; tl.rb = rb;
    tl.col_fill = c_tl; tl.col_border = c_border; tl.mode = mode; tl.aa = aa;

    tr = tl; tr.x = x1; tr.u = u1; tr.col_fill = c_tr;
    bl = tl; bl.y = y1; bl.v = v1; bl.col_fill = c_bl;
    br = tr; br.y = y1; br.v = v1; br.col_fill = c_br;

    q[0] = tl; q[1] = tr; q[2] = br;
    q[3] = tl; q[4] = br; q[5] = bl;
}

/* ---- Public Lifecycle API ---- */
int ui_gfx_init(void)
{
    if (g_gfx.inited) return 1;
    memset(&g_gfx, 0, sizeof(g_gfx));
    QueryPerformanceFrequency(&g_gfx.qpc_freq);
    g_gfx.global_alpha = 1.0f;
    g_gfx.eff_scale    = 1.0f;
    d3d_hub_reg_lifecycle(&k_gfx_lc);
    g_gfx.inited = 1;
    return 1;
}

void ui_gfx_shutdown(int proc_term)
{
    if (!g_gfx.inited) return;
    release_all_gpu_resources(proc_term);
    if (!proc_term) {
        dl_free(&g_gfx.dl[UI_LAYER_BASE]);
        dl_free(&g_gfx.dl[UI_LAYER_POPUP]);
    }
    g_gfx.inited = 0;
}

void ui_gfx_set_size_changed_cb(ui_gfx_size_changed_cb_t cb)
{
    g_gfx.size_cb = cb;
}

/* ---- Frame Begin / End ---- */
int ui_gfx_begin_frame(void *rawdev, float user_ui_scale)
{
    IDirect3DDevice9  *dev;
    IDirect3DSurface9 *bb = NULL;
    D3DSURFACE_DESC    desc;
    const d3d_hub_orig_t *orig;
    float auto_s, eff_s;
    HRESULT hr;

    if (!g_gfx.inited || !sm5_is_valid_ptr(rawdev))
        return 0;

    QueryPerformanceCounter(&g_gfx.frame_t0);

    d3d_hub_ensure_device(rawdev);
    orig = d3d_hub_orig();
    if (!orig || !orig->BeginScene || !orig->EndScene ||
        !orig->CreateVS || !orig->CreatePS ||
        !orig->SetVS || !orig->SetPS || !orig->SetVSCF ||
        !orig->SetRT || !orig->GetRT || !orig->SetDS || !orig->GetDS ||
        !orig->SetViewport || !orig->GetViewport ||
        !orig->SetRS || !orig->GetRS ||
        !orig->SetTex || !orig->GetTex || !orig->SetSS ||
        !orig->SetVDecl || !orig->GetVDecl ||
        !orig->SetStream || !orig->GetStream ||
        !orig->DrawPrim) {
        return 0;
    }

    dev = (IDirect3DDevice9 *)rawdev;
    hr = IDirect3DDevice9_GetBackBuffer(dev, 0u, 0u, D3DBACKBUFFER_TYPE_MONO, &bb);
    if (FAILED(hr) || !bb)
        return 0;

    memset(&desc, 0, sizeof(desc));
    hr = IDirect3DSurface9_GetDesc(bb, &desc);
    IDirect3DSurface9_Release(bb);
    if (FAILED(hr) || desc.Width == 0u || desc.Height == 0u)
        return 0;

    if (user_ui_scale < 0.50f) user_ui_scale = 0.50f;
    if (user_ui_scale > 2.50f) user_ui_scale = 2.50f;

    auto_s = (float)desc.Height / 1080.0f;
    if (auto_s < 0.75f) auto_s = 0.75f;
    if (auto_s > 2.25f) auto_s = 2.25f;

    eff_s = auto_s * user_ui_scale;
    if (eff_s < 0.50f) eff_s = 0.50f;
    if (eff_s > 5.00f) eff_s = 5.00f;

    if (!g_gfx.size_inited ||
        desc.Width != g_gfx.bb_w ||
        desc.Height != g_gfx.bb_h ||
        fabsf(eff_s - g_gfx.eff_scale) > 0.005f) {
        g_gfx.bb_w        = desc.Width;
        g_gfx.bb_h        = desc.Height;
        g_gfx.eff_scale   = eff_s;
        g_gfx.size_inited = 1;
        if (g_gfx.size_cb)
            g_gfx.size_cb(g_gfx.bb_w, g_gfx.bb_h, g_gfx.eff_scale);
    }

    dl_reset(&g_gfx.dl[UI_LAYER_BASE],  g_gfx.bb_w, g_gfx.bb_h);
    dl_reset(&g_gfx.dl[UI_LAYER_POPUP], g_gfx.bb_w, g_gfx.bb_h);
    g_gfx.cur_layer    = UI_LAYER_BASE;
    g_gfx.global_alpha = 1.0f;
    g_gfx.in_frame     = 1;
    return 1;
}

void ui_gfx_end_frame(void *rawdev, void *default_atlas_tex)
{
    IDirect3DDevice9     *dev = (IDirect3DDevice9 *)rawdev;
    const d3d_hub_orig_t *orig;
    uint32_t              n_base, n_popup, total_vtx;
    void                 *vb_ptr = NULL;
    uint32_t              draw_calls = 0u;
    LARGE_INTEGER         t1;

    /* Saved D3D9 state */
    void         *old_rt[4]      = { NULL, NULL, NULL, NULL };
    void         *old_ds         = NULL;
    D3DVIEWPORT9  old_vp;
    int           has_old_vp     = 0;
    RECT          old_scissor;
    int           has_old_sc     = 0;
    void         *old_vs         = NULL;
    void         *old_ps         = NULL;
    float         old_vsc0[4]    = { 0.0f, 0.0f, 0.0f, 0.0f };
    int           has_old_vsc0   = 0;
    void         *old_vdecl      = NULL;
    DWORD         old_fvf        = 0u;
    void         *old_vb         = NULL;
    UINT          old_vb_off     = 0u;
    UINT          old_vb_stride  = 0u;
    UINT          old_freq       = 1u;
    int           has_old_freq   = 0;
    void         *old_tex0       = NULL;
    DWORD         old_rs[SM5_ARRAY_LEN(k_saved_rs)];
    DWORD         old_ss[SM5_ARRAY_LEN(k_saved_ss)];
    IDirect3DSurface9 *bb        = NULL;
    size_t        i;
    int           layer;

    if (!g_gfx.in_frame) return;
    g_gfx.in_frame = 0;

    n_base    = g_gfx.dl[UI_LAYER_BASE].vtx_count;
    n_popup   = g_gfx.dl[UI_LAYER_POPUP].vtx_count;
    total_vtx = n_base + n_popup;
    if (total_vtx == 0u || !sm5_is_valid_ptr(rawdev)) {
        g_gfx.stats.bb_w        = g_gfx.bb_w;
        g_gfx.stats.bb_h        = g_gfx.bb_h;
        g_gfx.stats.eff_scale   = g_gfx.eff_scale;
        g_gfx.stats.draw_calls  = 0u;
        g_gfx.stats.vtx_count   = 0u;
        g_gfx.stats.last_cpu_us = 0u;
        return;
    }

    orig = d3d_hub_orig();
    if (!orig || !ensure_gpu_resources(rawdev, orig))
        return;
    if (!ensure_vb(dev, total_vtx))
        return;
    if (total_vtx > g_gfx.vb_cap)
        return;

    /* Single DISCARD upload for both Base and Popup DrawLists */
    if (FAILED(IDirect3DVertexBuffer9_Lock(g_gfx.vb, 0u,
                                           total_vtx * (UINT)sizeof(ui_vtx_t),
                                           &vb_ptr, D3DLOCK_DISCARD)) || !vb_ptr) {
        return;
    }
    if (n_base > 0u) {
        memcpy(vb_ptr, g_gfx.dl[UI_LAYER_BASE].vtx, (size_t)n_base * sizeof(ui_vtx_t));
    }
    if (n_popup > 0u) {
        memcpy((uint8_t *)vb_ptr + (size_t)n_base * sizeof(ui_vtx_t),
               g_gfx.dl[UI_LAYER_POPUP].vtx, (size_t)n_popup * sizeof(ui_vtx_t));
    }
    IDirect3DVertexBuffer9_Unlock(g_gfx.vb);

    if (FAILED(IDirect3DDevice9_GetBackBuffer(dev, 0u, 0u, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb)
        return;

    /* ---- 1. Save full D3D9 state ---- */
    for (i = 0; i < 4; i++) {
        if (FAILED(orig->GetRT(rawdev, (DWORD)i, &old_rt[i])))
            old_rt[i] = NULL;
    }
    if (FAILED(orig->GetDS(rawdev, &old_ds)))
        old_ds = NULL;
    if (SUCCEEDED(orig->GetViewport(rawdev, &old_vp)))
        has_old_vp = 1;
    if (SUCCEEDED(IDirect3DDevice9_GetScissorRect(dev, &old_scissor)))
        has_old_sc = 1;
    if (FAILED(orig->GetVS(rawdev, &old_vs)))
        old_vs = NULL;
    if (FAILED(orig->GetPS(rawdev, &old_ps)))
        old_ps = NULL;
    if (orig->GetVSCF && SUCCEEDED(orig->GetVSCF(rawdev, 0u, old_vsc0, 1u)))
        has_old_vsc0 = 1;
    if (FAILED(orig->GetVDecl(rawdev, &old_vdecl)))
        old_vdecl = NULL;
    if (FAILED(IDirect3DDevice9_GetFVF(dev, &old_fvf)))
        old_fvf = 0u;
    if (FAILED(orig->GetStream(rawdev, 0u, &old_vb, &old_vb_off, &old_vb_stride)))
        old_vb = NULL;
    if (SUCCEEDED(IDirect3DDevice9_GetStreamSourceFreq(dev, 0u, &old_freq)))
        has_old_freq = 1;
    if (FAILED(orig->GetTex(rawdev, 0u, &old_tex0)))
        old_tex0 = NULL;
    for (i = 0; i < SM5_ARRAY_LEN(k_saved_rs); i++) {
        old_rs[i] = 0u;
        orig->GetRS(rawdev, (DWORD)k_saved_rs[i], &old_rs[i]);
    }
    for (i = 0; i < SM5_ARRAY_LEN(k_saved_ss); i++) {
        old_ss[i] = 0u;
        IDirect3DDevice9_GetSamplerState(dev, 0u, k_saved_ss[i], &old_ss[i]);
    }

    /* ---- 2. Configure isolated overlay state ---- */
    orig->SetRT(rawdev, 0u, bb);
    for (i = 1; i < 4; i++) {
        if (old_rt[i])
            orig->SetRT(rawdev, (DWORD)i, NULL);
    }
    orig->SetDS(rawdev, NULL);

    {
        D3DVIEWPORT9 vp;
        vp.X      = 0u;
        vp.Y      = 0u;
        vp.Width  = g_gfx.bb_w;
        vp.Height = g_gfx.bb_h;
        vp.MinZ   = 0.0f;
        vp.MaxZ   = 1.0f;
        orig->SetViewport(rawdev, &vp);
    }

    for (i = 0; i < SM5_ARRAY_LEN(k_saved_rs); i++) {
        orig->SetRS(rawdev, (DWORD)k_saved_rs[i], k_overlay_rs_vals[i]);
    }
    for (i = 0; i < SM5_ARRAY_LEN(k_saved_ss); i++) {
        orig->SetSS(rawdev, 0u, (DWORD)k_saved_ss[i], k_overlay_ss_vals[i]);
    }

    {
        float c0[4] = { 2.0f / (float)g_gfx.bb_w, 2.0f / (float)g_gfx.bb_h, 0.0f, 0.0f };
        orig->SetVSCF(rawdev, 0u, c0, 1u);
    }
    orig->SetVS(rawdev, g_gfx.vs);
    orig->SetPS(rawdev, g_gfx.ps);
    orig->SetVDecl(rawdev, g_gfx.vdecl);
    orig->SetStream(rawdev, 0u, g_gfx.vb, 0u, (UINT)sizeof(ui_vtx_t));
    IDirect3DDevice9_SetStreamSourceFreq(dev, 0u, 1u);

    /* ---- 3. Independent BeginScene / DrawPrim / EndScene ---- */
    if (SUCCEEDED(orig->BeginScene(rawdev))) {
        void *bound_tex = (void *)(uintptr_t)1u; /* force initial bind */
        uint32_t layer_base_vtx = 0u;

        for (layer = 0; layer < UI_LAYER_COUNT; layer++) {
            const ui_drawlist_t *dl = &g_gfx.dl[layer];
            uint32_t bi;
            for (bi = 0u; bi < dl->batch_count; bi++) {
                const ui_batch_t *b = &dl->batches[bi];
                void *want_tex = b->tex ? b->tex : default_atlas_tex;
                if (b->vtx_count < 3u) continue;
                if (want_tex != bound_tex) {
                    orig->SetTex(rawdev, 0u, want_tex);
                    bound_tex = want_tex;
                }
                IDirect3DDevice9_SetScissorRect(dev, &b->clip);
                orig->DrawPrim(rawdev, D3DPT_TRIANGLELIST,
                               layer_base_vtx + b->vtx_start,
                               b->vtx_count / 3u);
                draw_calls++;
            }
            layer_base_vtx += dl->vtx_count;
        }
        orig->EndScene(rawdev);
    }

    /* ---- 4. Restore full D3D9 state & Release COM refs ---- */
    orig->SetTex(rawdev, 0u, old_tex0);
    if (old_tex0) com_release(old_tex0);

    for (i = 0; i < SM5_ARRAY_LEN(k_saved_ss); i++) {
        orig->SetSS(rawdev, 0u, (DWORD)k_saved_ss[i], old_ss[i]);
    }
    for (i = 0; i < SM5_ARRAY_LEN(k_saved_rs); i++) {
        orig->SetRS(rawdev, (DWORD)k_saved_rs[i], old_rs[i]);
    }

    if (has_old_freq)
        IDirect3DDevice9_SetStreamSourceFreq(dev, 0u, old_freq);
    orig->SetStream(rawdev, 0u, old_vb, old_vb_off, old_vb_stride);
    if (old_vb) com_release(old_vb);

    if (old_vdecl) {
        orig->SetVDecl(rawdev, old_vdecl);
        com_release(old_vdecl);
    } else if (old_fvf != 0u) {
        IDirect3DDevice9_SetFVF(dev, old_fvf);
    } else {
        orig->SetVDecl(rawdev, NULL);
    }

    if (has_old_vsc0)
        orig->SetVSCF(rawdev, 0u, old_vsc0, 1u);
    orig->SetVS(rawdev, old_vs);
    if (old_vs) com_release(old_vs);
    orig->SetPS(rawdev, old_ps);
    if (old_ps) com_release(old_ps);

    if (has_old_sc)
        IDirect3DDevice9_SetScissorRect(dev, &old_scissor);
    if (has_old_vp)
        orig->SetViewport(rawdev, &old_vp);

    orig->SetDS(rawdev, old_ds);
    if (old_ds) com_release(old_ds);

    for (i = 0; i < 4; i++) {
        if (i == 0 || old_rt[i])
            orig->SetRT(rawdev, (DWORD)i, old_rt[i]);
        if (old_rt[i])
            com_release(old_rt[i]);
    }

    IDirect3DSurface9_Release(bb);

    QueryPerformanceCounter(&t1);
    g_gfx.stats.bb_w       = g_gfx.bb_w;
    g_gfx.stats.bb_h       = g_gfx.bb_h;
    g_gfx.stats.eff_scale  = g_gfx.eff_scale;
    g_gfx.stats.draw_calls = draw_calls;
    g_gfx.stats.vtx_count  = total_vtx;
    if (g_gfx.qpc_freq.QuadPart > 0) {
        g_gfx.stats.last_cpu_us = (uint32_t)(
            ((t1.QuadPart - g_gfx.frame_t0.QuadPart) * 1000000LL) / g_gfx.qpc_freq.QuadPart);
    }
}

/* ---- Queries & State Setters ---- */
uint32_t ui_gfx_bb_w(void)  { return g_gfx.bb_w; }
uint32_t ui_gfx_bb_h(void)  { return g_gfx.bb_h; }
float    ui_gfx_scale(void) { return g_gfx.eff_scale; }

void ui_gfx_get_stats(ui_gfx_stats_t *out)
{
    if (out) *out = g_gfx.stats;
}

void ui_gfx_set_layer(ui_layer_t layer)
{
    if (layer >= UI_LAYER_BASE && layer < UI_LAYER_COUNT)
        g_gfx.cur_layer = layer;
}

void ui_gfx_set_global_alpha(float alpha)
{
    if (alpha < 0.0f) alpha = 0.0f;
    if (alpha > 1.0f) alpha = 1.0f;
    g_gfx.global_alpha = alpha;
}

void ui_gfx_push_clip(float x, float y, float w, float h)
{
    ui_drawlist_t *dl;
    RECT rc, parent;

    if (!g_gfx.in_frame) return;
    dl = &g_gfx.dl[g_gfx.cur_layer];
    if (dl->clip_depth >= UI_GFX_CLIP_STACK_MAX) return;

    rc.left   = (LONG)floorf(x);
    rc.top    = (LONG)floorf(y);
    rc.right  = (LONG)ceilf(x + w);
    rc.bottom = (LONG)ceilf(y + h);

    if (dl->clip_depth > 0) {
        parent = dl->clip_stack[dl->clip_depth - 1];
        if (rc.left   < parent.left)   rc.left   = parent.left;
        if (rc.top    < parent.top)    rc.top    = parent.top;
        if (rc.right  > parent.right)  rc.right  = parent.right;
        if (rc.bottom > parent.bottom) rc.bottom = parent.bottom;
    }
    if (rc.right < rc.left)  rc.right  = rc.left;
    if (rc.bottom < rc.top)  rc.bottom = rc.top;

    dl->clip_stack[dl->clip_depth++] = rc;
}

void ui_gfx_pop_clip(void)
{
    ui_drawlist_t *dl;
    if (!g_gfx.in_frame) return;
    dl = &g_gfx.dl[g_gfx.cur_layer];
    if (dl->clip_depth > 1)
        dl->clip_depth--;
}

/* ---- 2D Drawing Primitives ---- */
void ui_gfx_rect(float x, float y, float w, float h, uint32_t col_fill)
{
    ui_gfx_rect_grad(x, y, w, h, col_fill, col_fill, col_fill, col_fill);
}

void ui_gfx_rect_grad(float x, float y, float w, float h,
                      uint32_t col_tl, uint32_t col_tr,
                      uint32_t col_bl, uint32_t col_br)
{
    ui_vtx_t *q;
    float hw, hh;
    if (w <= 0.0f || h <= 0.0f) return;
    q = dl_alloc_quad(NULL);
    if (!q) return;
    hw = w * 0.5f;
    hh = h * 0.5f;
    fill_quad_vtx(q, x, y, x + w, y + h,
                  -hw, -hh, hw, hh,
                  hw, hh, 0.0f, 0.0f,
                  col_tl, col_tr, col_bl, col_br,
                  0u, UI_MODE_SDF_RECT, 0.5f);
}

void ui_gfx_round_rect(float x, float y, float w, float h,
                       float radius, uint32_t col_fill,
                       float border_px, uint32_t col_border)
{
    ui_gfx_round_rect_grad(x, y, w, h, radius, col_fill, col_fill, border_px, col_border);
}

void ui_gfx_round_rect_grad(float x, float y, float w, float h,
                            float radius,
                            uint32_t col_top, uint32_t col_bot,
                            float border_px, uint32_t col_border)
{
    ui_vtx_t *q;
    float hw, hh;
    if (w <= 0.0f || h <= 0.0f) return;
    q = dl_alloc_quad(NULL);
    if (!q) return;
    hw = w * 0.5f;
    hh = h * 0.5f;
    if (radius < 0.0f) radius = 0.0f;
    if (border_px < 0.0f) border_px = 0.0f;
    fill_quad_vtx(q, x, y, x + w, y + h,
                  -hw, -hh, hw, hh,
                  hw, hh, radius, border_px,
                  col_top, col_top, col_bot, col_bot,
                  col_border, UI_MODE_SDF_RECT, 0.5f);
}

void ui_gfx_shadow(float x, float y, float w, float h,
                   float radius, float blur_px, uint32_t col_shadow)
{
    ui_vtx_t *q;
    float hw, hh, pad;
    if (w <= 0.0f || h <= 0.0f) return;
    if (blur_px < 1.0f) blur_px = 1.0f;
    q = dl_alloc_quad(NULL);
    if (!q) return;
    hw  = w * 0.5f;
    hh  = h * 0.5f;
    pad = blur_px;
    if (radius < 0.0f) radius = 0.0f;
    fill_quad_vtx(q, x - pad, y - pad, x + w + pad, y + h + pad,
                  -(hw + pad), -(hh + pad), (hw + pad), (hh + pad),
                  hw, hh, radius, blur_px,
                  col_shadow, col_shadow, col_shadow, col_shadow,
                  0u, UI_MODE_SDF_SHADOW, 0.5f);
}

void ui_gfx_line(float x0, float y0, float x1, float y1,
                 float thickness, uint32_t col)
{
    float dx = x1 - x0;
    float dy = y1 - y0;
    float len = sqrtf(dx * dx + dy * dy);
    float nx, ny, ht;
    ui_vtx_t *q;
    uint32_t c;

    if (len < 0.001f || thickness <= 0.0f) return;
    q = dl_alloc_quad(NULL);
    if (!q) return;

    ht = thickness * 0.5f;
    nx = -dy / len * ht;
    ny =  dx / len * ht;
    c  = apply_global_alpha(col);

    {
        float hl = len * 0.5f;
        ui_vtx_t v0 = { x0 - nx, y0 - ny, -hl, -ht, hl, ht, 0.0f, 0.0f, c, 0u, UI_MODE_SDF_RECT, 0.5f };
        ui_vtx_t v1 = { x1 - nx, y1 - ny,  hl, -ht, hl, ht, 0.0f, 0.0f, c, 0u, UI_MODE_SDF_RECT, 0.5f };
        ui_vtx_t v2 = { x1 + nx, y1 + ny,  hl,  ht, hl, ht, 0.0f, 0.0f, c, 0u, UI_MODE_SDF_RECT, 0.5f };
        ui_vtx_t v3 = { x0 + nx, y0 + ny, -hl,  ht, hl, ht, 0.0f, 0.0f, c, 0u, UI_MODE_SDF_RECT, 0.5f };
        q[0] = v0; q[1] = v1; q[2] = v2;
        q[3] = v0; q[4] = v2; q[5] = v3;
    }
}

void ui_gfx_glyph_quad(float x, float y, float w, float h,
                       float u0, float v0, float u1, float v1,
                       uint32_t col)
{
    ui_vtx_t *q;
    if (w <= 0.0f || h <= 0.0f) return;
    q = dl_alloc_quad(NULL);
    if (!q) return;
    fill_quad_vtx(q, x, y, x + w, y + h,
                  u0, v0, u1, v1,
                  0.0f, 0.0f, 0.0f, 0.0f,
                  col, col, col, col,
                  0u, UI_MODE_GLYPH_A8, 0.5f);
}

void ui_gfx_tex_quad(void *tex, float x, float y, float w, float h,
                     float u0, float v0, float u1, float v1,
                     uint32_t col)
{
    ui_vtx_t *q;
    if (!tex || w <= 0.0f || h <= 0.0f) return;
    q = dl_alloc_quad(tex);
    if (!q) return;
    fill_quad_vtx(q, x, y, x + w, y + h,
                  u0, v0, u1, v1,
                  0.0f, 0.0f, 0.0f, 0.0f,
                  col, col, col, col,
                  0u, UI_MODE_RGBA_TEX, 0.5f);
}
