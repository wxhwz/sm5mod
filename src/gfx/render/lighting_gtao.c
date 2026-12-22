/* ============================================================================
 * lighting_gtao.c - Opaque-Isolated Screen-Space GTAO, Contact Shadows &
 *                   Shadow-Map Volumetric Sun Shafts
 *
 * Architecture:
 *   - Subscribes to d3d_scene_pipe_reg_opaque_split() (pre-transparent split)
 *     so translucent VFX (fire, trails, smoke, water) are never darkened.
 *   - In MSAA mode, triggers gfx_msaa_ensure_z_replayed() before sampling
 *     RT[5] INTZ depth.
 *   - Uses d3d_hub_orig() raw D3D9 calls (zero tracker pollution / vtable
 *     overhead) and d3d_hub_reg_lifecycle() for clean ResetEx/RT cleanup.
 *   - Fused single-pass full-res composite (ONE, SRCALPHA, CWE=RGB):
 *       dst_rgb' = (vol_rgb + sky_bounce_rgb) + dst_rgb * (ao * cs)
 *   - Offline-compiled SM3.0 shaders from shaders/compiled/p2_lighting_shaders.h.
 *   - Note: P2.3 Soft Shadow (PCSS) parameters are owned by shadow_cascade.c.
 * ============================================================================ */
#include "gfx/render/lighting_gtao.h"
#include "gfx/render/depth_intz.h"
#include "gfx/render/aa_msaa.h"
#include "gfx/render/atmo_fog.h"
#include "gfx/shadow/shadow_cascade.h"
#include "d3d/d3d_hub.h"
#include "d3d/d3d_scene_pipe.h"
#include "addr/sm5_va.h"
#include "core/sm5_log.h"
#include "core/sm5_param.h"
#include "compiled/p2_lighting_shaders.h"

#include <d3d9.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* CViewContext / Camera layout offsets (verified across TW/EN builds) */
#define LIT_VIEW_CAM0_OFF     0x38u
#define LIT_VIEW_CAM_STRIDE   0x280u
#define LIT_CAM_EYE_OFF       0x04u
#define LIT_CAM_VIEW_OFF      0x74u
#define LIT_CAM_PROJ_OFF      0xB4u
#define LIT_CAM_NEAR_OFF      0x134u
#define LIT_CAM_FAR_OFF       0x138u

#define LIT_DEBUG_COUNT       7

typedef void (__thiscall *pfn_lit_flush_batch_t)(void *ksg_dev);

typedef struct {
    float x, y;
    float u, v;
} lit_fs_vtx_t;

/* ---- Runtime Configuration & Telemetry ---- */
typedef struct {
    int32_t  boot_enable;
    int32_t  live_enable;
    int32_t  ao_enable;
    int32_t  cs_enable;
    int32_t  vol_enable;
    int32_t  debug_view;
    int32_t  profile_gpu;

    /* GTAO parameters */
    float    ao_strength;
    float    ao_power;
    float    ao_radius_world;
    float    ao_max_px;
    float    ao_falloff;
    float    ao_thickness_bias;
    float    ao_min_floor;
    float    ao_fade_start;
    float    ao_fade_end;
    float    ao_sky_bounce;
    float    ao_fog_floor_boost;
    float    ao_fog_bounce_boost;
    float    bilateral_sharpness;
    int32_t  temporal_jitter;

    /* Contact shadow parameters */
    float    cs_strength;
    float    cs_world_len;
    float    cs_thickness;
    float    cs_normal_bias;
    float    cs_fade_start;
    float    cs_fade_end;

    /* Volumetric sun shaft parameters */
    float    vol_strength;
    float    vol_max_dist;
    float    vol_hg_g;
    float    vol_height_falloff;
    float    vol_shadow_bias;
    float    vol_max_clamp;
    int32_t  vol_far_only;

    /* Read-only live telemetry */
    int32_t  stat_active_mode;
    int32_t  stat_vp_w;
    int32_t  stat_vp_h;
    int32_t  stat_vol_shadow_ok;
    uint32_t stat_frames;
    uint32_t stat_resets;
    uint32_t stat_gpu_depth_us;
    uint32_t stat_gpu_gtao_cs_us;
    uint32_t stat_gpu_blur_us;
    uint32_t stat_gpu_vol_us;
    uint32_t stat_gpu_comp_us;
    uint32_t stat_gpu_total_us;
    uint32_t stat_cpu_us;
    int32_t  stat_last_hr;
    float    stat_sun_dir_y;
    float    stat_amb_luma;
    float    stat_clarity_f;
    float    stat_eff_ao_floor;
    float    stat_eff_ao_bounce;
} lit_cfg_t;

static lit_cfg_t g_lit = {
    1,          /* boot_enable */
    1,          /* live_enable */
    1,          /* ao_enable */
    1,          /* cs_enable */
    0,          /* vol_enable (run.bat shipping default: 0) */
    0,          /* debug_view */
    0,          /* profile_gpu */

    0.65f,      /* ao_strength */
    1.18f,      /* ao_power */
    125.0f,     /* ao_radius_world */
    42.0f,      /* ao_max_px */
    0.45f,      /* ao_falloff */
    2.20f,      /* ao_thickness_bias */
    0.42f,      /* ao_min_floor */
    3800.0f,    /* ao_fade_start */
    7800.0f,    /* ao_fade_end */
    0.11f,      /* ao_sky_bounce */
    0.06f,      /* ao_fog_floor_boost */
    0.04f,      /* ao_fog_bounce_boost */
    0.055f,     /* bilateral_sharpness */
    1,          /* temporal_jitter */

    0.20f,      /* cs_strength (run.bat shipping default: 0.20) */
    85.0f,      /* cs_world_len */
    42.0f,      /* cs_thickness */
    2.80f,      /* cs_normal_bias */
    2400.0f,    /* cs_fade_start */
    4800.0f,    /* cs_fade_end */

    0.22f,      /* vol_strength */
    11000.0f,   /* vol_max_dist */
    0.72f,      /* vol_hg_g */
    0.00035f,   /* vol_height_falloff */
    0.00080f,   /* vol_shadow_bias */
    0.35f,      /* vol_max_clamp */
    0,          /* vol_far_only */

    0, 0, 0, 0, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0,
    0.0f, 0.0f, 0.0f, 0.42f, 0.11f
};

static const char *const k_debug_view_names[LIT_DEBUG_COUNT] = {
    "final", "ao", "cs", "aocs", "normal", "depth", "vol"
};

/* ---- Internal State ---- */
static int           g_lit_booted        = 0;
static LARGE_INTEGER g_lit_qpc_freq;
static uint32_t      g_lit_frame_counter = 0;

/* Owned D3D9 device objects (all D3DPOOL_DEFAULT -> 0 MB 32-bit VA) */
static IDirect3DDevice9            *g_lit_dev       = NULL;
static IDirect3DVertexDeclaration9 *g_lit_vdecl     = NULL;
static IDirect3DVertexBuffer9      *g_lit_vb        = NULL;
static IDirect3DVertexShader9      *g_lit_vs_fs     = NULL;
static IDirect3DPixelShader9       *g_lit_ps_depth  = NULL;
static IDirect3DPixelShader9       *g_lit_ps_dmip   = NULL;
static IDirect3DPixelShader9       *g_lit_ps_gtao   = NULL;
static IDirect3DPixelShader9       *g_lit_ps_bilat  = NULL;
static IDirect3DPixelShader9       *g_lit_ps_vol    = NULL;
static IDirect3DPixelShader9       *g_lit_ps_volb   = NULL;
static IDirect3DPixelShader9       *g_lit_ps_comp   = NULL;
static IDirect3DPixelShader9       *g_lit_ps_debug  = NULL;

static IDirect3DTexture9           *g_lit_black_tex = NULL;

/* Resolution-dependent render targets */
static int                g_rt_vp_w = 0, g_rt_vp_h = 0;
static int                g_half_w  = 0, g_half_h  = 0;
static int                g_qtr_w   = 0, g_qtr_h   = 0;
static int                g_oct_w   = 0, g_oct_h   = 0;
static int                g_res_logged  = 0;
static int                g_caps_probed = 0;
static int                g_r32f_ok     = 0;
static int                g_fp16_vol_ok = 0;

static IDirect3DTexture9 *g_depth_tex[3]  = { NULL, NULL, NULL }; /* half, qtr, oct (R32F) */
static IDirect3DSurface9 *g_depth_surf[3] = { NULL, NULL, NULL };
static IDirect3DTexture9 *g_aocs_tex[2]   = { NULL, NULL };       /* half ping-pong (A8R8G8B8) */
static IDirect3DSurface9 *g_aocs_surf[2]  = { NULL, NULL };
static IDirect3DTexture9 *g_vol_tex[2]    = { NULL, NULL };       /* qtr ping-pong (FP16/BGRA8) */
static IDirect3DSurface9 *g_vol_surf[2]   = { NULL, NULL };
static int                g_depth_ready_this_view = 0;

/* Double-buffered D3D9 GPU timestamp queries (6 timestamps per bank) */
static IDirect3DQuery9 *g_ts_freq     = NULL;
static IDirect3DQuery9 *g_ts_disj[2]  = { NULL, NULL };
static IDirect3DQuery9 *g_ts_q[2][6]  = { { NULL }, { NULL } };
static int              g_ts_valid[2] = { 0, 0 };
static int              g_ts_bank     = 0;

/* ---- Utilities ---- */
static void lit_safe_release(void **pp)
{
    if (pp && *pp) {
        IUnknown *u = (IUnknown *)(*pp);
        *pp = NULL;
        u->lpVtbl->Release(u);
    }
}

static float lit_clampf(float x, float lo, float hi)
{
    if (!(x >= lo)) return lo;
    if (x > hi)     return hi;
    return x;
}

static int lit_finite3(const float *p)
{
    return (isfinite(p[0]) && isfinite(p[1]) && isfinite(p[2])) ? 1 : 0;
}

static int lit_ts_bank_ready(int bank)
{
    int k;
    if (!g_ts_freq || !g_ts_disj[bank])
        return 0;
    for (k = 0; k < 6; ++k) {
        if (!g_ts_q[bank][k])
            return 0;
    }
    return 1;
}

/* ---- Raw D3D9 State Save / Restore (bypasses all vtable hooks via d3d_hub_orig) ---- */
typedef struct {
    IDirect3DSurface9           *rt0;
    IDirect3DSurface9           *ds;
    D3DVIEWPORT9                 vp;
    RECT                         scissor;
    IDirect3DVertexShader9      *vs;
    IDirect3DPixelShader9       *ps;
    IDirect3DVertexDeclaration9 *vdecl;
    DWORD                        fvf;
    IDirect3DVertexBuffer9      *vb0;
    UINT                         vb0_off;
    UINT                         vb0_stride;
    IDirect3DBaseTexture9       *tex[4];
    DWORD                        su[4], sv[4], bcol[4], mag[4], minf[4], mip[4], srgbt[4], bias[4];
    DWORD                        zen, zwr, at, cull, ab, srcb, dstb, bop, sten, cw, scis, srgbw, msaa;
    float                        vsc[2 * 4];
    float                        psc[16 * 4];
} lit_d3d_state_t;

static void lit_save_state(IDirect3DDevice9 *dev, const d3d_hub_orig_t *o, lit_d3d_state_t *st)
{
    int i;
    memset(st, 0, sizeof(*st));

    if (o && o->GetRT) o->GetRT(dev, 0u, (void **)&st->rt0);
    else dev->lpVtbl->GetRenderTarget(dev, 0u, &st->rt0);
    if (o && o->GetDS) o->GetDS(dev, (void **)&st->ds);
    else dev->lpVtbl->GetDepthStencilSurface(dev, &st->ds);
    if (o && o->GetViewport) o->GetViewport(dev, &st->vp);
    else dev->lpVtbl->GetViewport(dev, &st->vp);
    dev->lpVtbl->GetScissorRect(dev, &st->scissor);

    if (o && o->GetVS) o->GetVS(dev, (void **)&st->vs);
    else dev->lpVtbl->GetVertexShader(dev, &st->vs);
    if (o && o->GetPS) o->GetPS(dev, (void **)&st->ps);
    else dev->lpVtbl->GetPixelShader(dev, &st->ps);
    if (o && o->GetVDecl) o->GetVDecl(dev, (void **)&st->vdecl);
    else dev->lpVtbl->GetVertexDeclaration(dev, &st->vdecl);
    if (!st->vdecl)
        dev->lpVtbl->GetFVF(dev, &st->fvf);
    if (o && o->GetStream) o->GetStream(dev, 0u, (void **)&st->vb0, &st->vb0_off, &st->vb0_stride);
    else dev->lpVtbl->GetStreamSource(dev, 0u, &st->vb0, &st->vb0_off, &st->vb0_stride);

    for (i = 0; i < 4; ++i) {
        if (o && o->GetTex) o->GetTex(dev, (DWORD)i, (void **)&st->tex[i]);
        else dev->lpVtbl->GetTexture(dev, (DWORD)i, &st->tex[i]);
        dev->lpVtbl->GetSamplerState(dev, (DWORD)i, D3DSAMP_ADDRESSU,      &st->su[i]);
        dev->lpVtbl->GetSamplerState(dev, (DWORD)i, D3DSAMP_ADDRESSV,      &st->sv[i]);
        dev->lpVtbl->GetSamplerState(dev, (DWORD)i, D3DSAMP_BORDERCOLOR,   &st->bcol[i]);
        dev->lpVtbl->GetSamplerState(dev, (DWORD)i, D3DSAMP_MAGFILTER,     &st->mag[i]);
        dev->lpVtbl->GetSamplerState(dev, (DWORD)i, D3DSAMP_MINFILTER,     &st->minf[i]);
        dev->lpVtbl->GetSamplerState(dev, (DWORD)i, D3DSAMP_MIPFILTER,     &st->mip[i]);
        dev->lpVtbl->GetSamplerState(dev, (DWORD)i, D3DSAMP_SRGBTEXTURE,   &st->srgbt[i]);
        dev->lpVtbl->GetSamplerState(dev, (DWORD)i, D3DSAMP_MIPMAPLODBIAS, &st->bias[i]);
    }

    if (o && o->GetRS) {
        o->GetRS(dev, D3DRS_ZENABLE,              &st->zen);
        o->GetRS(dev, D3DRS_ZWRITEENABLE,         &st->zwr);
        o->GetRS(dev, D3DRS_ALPHATESTENABLE,      &st->at);
        o->GetRS(dev, D3DRS_CULLMODE,             &st->cull);
        o->GetRS(dev, D3DRS_ALPHABLENDENABLE,     &st->ab);
        o->GetRS(dev, D3DRS_SRCBLEND,             &st->srcb);
        o->GetRS(dev, D3DRS_DESTBLEND,            &st->dstb);
        o->GetRS(dev, D3DRS_BLENDOP,              &st->bop);
        o->GetRS(dev, D3DRS_STENCILENABLE,        &st->sten);
        o->GetRS(dev, D3DRS_COLORWRITEENABLE,     &st->cw);
        o->GetRS(dev, D3DRS_SCISSORTESTENABLE,    &st->scis);
        o->GetRS(dev, D3DRS_SRGBWRITEENABLE,      &st->srgbw);
        o->GetRS(dev, D3DRS_MULTISAMPLEANTIALIAS, &st->msaa);
    } else {
        dev->lpVtbl->GetRenderState(dev, D3DRS_ZENABLE,              &st->zen);
        dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE,         &st->zwr);
        dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHATESTENABLE,      &st->at);
        dev->lpVtbl->GetRenderState(dev, D3DRS_CULLMODE,             &st->cull);
        dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE,     &st->ab);
        dev->lpVtbl->GetRenderState(dev, D3DRS_SRCBLEND,             &st->srcb);
        dev->lpVtbl->GetRenderState(dev, D3DRS_DESTBLEND,            &st->dstb);
        dev->lpVtbl->GetRenderState(dev, D3DRS_BLENDOP,              &st->bop);
        dev->lpVtbl->GetRenderState(dev, D3DRS_STENCILENABLE,        &st->sten);
        dev->lpVtbl->GetRenderState(dev, D3DRS_COLORWRITEENABLE,     &st->cw);
        dev->lpVtbl->GetRenderState(dev, D3DRS_SCISSORTESTENABLE,    &st->scis);
        dev->lpVtbl->GetRenderState(dev, D3DRS_SRGBWRITEENABLE,      &st->srgbw);
        dev->lpVtbl->GetRenderState(dev, D3DRS_MULTISAMPLEANTIALIAS, &st->msaa);
    }

    if (o && o->GetVSCF) o->GetVSCF(dev, 0u, st->vsc, 2u);
    else dev->lpVtbl->GetVertexShaderConstantF(dev, 0u, st->vsc, 2u);
    if (o && o->GetPSCF) o->GetPSCF(dev, 0u, st->psc, 16u);
    else dev->lpVtbl->GetPixelShaderConstantF(dev, 0u, st->psc, 16u);
}

static void lit_restore_state(IDirect3DDevice9 *dev, const d3d_hub_orig_t *o, lit_d3d_state_t *st)
{
    int i;
    for (i = 0; i < 4; ++i) {
        if (o && o->SetTex) o->SetTex(dev, (DWORD)i, st->tex[i]);
        else dev->lpVtbl->SetTexture(dev, (DWORD)i, st->tex[i]);
        if (o && o->SetSS) {
            o->SetSS(dev, (DWORD)i, D3DSAMP_ADDRESSU,      st->su[i]);
            o->SetSS(dev, (DWORD)i, D3DSAMP_ADDRESSV,      st->sv[i]);
            o->SetSS(dev, (DWORD)i, D3DSAMP_BORDERCOLOR,   st->bcol[i]);
            o->SetSS(dev, (DWORD)i, D3DSAMP_MAGFILTER,     st->mag[i]);
            o->SetSS(dev, (DWORD)i, D3DSAMP_MINFILTER,     st->minf[i]);
            o->SetSS(dev, (DWORD)i, D3DSAMP_MIPFILTER,     st->mip[i]);
            o->SetSS(dev, (DWORD)i, D3DSAMP_SRGBTEXTURE,   st->srgbt[i]);
            o->SetSS(dev, (DWORD)i, D3DSAMP_MIPMAPLODBIAS, st->bias[i]);
        } else {
            dev->lpVtbl->SetSamplerState(dev, (DWORD)i, D3DSAMP_ADDRESSU,      st->su[i]);
            dev->lpVtbl->SetSamplerState(dev, (DWORD)i, D3DSAMP_ADDRESSV,      st->sv[i]);
            dev->lpVtbl->SetSamplerState(dev, (DWORD)i, D3DSAMP_BORDERCOLOR,   st->bcol[i]);
            dev->lpVtbl->SetSamplerState(dev, (DWORD)i, D3DSAMP_MAGFILTER,     st->mag[i]);
            dev->lpVtbl->SetSamplerState(dev, (DWORD)i, D3DSAMP_MINFILTER,     st->minf[i]);
            dev->lpVtbl->SetSamplerState(dev, (DWORD)i, D3DSAMP_MIPFILTER,     st->mip[i]);
            dev->lpVtbl->SetSamplerState(dev, (DWORD)i, D3DSAMP_SRGBTEXTURE,   st->srgbt[i]);
            dev->lpVtbl->SetSamplerState(dev, (DWORD)i, D3DSAMP_MIPMAPLODBIAS, st->bias[i]);
        }
        lit_safe_release((void **)&st->tex[i]);
    }

    /* Always unbind DS -> set RT0 -> restore DS to stay 100% MSAA-transition safe */
    if (o && o->SetDS) o->SetDS(dev, NULL);
    else dev->lpVtbl->SetDepthStencilSurface(dev, NULL);
    if (o && o->SetRT) o->SetRT(dev, 0u, st->rt0);
    else dev->lpVtbl->SetRenderTarget(dev, 0u, st->rt0);
    if (o && o->SetDS) o->SetDS(dev, st->ds);
    else dev->lpVtbl->SetDepthStencilSurface(dev, st->ds);
    lit_safe_release((void **)&st->rt0);
    lit_safe_release((void **)&st->ds);

    if (o && o->SetViewport) o->SetViewport(dev, &st->vp);
    else dev->lpVtbl->SetViewport(dev, &st->vp);
    dev->lpVtbl->SetScissorRect(dev, &st->scissor);

    if (o && o->SetVS) o->SetVS(dev, st->vs);
    else dev->lpVtbl->SetVertexShader(dev, st->vs);
    if (o && o->SetPS) o->SetPS(dev, st->ps);
    else dev->lpVtbl->SetPixelShader(dev, st->ps);
    lit_safe_release((void **)&st->vs);
    lit_safe_release((void **)&st->ps);

    if (st->vdecl) {
        if (o && o->SetVDecl) o->SetVDecl(dev, st->vdecl);
        else dev->lpVtbl->SetVertexDeclaration(dev, st->vdecl);
        lit_safe_release((void **)&st->vdecl);
    } else if (st->fvf) {
        dev->lpVtbl->SetFVF(dev, st->fvf);
    }
    if (o && o->SetStream) o->SetStream(dev, 0u, st->vb0, st->vb0_off, st->vb0_stride);
    else dev->lpVtbl->SetStreamSource(dev, 0u, st->vb0, st->vb0_off, st->vb0_stride);
    lit_safe_release((void **)&st->vb0);

    if (o && o->SetRS) {
        o->SetRS(dev, D3DRS_ZENABLE,              st->zen);
        o->SetRS(dev, D3DRS_ZWRITEENABLE,         st->zwr);
        o->SetRS(dev, D3DRS_ALPHATESTENABLE,      st->at);
        o->SetRS(dev, D3DRS_CULLMODE,             st->cull);
        o->SetRS(dev, D3DRS_ALPHABLENDENABLE,     st->ab);
        o->SetRS(dev, D3DRS_SRCBLEND,             st->srcb);
        o->SetRS(dev, D3DRS_DESTBLEND,            st->dstb);
        o->SetRS(dev, D3DRS_BLENDOP,              st->bop);
        o->SetRS(dev, D3DRS_STENCILENABLE,        st->sten);
        o->SetRS(dev, D3DRS_COLORWRITEENABLE,     st->cw);
        o->SetRS(dev, D3DRS_SCISSORTESTENABLE,    st->scis);
        o->SetRS(dev, D3DRS_SRGBWRITEENABLE,      st->srgbw);
        o->SetRS(dev, D3DRS_MULTISAMPLEANTIALIAS, st->msaa);
    } else {
        dev->lpVtbl->SetRenderState(dev, D3DRS_ZENABLE,              st->zen);
        dev->lpVtbl->SetRenderState(dev, D3DRS_ZWRITEENABLE,         st->zwr);
        dev->lpVtbl->SetRenderState(dev, D3DRS_ALPHATESTENABLE,      st->at);
        dev->lpVtbl->SetRenderState(dev, D3DRS_CULLMODE,             st->cull);
        dev->lpVtbl->SetRenderState(dev, D3DRS_ALPHABLENDENABLE,     st->ab);
        dev->lpVtbl->SetRenderState(dev, D3DRS_SRCBLEND,             st->srcb);
        dev->lpVtbl->SetRenderState(dev, D3DRS_DESTBLEND,            st->dstb);
        dev->lpVtbl->SetRenderState(dev, D3DRS_BLENDOP,              st->bop);
        dev->lpVtbl->SetRenderState(dev, D3DRS_STENCILENABLE,        st->sten);
        dev->lpVtbl->SetRenderState(dev, D3DRS_COLORWRITEENABLE,     st->cw);
        dev->lpVtbl->SetRenderState(dev, D3DRS_SCISSORTESTENABLE,    st->scis);
        dev->lpVtbl->SetRenderState(dev, D3DRS_SRGBWRITEENABLE,      st->srgbw);
        dev->lpVtbl->SetRenderState(dev, D3DRS_MULTISAMPLEANTIALIAS, st->msaa);
    }

    if (o && o->SetVSCF) o->SetVSCF(dev, 0u, st->vsc, 2u);
    else dev->lpVtbl->SetVertexShaderConstantF(dev, 0u, st->vsc, 2u);
    if (o && o->SetPSCF) o->SetPSCF(dev, 0u, st->psc, 16u);
    else dev->lpVtbl->SetPixelShaderConstantF(dev, 0u, st->psc, 16u);
}

/* ---- Resource Management ---- */
static void lit_release_rts(void)
{
    int i;
    for (i = 0; i < 3; ++i) {
        lit_safe_release((void **)&g_depth_surf[i]);
        lit_safe_release((void **)&g_depth_tex[i]);
    }
    for (i = 0; i < 2; ++i) {
        lit_safe_release((void **)&g_aocs_surf[i]);
        lit_safe_release((void **)&g_aocs_tex[i]);
        lit_safe_release((void **)&g_vol_surf[i]);
        lit_safe_release((void **)&g_vol_tex[i]);
    }
    g_rt_vp_w = g_rt_vp_h = 0;
    g_half_w = g_half_h = 0;
    g_qtr_w  = g_qtr_h  = 0;
    g_oct_w  = g_oct_h  = 0;
    g_res_logged = 0;
}

static void lit_release_all(const char *reason, int drop_shaders)
{
    int b, k;
    int had_any = (g_depth_tex[0] || g_lit_vb || g_lit_black_tex ||
                   (drop_shaders && (g_lit_vs_fs || g_lit_vdecl))) ? 1 : 0;
    g_depth_ready_this_view = 0;
    lit_release_rts();
    lit_safe_release((void **)&g_lit_vb);
    lit_safe_release((void **)&g_lit_black_tex);
    lit_safe_release((void **)&g_ts_freq);
    for (b = 0; b < 2; ++b) {
        lit_safe_release((void **)&g_ts_disj[b]);
        for (k = 0; k < 6; ++k)
            lit_safe_release((void **)&g_ts_q[b][k]);
        g_ts_valid[b] = 0;
    }
    if (drop_shaders) {
        lit_safe_release((void **)&g_lit_vdecl);
        lit_safe_release((void **)&g_lit_vs_fs);
        lit_safe_release((void **)&g_lit_ps_depth);
        lit_safe_release((void **)&g_lit_ps_dmip);
        lit_safe_release((void **)&g_lit_ps_gtao);
        lit_safe_release((void **)&g_lit_ps_bilat);
        lit_safe_release((void **)&g_lit_ps_vol);
        lit_safe_release((void **)&g_lit_ps_volb);
        lit_safe_release((void **)&g_lit_ps_comp);
        lit_safe_release((void **)&g_lit_ps_debug);
        g_lit_dev = NULL;
    }
    if (had_any) {
        g_lit.stat_resets++;
        SM5_LOGI("lighting", "released resources (%s, drop_shaders=%d)",
                reason ? reason : "?", drop_shaders);
    }
}

static void lit_probe_caps(IDirect3DDevice9 *dev)
{
    IDirect3D9 *d3d9 = NULL;
    D3DDEVICE_CREATION_PARAMETERS cp;
    D3DDISPLAYMODE dm;

    if (g_caps_probed || !dev)
        return;
    g_caps_probed = 1;
    g_r32f_ok = 0;
    g_fp16_vol_ok = 0;

    if (FAILED(dev->lpVtbl->GetDirect3D(dev, &d3d9)) || !d3d9)
        return;
    memset(&cp, 0, sizeof(cp));
    memset(&dm, 0, sizeof(dm));
    if (SUCCEEDED(dev->lpVtbl->GetCreationParameters(dev, &cp)) &&
        SUCCEEDED(d3d9->lpVtbl->GetAdapterDisplayMode(d3d9, cp.AdapterOrdinal, &dm))) {
        HRESULT h_r32 = d3d9->lpVtbl->CheckDeviceFormat(
            d3d9, cp.AdapterOrdinal, cp.DeviceType, dm.Format,
            D3DUSAGE_RENDERTARGET, D3DRTYPE_TEXTURE, D3DFMT_R32F);
        HRESULT h_fp16_rt = d3d9->lpVtbl->CheckDeviceFormat(
            d3d9, cp.AdapterOrdinal, cp.DeviceType, dm.Format,
            D3DUSAGE_RENDERTARGET, D3DRTYPE_TEXTURE, D3DFMT_A16B16G16R16F);
        HRESULT h_fp16_fl = d3d9->lpVtbl->CheckDeviceFormat(
            d3d9, cp.AdapterOrdinal, cp.DeviceType, dm.Format,
            D3DUSAGE_QUERY_FILTER, D3DRTYPE_TEXTURE, D3DFMT_A16B16G16R16F);
        g_r32f_ok     = SUCCEEDED(h_r32) ? 1 : 0;
        g_fp16_vol_ok = (SUCCEEDED(h_fp16_rt) && SUCCEEDED(h_fp16_fl)) ? 1 : 0;
        SM5_LOGI("lighting", "caps R32F_RT=%d FP16_VOL=%d", g_r32f_ok, g_fp16_vol_ok);
    }
    lit_safe_release((void **)&d3d9);
}

static int lit_ensure_device_objects(IDirect3DDevice9 *dev, const d3d_hub_orig_t *o)
{
    HRESULT hr;
    if (!dev)
        return 0;
    if (g_lit_dev && g_lit_dev != dev) {
        lit_release_all("device-changed", 1);
        g_caps_probed = 0;
    }
    g_lit_dev = dev;
    lit_probe_caps(dev);
    if (!g_r32f_ok)
        return 0;

    if (!g_lit_vdecl) {
        static const D3DVERTEXELEMENT9 decl[3] = {
            { 0, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
            { 0, 8, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
            D3DDECL_END()
        };
        hr = dev->lpVtbl->CreateVertexDeclaration(dev, decl, &g_lit_vdecl);
        if (FAILED(hr)) { g_lit.stat_last_hr = (int32_t)hr; return 0; }
    }

    if (!g_lit_vb) {
        static const lit_fs_vtx_t k_tri[3] = {
            { -1.0f,  1.0f, 0.0f, 0.0f },
            {  3.0f,  1.0f, 2.0f, 0.0f },
            { -1.0f, -3.0f, 0.0f, 2.0f }
        };
        void *mapped = NULL;
        hr = dev->lpVtbl->CreateVertexBuffer(dev, (UINT)sizeof(k_tri), D3DUSAGE_WRITEONLY,
                                             0u, D3DPOOL_DEFAULT, &g_lit_vb, NULL);
        if (FAILED(hr) || !g_lit_vb) { g_lit.stat_last_hr = (int32_t)hr; return 0; }
        if (SUCCEEDED(g_lit_vb->lpVtbl->Lock(g_lit_vb, 0u, (UINT)sizeof(k_tri), &mapped, 0u)) && mapped) {
            memcpy(mapped, k_tri, sizeof(k_tri));
            g_lit_vb->lpVtbl->Unlock(g_lit_vb);
        } else {
            lit_safe_release((void **)&g_lit_vb);
            return 0;
        }
    }

    if (!g_lit_black_tex) {
        hr = dev->lpVtbl->CreateTexture(dev, 1u, 1u, 1u, D3DUSAGE_RENDERTARGET,
                                        D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_lit_black_tex, NULL);
        if (SUCCEEDED(hr) && g_lit_black_tex) {
            IDirect3DSurface9 *s = NULL;
            if (SUCCEEDED(g_lit_black_tex->lpVtbl->GetSurfaceLevel(g_lit_black_tex, 0u, &s)) && s) {
                dev->lpVtbl->ColorFill(dev, s, NULL, 0x00000000u);
                lit_safe_release((void **)&s);
            }
        }
    }

    {
        d3d_pfn_create_vs_t fn_cvs = (o && o->CreateVS) ? o->CreateVS : (d3d_pfn_create_vs_t)dev->lpVtbl->CreateVertexShader;
        d3d_pfn_create_ps_t fn_cps = (o && o->CreatePS) ? o->CreatePS : (d3d_pfn_create_ps_t)dev->lpVtbl->CreatePixelShader;

        if (!g_lit_vs_fs)    { hr = fn_cvs(dev, k_p2_vs_fs,         (void **)&g_lit_vs_fs);    if (FAILED(hr)) goto sh_fail; }
        if (!g_lit_ps_depth) { hr = fn_cps(dev, k_p2_ps_lin_depth,  (void **)&g_lit_ps_depth); if (FAILED(hr)) goto sh_fail; }
        if (!g_lit_ps_dmip)  { hr = fn_cps(dev, k_p2_ps_depth_mip,  (void **)&g_lit_ps_dmip);  if (FAILED(hr)) goto sh_fail; }
        if (!g_lit_ps_gtao)  { hr = fn_cps(dev, k_p2_ps_gtao_cs,    (void **)&g_lit_ps_gtao);  if (FAILED(hr)) goto sh_fail; }
        if (!g_lit_ps_bilat) { hr = fn_cps(dev, k_p2_ps_bilateral,  (void **)&g_lit_ps_bilat); if (FAILED(hr)) goto sh_fail; }
        if (!g_lit_ps_vol)   { hr = fn_cps(dev, k_p2_ps_volumetric, (void **)&g_lit_ps_vol);   if (FAILED(hr)) goto sh_fail; }
        if (!g_lit_ps_volb)  { hr = fn_cps(dev, k_p2_ps_vol_blur,   (void **)&g_lit_ps_volb);  if (FAILED(hr)) goto sh_fail; }
        if (!g_lit_ps_comp)  { hr = fn_cps(dev, k_p2_ps_composite,  (void **)&g_lit_ps_comp);  if (FAILED(hr)) goto sh_fail; }
        if (!g_lit_ps_debug) { hr = fn_cps(dev, k_p2_ps_debug,      (void **)&g_lit_ps_debug); if (FAILED(hr)) goto sh_fail; }
    }

    if (g_lit.profile_gpu && !g_ts_freq) {
        if (SUCCEEDED(dev->lpVtbl->CreateQuery(dev, D3DQUERYTYPE_TIMESTAMPFREQ, &g_ts_freq))) {
            int b, k;
            for (b = 0; b < 2; ++b) {
                dev->lpVtbl->CreateQuery(dev, D3DQUERYTYPE_TIMESTAMPDISJOINT, &g_ts_disj[b]);
                for (k = 0; k < 6; ++k)
                    dev->lpVtbl->CreateQuery(dev, D3DQUERYTYPE_TIMESTAMP, &g_ts_q[b][k]);
            }
        }
    }
    return 1;

sh_fail:
    g_lit.stat_last_hr = (int32_t)hr;
    SM5_LOGI("lighting", "shader creation failed hr=%08lX", (unsigned long)hr);
    return 0;
}

static int lit_ensure_rts(IDirect3DDevice9 *dev, int vp_w, int vp_h)
{
    int hw, hh, qw, qh, ow, oh, i;
    D3DFORMAT vol_fmt = g_fp16_vol_ok ? D3DFMT_A16B16G16R16F : D3DFMT_A8R8G8B8;
    HRESULT hr;

    if (g_depth_tex[0] && g_rt_vp_w == vp_w && g_rt_vp_h == vp_h)
        return 1;

    lit_release_rts();

    hw = vp_w / 2; if (hw < 1) hw = 1;
    hh = vp_h / 2; if (hh < 1) hh = 1;
    qw = hw / 2;   if (qw < 1) qw = 1;
    qh = hh / 2;   if (qh < 1) qh = 1;
    ow = qw / 2;   if (ow < 1) ow = 1;
    oh = qh / 2;   if (oh < 1) oh = 1;

    {
        int dw[3] = { hw, qw, ow };
        int dh[3] = { hh, qh, oh };
        for (i = 0; i < 3; ++i) {
            hr = dev->lpVtbl->CreateTexture(dev, (UINT)dw[i], (UINT)dh[i], 1u,
                                            D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT,
                                            &g_depth_tex[i], NULL);
            if (FAILED(hr) || !g_depth_tex[i]) goto fail;
            hr = g_depth_tex[i]->lpVtbl->GetSurfaceLevel(g_depth_tex[i], 0u, &g_depth_surf[i]);
            if (FAILED(hr) || !g_depth_surf[i]) goto fail;
        }
    }
    for (i = 0; i < 2; ++i) {
        hr = dev->lpVtbl->CreateTexture(dev, (UINT)hw, (UINT)hh, 1u,
                                        D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                                        &g_aocs_tex[i], NULL);
        if (FAILED(hr) || !g_aocs_tex[i]) goto fail;
        hr = g_aocs_tex[i]->lpVtbl->GetSurfaceLevel(g_aocs_tex[i], 0u, &g_aocs_surf[i]);
        if (FAILED(hr) || !g_aocs_surf[i]) goto fail;

        hr = dev->lpVtbl->CreateTexture(dev, (UINT)qw, (UINT)qh, 1u,
                                        D3DUSAGE_RENDERTARGET, vol_fmt, D3DPOOL_DEFAULT,
                                        &g_vol_tex[i], NULL);
        if (FAILED(hr) || !g_vol_tex[i]) goto fail;
        hr = g_vol_tex[i]->lpVtbl->GetSurfaceLevel(g_vol_tex[i], 0u, &g_vol_surf[i]);
        if (FAILED(hr) || !g_vol_surf[i]) goto fail;

        dev->lpVtbl->ColorFill(dev, g_aocs_surf[i], NULL, 0x80FFFF80u);
        dev->lpVtbl->ColorFill(dev, g_vol_surf[i],  NULL, 0x00000000u);
    }

    g_rt_vp_w = vp_w; g_rt_vp_h = vp_h;
    g_half_w  = hw;   g_half_h  = hh;
    g_qtr_w   = qw;   g_qtr_h   = qh;
    g_oct_w   = ow;   g_oct_h   = oh;

    if (!g_res_logged) {
        g_res_logged = 1;
        SM5_LOGI("lighting", "RTs ready vp=%dx%d half=%dx%d qtr=%dx%d oct=%dx%d (vol=%s)",
                vp_w, vp_h, hw, hh, qw, qh, ow, oh, g_fp16_vol_ok ? "FP16" : "BGRA8");
    }
    return 1;

fail:
    g_lit.stat_last_hr = (int32_t)hr;
    SM5_LOGI("lighting", "RT creation failed vp=%dx%d hr=%08lX", vp_w, vp_h, (unsigned long)hr);
    lit_release_rts();
    return 0;
}

/* ---- Raw Draw Helpers ---- */
static void lit_set_sampler(IDirect3DDevice9 *dev, const d3d_hub_orig_t *o,
                            DWORD stage, DWORD filter, DWORD addr, DWORD bcol)
{
    d3d_pfn_set_ss_t fn = (o && o->SetSS) ? o->SetSS : (d3d_pfn_set_ss_t)dev->lpVtbl->SetSamplerState;
    fn(dev, stage, D3DSAMP_ADDRESSU,      addr);
    fn(dev, stage, D3DSAMP_ADDRESSV,      addr);
    if (addr == D3DTADDRESS_BORDER)
        fn(dev, stage, D3DSAMP_BORDERCOLOR, bcol);
    fn(dev, stage, D3DSAMP_MAGFILTER,     filter);
    fn(dev, stage, D3DSAMP_MINFILTER,     filter);
    fn(dev, stage, D3DSAMP_MIPFILTER,     D3DTEXF_NONE);
    fn(dev, stage, D3DSAMP_SRGBTEXTURE,   0u);
    fn(dev, stage, D3DSAMP_MIPMAPLODBIAS, 0u);
}

static void lit_draw_fs(IDirect3DDevice9 *dev, const d3d_hub_orig_t *o,
                        IDirect3DSurface9 *dst_rt, int vp_x, int vp_y, int vp_w, int vp_h,
                        float uv_sx, float uv_sy, float uv_bx, float uv_by)
{
    D3DVIEWPORT9 vp;
    float vsc[8];

    if (o && o->SetRT) o->SetRT(dev, 0u, dst_rt);
    else dev->lpVtbl->SetRenderTarget(dev, 0u, dst_rt);

    vp.X = (DWORD)vp_x; vp.Y = (DWORD)vp_y;
    vp.Width = (DWORD)vp_w; vp.Height = (DWORD)vp_h;
    vp.MinZ = 0.0f; vp.MaxZ = 1.0f;
    if (o && o->SetViewport) o->SetViewport(dev, &vp);
    else dev->lpVtbl->SetViewport(dev, &vp);

    vsc[0] = 1.0f / (float)vp_w;
    vsc[1] = 1.0f / (float)vp_h;
    vsc[2] = uv_sx;
    vsc[3] = uv_sy;
    vsc[4] = uv_bx;
    vsc[5] = uv_by;
    vsc[6] = 0.0f;
    vsc[7] = 0.0f;
    if (o && o->SetVSCF) o->SetVSCF(dev, 0u, vsc, 2u);
    else dev->lpVtbl->SetVertexShaderConstantF(dev, 0u, vsc, 2u);

    if (o && o->DrawPrim) o->DrawPrim(dev, D3DPT_TRIANGLELIST, 0u, 1u);
    else dev->lpVtbl->DrawPrimitive(dev, D3DPT_TRIANGLELIST, 0u, 1u);
}

/* ---- Core Opaque/Transparent Split Callback ---- */
static void lit_on_opaque_split(int view_idx, d3d_pipe_mode_t mode)
{
    void *ksg_dev;
    IDirect3DDevice9 *dev;
    const d3d_hub_orig_t *o;
    void **rt_chain;
    void *rt5_wrap;
    IDirect3DBaseTexture9 *intz_tex;
    int intz_w, intz_h;
    char *vctx, *cam;
    const float *cam_eye, *cam_view, *cam_proj;
    float z_near, z_far, p00, p11, p20, p21, p22, p32;
    float sun_dir_w[3] = { 0.24f, 0.64f, 0.73f }; /* unit vector TOWARD sun */
    float sun_col[3]   = { 1.0f, 0.95f, 0.85f };
    float amb_col[3]   = { 0.25f, 0.35f, 0.50f };
    float fog_scale = 0.0f, fog_bias = 0.0f, fog_ext_k = 0.0f;
    float sun_dir_v[3];
    float vp_uv_sx, vp_uv_sy, vp_uv_bx, vp_uv_by;
    int want_ao, want_cs, want_vol, want_dbg;
    gfx_shadow_info_t sh_info;
    lit_d3d_state_t st;
    LARGE_INTEGER t0, t1;
    int prof = 0, tb = 0;

    float clarity_f = lit_clampf(gfx_fog_get_clarity_factor(), 0.0f, 1.0f);
    g_lit.stat_clarity_f   = clarity_f;
    g_lit.stat_active_mode = (int32_t)mode;
    g_depth_ready_this_view = 0;

    if (!g_lit.live_enable)
        return;

    want_ao  = g_lit.ao_enable ? 1 : 0;
    want_cs  = g_lit.cs_enable ? 1 : 0;
    want_vol = g_lit.vol_enable ? 1 : 0;
    want_dbg = (g_lit.debug_view > 0 && g_lit.debug_view < LIT_DEBUG_COUNT) ? g_lit.debug_view : 0;

    if (!want_ao && !want_cs && !want_vol && !want_dbg)
        return;

    if (!g_va.d3d.dat_dx9dev_ptr || !g_va.gfx.dat_rt_chain_ptr || !g_va.fps.dat_view_ctx_ptr)
        return;

    ksg_dev = *(void **)(uintptr_t)g_va.d3d.dat_dx9dev_ptr;
    if (!sm5_is_valid_ptr(ksg_dev))
        return;

    /* Flush any pending engine primitive batch before touching raw D3D9 state */
    if (g_va.gfx.fn_flush_prim_batch && *(uint32_t *)((char *)ksg_dev + 0xC0) != 0u)
        ((pfn_lit_flush_batch_t)(uintptr_t)g_va.gfx.fn_flush_prim_batch)(ksg_dev);

    /* Mode B (MSAA): trigger fast Z-Replay into RT[5] INTZ right here so opaque depth is ready */
    if (mode == D3D_PIPE_MODE_MSAA)
        gfx_msaa_ensure_z_replayed();

    dev      = *(IDirect3DDevice9 **)((char *)ksg_dev + 0xF8);
    rt_chain = *(void ***)(uintptr_t)g_va.gfx.dat_rt_chain_ptr;
    if (!sm5_is_valid_ptr(dev) || !sm5_is_valid_ptr(rt_chain))
        return;
    rt5_wrap = rt_chain[5];
    if (!sm5_is_valid_ptr(rt5_wrap))
        return;
    intz_tex = *(IDirect3DBaseTexture9 **)((char *)rt5_wrap + 8);
    intz_w   = (int)*(uint16_t *)((char *)rt5_wrap + 0x20);
    intz_h   = (int)*(uint16_t *)((char *)rt5_wrap + 0x22);
    if (!sm5_is_valid_ptr(intz_tex) || intz_w < 64 || intz_h < 64)
        return;

    /* Read active camera matrices (including live DLSS Halton jitter when active) */
    vctx = *(char **)(uintptr_t)g_va.fps.dat_view_ctx_ptr;
    if (!sm5_is_valid_ptr(vctx))
        return;
    cam      = vctx + LIT_VIEW_CAM0_OFF + (unsigned)(view_idx & 1) * LIT_VIEW_CAM_STRIDE;
    cam_eye  = (const float *)(cam + LIT_CAM_EYE_OFF);
    cam_view = (const float *)(cam + LIT_CAM_VIEW_OFF);
    cam_proj = (const float *)(cam + LIT_CAM_PROJ_OFF);
    z_near   = *(const float *)(cam + LIT_CAM_NEAR_OFF);
    z_far    = *(const float *)(cam + LIT_CAM_FAR_OFF);

    p00 = cam_proj[0];  p11 = cam_proj[5];
    p20 = cam_proj[8];  p21 = cam_proj[9];
    p22 = cam_proj[10]; p32 = cam_proj[14];

    /* Must be valid RH perspective projection (proj[11] == -1.0) */
    if (!isfinite(p00) || !isfinite(p11) || !isfinite(p22) || !isfinite(p32) ||
        fabsf(p00) < 0.05f || fabsf(p11) < 0.05f || fabsf(cam_proj[11] + 1.0f) > 0.05f)
        return;
    if (!isfinite(z_near) || z_near < 1.0f)    z_near = 64.0f;
    if (!isfinite(z_far)  || z_far  <= z_near) z_far  = 150000.0f;

    /* Read live sun direction, color, ambient & atmospheric fog from CShaderStateManager */
    if (g_va.fps.dat_shmgr_ptr) {
        char *mgr = *(char **)(uintptr_t)g_va.fps.dat_shmgr_ptr;
        if (sm5_is_valid_ptr(mgr)) {
            char *ctx = *(char **)(mgr + 0x1C);
            if (sm5_is_valid_ptr(ctx)) {
                const float *p_dir = *(const float * const *)(ctx + 0x10);
                const float *p_amb = (const float *)(ctx + 0x20);
                if (sm5_is_valid_ptr(p_dir) && lit_finite3(p_dir)) {
                    float lx = -p_dir[0], ly = -p_dir[1], lz = -p_dir[2];
                    float ll = sqrtf(lx * lx + ly * ly + lz * lz);
                    if (ll > 1e-4f) {
                        sun_dir_w[0] = lx / ll;
                        sun_dir_w[1] = ly / ll;
                        sun_dir_w[2] = lz / ll;
                    }
                    if (lit_finite3(p_dir + 4)) {
                        sun_col[0] = lit_clampf(p_dir[4], 0.0f, 3.0f);
                        sun_col[1] = lit_clampf(p_dir[5], 0.0f, 3.0f);
                        sun_col[2] = lit_clampf(p_dir[6], 0.0f, 3.0f);
                    }
                }
                if (lit_finite3(p_amb)) {
                    amb_col[0] = lit_clampf(p_amb[0], 0.0f, 2.0f);
                    amb_col[1] = lit_clampf(p_amb[1], 0.0f, 2.0f);
                    amb_col[2] = lit_clampf(p_amb[2], 0.0f, 2.0f);
                }
                if (*(unsigned char *)(mgr + 0x80) != 0) {
                    int fog_en    = *(const int *)(ctx + 0x40);
                    float f_start = *(const float *)(ctx + 0x44);
                    float f_end   = *(const float *)(ctx + 0x48);
                    float cfog[4] = { 0, 0, 0, 1 };
                    if (isfinite(f_start) && isfinite(f_end)) {
                        if (gfx_fog_is_active())
                            gfx_fog_sync_lndb_range(&fog_en, &f_start, &f_end, cfog);
                        if (fog_en != 0 && f_end > f_start + 1.0f) {
                            const float *scat2 = (const float *)(mgr + 0x20E0);
                            float ext_avg = -1.5f;
                            if (fog_en == 4 && lit_finite3(scat2)) {
                                ext_avg = (scat2[0] + scat2[1] + scat2[2]) * (1.0f / 3.0f);
                                if (ext_avg > 0.0f) ext_avg = -ext_avg;
                            } else if (fog_en == 1) {
                                ext_avg = -1.2f;
                            }
                            fog_scale = 1.0f / (f_end - f_start);
                            fog_bias  = -f_start * fog_scale;
                            fog_ext_k = ext_avg * 1.442695f;
                        }
                    }
                }
            }
        }
    }

    g_lit.stat_sun_dir_y = sun_dir_w[1];
    g_lit.stat_amb_luma  = 0.2126f * amb_col[0] + 0.7152f * amb_col[1] + 0.0722f * amb_col[2];

    /* Transform unit L_to_sun_world -> RH view space (v_view = v_world * V_3x3) */
    {
        float vx = sun_dir_w[0] * cam_view[0] + sun_dir_w[1] * cam_view[4] + sun_dir_w[2] * cam_view[8];
        float vy = sun_dir_w[0] * cam_view[1] + sun_dir_w[1] * cam_view[5] + sun_dir_w[2] * cam_view[9];
        float vz = sun_dir_w[0] * cam_view[2] + sun_dir_w[1] * cam_view[6] + sun_dir_w[2] * cam_view[10];
        float vl = sqrtf(vx * vx + vy * vy + vz * vz);
        if (vl > 1e-4f) {
            sun_dir_v[0] = vx / vl;
            sun_dir_v[1] = vy / vl;
            sun_dir_v[2] = vz / vl;
        } else {
            sun_dir_v[0] = 0.0f; sun_dir_v[1] = 1.0f; sun_dir_v[2] = 0.0f;
        }
    }

    /* Check shadow map availability for Volumetric Sun Shafts */
    memset(&sh_info, 0, sizeof(sh_info));
    if (want_vol || want_dbg == 6) {
        if (!gfx_shadow_cascade_get_info(&sh_info))
            want_vol = 0;
    }
    g_lit.stat_vol_shadow_ok = sh_info.valid ? 1 : 0;

    o = d3d_hub_orig();
    if (!lit_ensure_device_objects(dev, o))
        return;

    QueryPerformanceCounter(&t0);
    lit_save_state(dev, o, &st);

    if (!st.rt0 || st.vp.Width < 64u || st.vp.Height < 64u) {
        lit_restore_state(dev, o, &st);
        return;
    }

    {
        int vp_x = (int)st.vp.X;
        int vp_y = (int)st.vp.Y;
        int vp_w = (int)st.vp.Width;
        int vp_h = (int)st.vp.Height;
        float temporal_phase;
        d3d_pfn_set_rs_t   fn_srs   = (o && o->SetRS)   ? o->SetRS   : (d3d_pfn_set_rs_t)dev->lpVtbl->SetRenderState;
        d3d_pfn_set_vs_t   fn_svs   = (o && o->SetVS)   ? o->SetVS   : (d3d_pfn_set_vs_t)dev->lpVtbl->SetVertexShader;
        d3d_pfn_set_ps_t   fn_sps   = (o && o->SetPS)   ? o->SetPS   : (d3d_pfn_set_ps_t)dev->lpVtbl->SetPixelShader;
        d3d_pfn_set_tex_t  fn_stex  = (o && o->SetTex)  ? o->SetTex  : (d3d_pfn_set_tex_t)dev->lpVtbl->SetTexture;
        d3d_pfn_set_pscf_t fn_spscf = (o && o->SetPSCF) ? o->SetPSCF : (d3d_pfn_set_pscf_t)dev->lpVtbl->SetPixelShaderConstantF;

        g_lit.stat_vp_w = vp_w;
        g_lit.stat_vp_h = vp_h;

        if (!lit_ensure_rts(dev, vp_w, vp_h)) {
            lit_restore_state(dev, o, &st);
            return;
        }

        /* Collect previous bank's GPU timestamps non-blocking (when ProfileGpu=1) */
        tb = g_ts_bank;
        if (g_lit.profile_gpu && lit_ts_bank_ready(tb)) {
            int pb = tb ^ 1;
            prof = 1;
            if (g_ts_valid[pb] && lit_ts_bank_ready(pb)) {
                BOOL disj = TRUE;
                UINT64 fq = 0ull, ts[6] = { 0 };
                if (g_ts_disj[pb]->lpVtbl->GetData(g_ts_disj[pb], &disj, sizeof(disj), 0u) == S_OK && !disj &&
                    g_ts_freq->lpVtbl->GetData(g_ts_freq, &fq, sizeof(fq), 0u) == S_OK && fq > 0ull &&
                    g_ts_q[pb][0]->lpVtbl->GetData(g_ts_q[pb][0], &ts[0], sizeof(ts[0]), 0u) == S_OK &&
                    g_ts_q[pb][1]->lpVtbl->GetData(g_ts_q[pb][1], &ts[1], sizeof(ts[1]), 0u) == S_OK &&
                    g_ts_q[pb][2]->lpVtbl->GetData(g_ts_q[pb][2], &ts[2], sizeof(ts[2]), 0u) == S_OK &&
                    g_ts_q[pb][3]->lpVtbl->GetData(g_ts_q[pb][3], &ts[3], sizeof(ts[3]), 0u) == S_OK &&
                    g_ts_q[pb][4]->lpVtbl->GetData(g_ts_q[pb][4], &ts[4], sizeof(ts[4]), 0u) == S_OK &&
                    g_ts_q[pb][5]->lpVtbl->GetData(g_ts_q[pb][5], &ts[5], sizeof(ts[5]), 0u) == S_OK) {
                    double to_us = 1e6 / (double)fq;
                    g_lit.stat_gpu_depth_us   = (ts[1] >= ts[0]) ? (uint32_t)((double)(ts[1] - ts[0]) * to_us) : 0u;
                    g_lit.stat_gpu_gtao_cs_us = (ts[2] >= ts[1]) ? (uint32_t)((double)(ts[2] - ts[1]) * to_us) : 0u;
                    g_lit.stat_gpu_blur_us    = (ts[3] >= ts[2]) ? (uint32_t)((double)(ts[3] - ts[2]) * to_us) : 0u;
                    g_lit.stat_gpu_vol_us     = (ts[4] >= ts[3]) ? (uint32_t)((double)(ts[4] - ts[3]) * to_us) : 0u;
                    g_lit.stat_gpu_comp_us    = (ts[5] >= ts[4]) ? (uint32_t)((double)(ts[5] - ts[4]) * to_us) : 0u;
                    g_lit.stat_gpu_total_us   = (ts[5] >= ts[0]) ? (uint32_t)((double)(ts[5] - ts[0]) * to_us) : 0u;
                    g_ts_valid[pb] = 0;
                }
            }
            g_ts_disj[tb]->lpVtbl->Issue(g_ts_disj[tb], D3DISSUE_BEGIN);
            g_ts_freq->lpVtbl->Issue(g_ts_freq, D3DISSUE_END);
            g_ts_q[tb][0]->lpVtbl->Issue(g_ts_q[tb][0], D3DISSUE_END);
        }

        /* Temporal IGN phase: ONLY animate when DLSS is active (0 in Native/MSAA = zero shimmer) */
        g_lit_frame_counter++;
        temporal_phase = (g_lit.temporal_jitter && mode == D3D_PIPE_MODE_DLSS)
                         ? (float)(g_lit_frame_counter & 63u)
                         : 0.0f;

        vp_uv_sx = (float)vp_w / (float)intz_w;
        vp_uv_sy = (float)vp_h / (float)intz_h;
        vp_uv_bx = (float)vp_x / (float)intz_w;
        vp_uv_by = (float)vp_y / (float)intz_h;

        /* Unbind DS so sampling RT[5] INTZ is hazard-free in D3D9 */
        if (o && o->SetDS) o->SetDS(dev, NULL);
        else dev->lpVtbl->SetDepthStencilSurface(dev, NULL);

        /* Common fullscreen pipeline state */
        fn_srs(dev, D3DRS_ZENABLE,              0u);
        fn_srs(dev, D3DRS_ZWRITEENABLE,         0u);
        fn_srs(dev, D3DRS_ALPHATESTENABLE,      0u);
        fn_srs(dev, D3DRS_CULLMODE,             D3DCULL_NONE);
        fn_srs(dev, D3DRS_ALPHABLENDENABLE,     0u);
        fn_srs(dev, D3DRS_STENCILENABLE,        0u);
        fn_srs(dev, D3DRS_COLORWRITEENABLE,     0xFu);
        fn_srs(dev, D3DRS_SCISSORTESTENABLE,    0u);
        fn_srs(dev, D3DRS_SRGBWRITEENABLE,      0u);
        fn_srs(dev, D3DRS_MULTISAMPLEANTIALIAS, 0u);

        if (o && o->SetVDecl) o->SetVDecl(dev, g_lit_vdecl);
        else dev->lpVtbl->SetVertexDeclaration(dev, g_lit_vdecl);
        if (o && o->SetStream) o->SetStream(dev, 0u, g_lit_vb, 0u, (UINT)sizeof(lit_fs_vtx_t));
        else dev->lpVtbl->SetStreamSource(dev, 0u, g_lit_vb, 0u, (UINT)sizeof(lit_fs_vtx_t));
        fn_svs(dev, g_lit_vs_fs);

        /* ---- Pass 1: Linearize INTZ -> Half-Res R32F + Mip 1 (1/4) + Mip 2 (1/8) ---- */
        {
            float c[12];
            c[0] = -p32;  c[1] = -p22;  c[2] = z_near; c[3] = z_far;
            c[4] = 1.0f / (float)intz_w;
            c[5] = 1.0f / (float)intz_h;
            c[6] = vp_uv_bx + 0.5f / (float)intz_w;
            c[7] = vp_uv_by + 0.5f / (float)intz_h;
            c[8] = vp_uv_bx + vp_uv_sx - 0.5f / (float)intz_w;
            c[9] = vp_uv_by + vp_uv_sy - 0.5f / (float)intz_h;
            c[10] = 0.0f; c[11] = 0.0f;

            fn_sps(dev, g_lit_ps_depth);
            fn_spscf(dev, 0u, c, 3u);
            fn_stex(dev, 0u, intz_tex);
            lit_set_sampler(dev, o, 0u, D3DTEXF_POINT, D3DTADDRESS_CLAMP, 0u);
            lit_draw_fs(dev, o, g_depth_surf[0], 0, 0, g_half_w, g_half_h,
                        vp_uv_sx, vp_uv_sy, vp_uv_bx, vp_uv_by);
            g_depth_ready_this_view = 1;

            /* Mip 1: half -> qtr (reused by both GTAO and Volumetrics) */
            fn_sps(dev, g_lit_ps_dmip);
            c[0] = 1.0f / (float)g_half_w; c[1] = 1.0f / (float)g_half_h; c[2] = 0.0f; c[3] = 0.0f;
            fn_spscf(dev, 0u, c, 1u);
            fn_stex(dev, 0u, (IDirect3DBaseTexture9 *)g_depth_tex[0]);
            lit_draw_fs(dev, o, g_depth_surf[1], 0, 0, g_qtr_w, g_qtr_h, 1.0f, 1.0f, 0.0f, 0.0f);

            /* Mip 2: qtr -> oct (only needed if GTAO or debug active) */
            if (want_ao || want_dbg) {
                c[0] = 1.0f / (float)g_qtr_w; c[1] = 1.0f / (float)g_qtr_h;
                fn_spscf(dev, 0u, c, 1u);
                fn_stex(dev, 0u, (IDirect3DBaseTexture9 *)g_depth_tex[1]);
                lit_draw_fs(dev, o, g_depth_surf[2], 0, 0, g_oct_w, g_oct_h, 1.0f, 1.0f, 0.0f, 0.0f);
            }
        }
        if (prof) g_ts_q[tb][1]->lpVtbl->Issue(g_ts_q[tb][1], D3DISSUE_END);

        /* ---- Pass 2: Combined Half-Res GTAO + Contact Shadows ---- */
        if (want_ao || want_cs || (want_dbg >= 1 && want_dbg <= 4)) {
            float c[32];
            /* c0: proj_info = (2/p00, -2/p11, (-1 + p20)/p00, (1 + p21)/p11) */
            c[0]  =  2.0f / p00;
            c[1]  = -2.0f / p11;
            c[2]  = (-1.0f + p20) / p00;
            c[3]  = ( 1.0f + p21) / p11;
            /* c1: inv_proj_uv = (0.5*p00, -0.5*p11, 0.5 - 0.5*p20, 0.5 + 0.5*p21) */
            c[4]  =  0.5f * p00;
            c[5]  = -0.5f * p11;
            c[6]  =  0.5f - 0.5f * p20;
            c[7]  =  0.5f + 0.5f * p21;
            /* c2: half_dims */
            c[8]  = 1.0f / (float)g_half_w;
            c[9]  = 1.0f / (float)g_half_h;
            c[10] = (float)g_half_w;
            c[11] = (float)g_half_h;
            /* c3: ao_params */
            c[12] = lit_clampf(g_lit.ao_radius_world,   20.0f, 800.0f);
            c[13] = lit_clampf(g_lit.ao_max_px,         8.0f,  128.0f);
            c[14] = lit_clampf(g_lit.ao_falloff,        0.05f, 0.90f);
            c[15] = lit_clampf(g_lit.ao_thickness_bias, 0.0f,  10.0f);
            /* c4: ao_misc */
            c[16] = 0.5f * fabsf(p11) * (float)g_half_h;
            c[17] = z_far;
            c[18] = temporal_phase;
            c[19] = (want_ao || want_dbg == 1 || want_dbg == 3) ? 1.0f : 0.0f;
            /* c5: sun_view */
            c[20] = sun_dir_v[0];
            c[21] = sun_dir_v[1];
            c[22] = sun_dir_v[2];
            c[23] = (want_cs || want_dbg == 2 || want_dbg == 3) ? 1.0f : 0.0f;
            /* c6: cs_params */
            c[24] = lit_clampf(g_lit.cs_world_len,   15.0f,  400.0f);
            c[25] = lit_clampf(g_lit.cs_thickness,   8.0f,   200.0f);
            c[26] = lit_clampf(g_lit.cs_normal_bias, 0.2f,   20.0f);
            c[27] = lit_clampf(g_lit.cs_fade_start,  200.0f, 30000.0f);
            /* c7: cs_params2 */
            c[28] = lit_clampf(g_lit.cs_fade_end,    c[27] + 100.0f, 50000.0f);
            c[29] = lit_clampf(g_lit.ao_fade_end,    500.0f, 60000.0f);
            c[30] = 0.0f;
            c[31] = 0.0f;

            fn_sps(dev, g_lit_ps_gtao);
            fn_spscf(dev, 0u, c, 8u);
            fn_stex(dev, 0u, (IDirect3DBaseTexture9 *)g_depth_tex[0]);
            fn_stex(dev, 1u, (IDirect3DBaseTexture9 *)g_depth_tex[1]);
            fn_stex(dev, 2u, (IDirect3DBaseTexture9 *)g_depth_tex[2]);
            lit_set_sampler(dev, o, 0u, D3DTEXF_POINT, D3DTADDRESS_CLAMP, 0u);
            lit_set_sampler(dev, o, 1u, D3DTEXF_POINT, D3DTADDRESS_CLAMP, 0u);
            lit_set_sampler(dev, o, 2u, D3DTEXF_POINT, D3DTADDRESS_CLAMP, 0u);
            lit_draw_fs(dev, o, g_aocs_surf[0], 0, 0, g_half_w, g_half_h, 1.0f, 1.0f, 0.0f, 0.0f);
        }
        if (prof) g_ts_q[tb][2]->lpVtbl->Issue(g_ts_q[tb][2], D3DISSUE_END);

        /* ---- Pass 3 & 4: Separable Depth-Aware Bilateral Blur (H -> V) ---- */
        if (want_ao || want_cs || (want_dbg >= 1 && want_dbg <= 3)) {
            float bc[4];
            float sharp = lit_clampf(g_lit.bilateral_sharpness, 0.005f, 0.5f);

            fn_sps(dev, g_lit_ps_bilat);
            fn_stex(dev, 1u, (IDirect3DBaseTexture9 *)g_depth_tex[0]);
            lit_set_sampler(dev, o, 0u, D3DTEXF_POINT, D3DTADDRESS_CLAMP, 0u);
            lit_set_sampler(dev, o, 1u, D3DTEXF_POINT, D3DTADDRESS_CLAMP, 0u);

            /* Horizontal: aocs[0] -> aocs[1] */
            bc[0] = 1.0f / (float)g_half_w; bc[1] = 0.0f; bc[2] = sharp; bc[3] = 0.0f;
            fn_spscf(dev, 0u, bc, 1u);
            fn_stex(dev, 0u, (IDirect3DBaseTexture9 *)g_aocs_tex[0]);
            lit_draw_fs(dev, o, g_aocs_surf[1], 0, 0, g_half_w, g_half_h, 1.0f, 1.0f, 0.0f, 0.0f);

            /* Vertical: aocs[1] -> aocs[0] */
            bc[0] = 0.0f; bc[1] = 1.0f / (float)g_half_h;
            fn_spscf(dev, 0u, bc, 1u);
            fn_stex(dev, 0u, (IDirect3DBaseTexture9 *)g_aocs_tex[1]);
            lit_draw_fs(dev, o, g_aocs_surf[0], 0, 0, g_half_w, g_half_h, 1.0f, 1.0f, 0.0f, 0.0f);
        }
        if (prof) g_ts_q[tb][3]->lpVtbl->Issue(g_ts_q[tb][3], D3DISSUE_END);

        /* ---- Pass 5 & 5b: 1/4-Res Shadow Volumetric God Rays + Bilateral Blur ---- */
        if ((want_vol || want_dbg == 6) && sh_info.valid) {
            float vc[64];
            /* c0: proj_info */
            vc[0]  =  2.0f / p00;
            vc[1]  = -2.0f / p11;
            vc[2]  = (-1.0f + p20) / p00;
            vc[3]  = ( 1.0f + p21) / p11;
            /* c1..c3: inv_view 3x3 columns = world-space Right, Up, Back axes */
            vc[4]  = cam_view[0]; vc[5]  = cam_view[4]; vc[6]  = cam_view[8];  vc[7]  = 0.0f;
            vc[8]  = cam_view[1]; vc[9]  = cam_view[5]; vc[10] = cam_view[9];  vc[11] = 0.0f;
            vc[12] = cam_view[2]; vc[13] = cam_view[6]; vc[14] = cam_view[10]; vc[15] = 0.0f;
            /* c4: cam_eye_w + temporal_phase */
            vc[16] = cam_eye[0]; vc[17] = cam_eye[1]; vc[18] = cam_eye[2]; vc[19] = temporal_phase;
            /* c5: sun_dir_w + HG anisotropy g */
            vc[20] = sun_dir_w[0]; vc[21] = sun_dir_w[1]; vc[22] = sun_dir_w[2];
            vc[23] = lit_clampf(g_lit.vol_hg_g, 0.0f, 0.92f);
            /* c6: warm sun + sky scatter color & max distance */
            vc[24] = 0.72f * sun_col[0] + 0.28f * amb_col[0];
            vc[25] = 0.72f * sun_col[1] + 0.28f * amb_col[1];
            vc[26] = 0.72f * sun_col[2] + 0.28f * amb_col[2];
            vc[27] = lit_clampf(g_lit.vol_max_dist, 1000.0f, 40000.0f);
            /* c7: height_base, height_falloff, shadow_bias, far_only */
            vc[28] = cam_eye[1] - 400.0f;
            vc[29] = lit_clampf(g_lit.vol_height_falloff, 0.0f, 0.01f);
            vc[30] = lit_clampf(g_lit.vol_shadow_bias,    0.0f, 0.01f);
            vc[31] = g_lit.vol_far_only ? 1.0f : 0.0f;
            /* c8..c11: M_near_uv rows; c12..c15: M_far_uv rows */
            memcpy(&vc[32], sh_info.m_near_uv, 64);
            memcpy(&vc[48], sh_info.m_far_uv,  64);

            fn_sps(dev, g_lit_ps_vol);
            fn_spscf(dev, 0u, vc, 16u);
            fn_stex(dev, 0u, (IDirect3DBaseTexture9 *)g_depth_tex[1]);
            fn_stex(dev, 1u, (IDirect3DBaseTexture9 *)sh_info.near_raw_tex);
            fn_stex(dev, 2u, (IDirect3DBaseTexture9 *)sh_info.far_raw_tex);
            lit_set_sampler(dev, o, 0u, D3DTEXF_POINT, D3DTADDRESS_CLAMP, 0u);
            lit_set_sampler(dev, o, 1u, D3DTEXF_POINT, D3DTADDRESS_BORDER, 0xFFFFFFFFu);
            lit_set_sampler(dev, o, 2u, D3DTEXF_POINT, D3DTADDRESS_BORDER, 0xFFFFFFFFu);
            lit_draw_fs(dev, o, g_vol_surf[0], 0, 0, g_qtr_w, g_qtr_h, 1.0f, 1.0f, 0.0f, 0.0f);

            /* 1/4-res depth-aware bilateral blur (H -> V) to remove IGN march noise */
            {
                float vbc[4];
                fn_sps(dev, g_lit_ps_volb);
                fn_stex(dev, 1u, (IDirect3DBaseTexture9 *)g_depth_tex[1]);
                lit_set_sampler(dev, o, 0u, D3DTEXF_POINT, D3DTADDRESS_CLAMP, 0u);
                lit_set_sampler(dev, o, 1u, D3DTEXF_POINT, D3DTADDRESS_CLAMP, 0u);

                vbc[0] = 1.0f / (float)g_qtr_w; vbc[1] = 0.0f; vbc[2] = 0.08f; vbc[3] = 0.0f;
                fn_spscf(dev, 0u, vbc, 1u);
                fn_stex(dev, 0u, (IDirect3DBaseTexture9 *)g_vol_tex[0]);
                lit_draw_fs(dev, o, g_vol_surf[1], 0, 0, g_qtr_w, g_qtr_h, 1.0f, 1.0f, 0.0f, 0.0f);

                vbc[0] = 0.0f; vbc[1] = 1.0f / (float)g_qtr_h;
                fn_spscf(dev, 0u, vbc, 1u);
                fn_stex(dev, 0u, (IDirect3DBaseTexture9 *)g_vol_tex[1]);
                lit_draw_fs(dev, o, g_vol_surf[0], 0, 0, g_qtr_w, g_qtr_h, 1.0f, 1.0f, 0.0f, 0.0f);
            }
        }
        if (prof) g_ts_q[tb][4]->lpVtbl->Issue(g_ts_q[tb][4], D3DISSUE_END);

        /* ---- Pass 6: Fused Full-Res Upsample + In-Place Composite onto Active Color RT ----
         * Blend: SRCBLEND = ONE, DESTBLEND = SRCALPHA, COLORWRITEENABLE = RGB (0x7)
         *   => RT.rgb = (vol_rgb + sky_bounce_rgb) + RT.rgb * (ao * cs) */
        {
            float cc[32];
            float ao_str       = want_ao ? lit_clampf(g_lit.ao_strength, 0.0f, 1.5f) : 0.0f;
            float cs_str       = want_cs ? lit_clampf(g_lit.cs_strength, 0.0f, 1.5f) : 0.0f;
            float base_floor   = lit_clampf(g_lit.ao_min_floor, 0.05f, 1.0f);
            float floor_cap    = (base_floor > 0.75f) ? base_floor : 0.75f;
            float ao_floor_eff = lit_clampf(
                base_floor + lit_clampf(g_lit.ao_fog_floor_boost, 0.0f, 0.35f) * clarity_f,
                0.05f, floor_cap);
            float base_bounce  = lit_clampf(g_lit.ao_sky_bounce, 0.0f, 0.5f);
            float b_str_eff    = lit_clampf(
                base_bounce + lit_clampf(g_lit.ao_fog_bounce_boost, 0.0f, 0.25f) * clarity_f,
                0.0f, 0.5f);
            int   vol_ready    = ((want_vol || want_dbg == 6) && sh_info.valid);
            float b_str        = want_ao ? b_str_eff : 0.0f;
            float v_str        = vol_ready ? lit_clampf(g_lit.vol_strength, 0.0f, 2.0f) : 0.0f;
            float ao_fs        = lit_clampf(g_lit.ao_fade_start, 200.0f, 40000.0f);
            float ao_fe        = lit_clampf(g_lit.ao_fade_end,   ao_fs + 100.0f, 60000.0f);
            float cs_fs        = lit_clampf(g_lit.cs_fade_start, 200.0f, 30000.0f);
            float cs_fe        = lit_clampf(g_lit.cs_fade_end,   cs_fs + 100.0f, 50000.0f);

            g_lit.stat_eff_ao_floor  = ao_floor_eff;
            g_lit.stat_eff_ao_bounce = b_str;

            /* c0: depth_lin */
            cc[0]  = -p32; cc[1] = -p22; cc[2] = z_near; cc[3] = z_far;
            /* c1: half_dims */
            cc[4]  = 1.0f / (float)g_half_w; cc[5] = 1.0f / (float)g_half_h;
            cc[6]  = (float)g_half_w;        cc[7] = (float)g_half_h;
            /* c2: ao_comp */
            cc[8]  = ao_str;
            cc[9]  = lit_clampf(g_lit.ao_power, 0.25f, 4.0f);
            cc[10] = ao_floor_eff;
            cc[11] = ao_fs;
            /* c3: cs_comp */
            cc[12] = cs_str;
            cc[13] = cs_fs;
            cc[14] = cs_fe;
            cc[15] = ao_fe;
            /* c4: bounce_vol */
            cc[16] = amb_col[0] * b_str;
            cc[17] = amb_col[1] * b_str;
            cc[18] = amb_col[2] * b_str;
            cc[19] = v_str;
            /* c5: fog_atten */
            cc[20] = fog_scale;
            cc[21] = fog_bias;
            cc[22] = fog_ext_k;
            cc[23] = lit_clampf(g_lit.vol_max_clamp, 0.05f, 2.0f);
            /* c6: uv_map into RT[5] INTZ */
            cc[24] = vp_uv_sx;
            cc[25] = vp_uv_sy;
            cc[26] = vp_uv_bx;
            cc[27] = vp_uv_by;
            /* c7: debug mode */
            cc[28] = (float)want_dbg;
            cc[29] = 0.0f; cc[30] = 0.0f; cc[31] = 0.0f;

            fn_stex(dev, 0u, (IDirect3DBaseTexture9 *)g_aocs_tex[0]);
            fn_stex(dev, 1u, (IDirect3DBaseTexture9 *)g_depth_tex[0]);
            fn_stex(dev, 2u, intz_tex);
            fn_stex(dev, 3u, (IDirect3DBaseTexture9 *)(vol_ready ? g_vol_tex[0] : g_lit_black_tex));

            lit_set_sampler(dev, o, 0u, D3DTEXF_POINT,  D3DTADDRESS_CLAMP, 0u);
            lit_set_sampler(dev, o, 1u, D3DTEXF_POINT,  D3DTADDRESS_CLAMP, 0u);
            lit_set_sampler(dev, o, 2u, D3DTEXF_POINT,  D3DTADDRESS_CLAMP, 0u);
            lit_set_sampler(dev, o, 3u, D3DTEXF_LINEAR, D3DTADDRESS_CLAMP, 0u);

            if (want_dbg == 0) {
                fn_sps(dev, g_lit_ps_comp);
                fn_spscf(dev, 0u, cc, 7u);
                fn_srs(dev, D3DRS_ALPHABLENDENABLE, 1u);
                fn_srs(dev, D3DRS_BLENDOP,          D3DBLENDOP_ADD);
                fn_srs(dev, D3DRS_SRCBLEND,         D3DBLEND_ONE);
                fn_srs(dev, D3DRS_DESTBLEND,        D3DBLEND_SRCALPHA);
                fn_srs(dev, D3DRS_COLORWRITEENABLE, 0x7u); /* preserve destination alpha */
            } else {
                fn_sps(dev, g_lit_ps_debug);
                fn_spscf(dev, 0u, cc, 8u);
                fn_srs(dev, D3DRS_ALPHABLENDENABLE, 0u);
                fn_srs(dev, D3DRS_COLORWRITEENABLE, 0xFu);
            }

            lit_draw_fs(dev, o, st.rt0, vp_x, vp_y, vp_w, vp_h, 1.0f, 1.0f, 0.0f, 0.0f);
        }

        if (prof) {
            g_ts_q[tb][5]->lpVtbl->Issue(g_ts_q[tb][5], D3DISSUE_END);
            g_ts_disj[tb]->lpVtbl->Issue(g_ts_disj[tb], D3DISSUE_END);
            g_ts_valid[tb] = 1;
            g_ts_bank ^= 1;
        }
    }

    lit_restore_state(dev, o, &st);

    QueryPerformanceCounter(&t1);
    g_lit.stat_frames++;
    if (g_lit_qpc_freq.QuadPart > 0)
        g_lit.stat_cpu_us = (uint32_t)(((t1.QuadPart - t0.QuadPart) * 1000000LL) / g_lit_qpc_freq.QuadPart);
}

/* ---- Hub Lifecycle Callbacks ---- */
static void lit_on_device_created(void *ksg_dev, void *rawdev)
{
    (void)ksg_dev;
    if (g_lit_dev && g_lit_dev != (IDirect3DDevice9 *)rawdev) {
        lit_release_all("on-device-created", 1);
        g_caps_probed = 0;
    }
}

static void lit_on_pre_reset(void *ksg_dev, int b_full)
{
    (void)ksg_dev;
    lit_release_all(b_full ? "pre-reset-full" : "pre-reset", b_full ? 1 : 0);
}

static void lit_on_rt_chain_release(void *rt_chain)
{
    (void)rt_chain;
    lit_release_all("rt-chain-release", 0);
}

/* ---- Parameter Registry ---- */
static const sm5_param_t k_lit_params[] = {
    { "Lighting", "Enable", "SM5GFX_P2", "Enable Screen-Space Lighting",
      "Master boot switch for opaque-isolated GTAO, Contact Shadows, and Volumetrics",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_lit.boot_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Lighting", "LiveEnable", "SM5GFX_P2_LIVE", "Lighting Live Toggle",
      "Toggle GTAO / Contact Shadows / Volumetrics on/off at runtime",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_lit.live_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Lighting.Enable", NULL, NULL },
    { "Lighting", "AoEnable", "SM5GFX_P2_AO", "Enable GTAO",
      "Enable half-resolution Ground-Truth Ambient Occlusion",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_lit.ao_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Lighting.Enable", NULL, NULL },
    { "Lighting", "CsEnable", "SM5GFX_P2_CS", "Enable Contact Shadows",
      "Enable screen-space raymarched sun contact shadows",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_lit.cs_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Lighting.Enable", NULL, NULL },
    { "Lighting", "VolEnable", "SM5GFX_P2_VOL", "Enable Volumetric Sun Shafts",
      "Enable 1/4-resolution shadow-map volumetric god rays",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_lit.vol_enable, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Lighting.Enable", NULL, NULL },
    { "Lighting", "DebugView", NULL, "Debug Visualization",
      "Visualize intermediate buffers (final / ao / cs / aocs / normal / depth / vol)",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.debug_view, 0,
      0.0, 0.0, 6.0, 1.0, NULL, k_debug_view_names, LIT_DEBUG_COUNT, "Lighting.Enable", NULL, NULL },
    { "Lighting", "ProfileGpu", "SM5GFX_P2_PROFILE", "GPU Timestamp Profiler",
      "Enable D3D9 GPU timestamp queries for GTAO/CS/Vol passes (debug)",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.profile_gpu, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Lighting.Enable", NULL, NULL },

    /* GTAO */
    { "Lighting", "AoStrength", "SM5GFX_P2_AO_STR", "GTAO Strength",
      "Master GTAO occlusion intensity",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_lit.ao_strength, 0,
      0.65, 0.00, 1.50, 0.05, NULL, NULL, 0, "Lighting.AoEnable", NULL, NULL },
    { "Lighting", "AoPower", "SM5GFX_P2_AO_POW", "GTAO Contrast Power",
      "Exponent applied to GTAO visibility curve",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.ao_power, 0,
      1.18, 0.25, 4.00, 0.05, NULL, NULL, 0, "Lighting.AoEnable", NULL, NULL },
    { "Lighting", "AoRadius", "SM5GFX_P2_AO_RAD", "GTAO World Radius",
      "GTAO sampling radius in world units (~100u = 1m)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_lit.ao_radius_world, 0,
      125.0, 20.0, 800.0, 5.0, NULL, NULL, 0, "Lighting.AoEnable", NULL, NULL },
    { "Lighting", "AoMaxPx", NULL, "GTAO Max Screen Radius",
      "Maximum half-resolution pixel radius clamp for GTAO",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.ao_max_px, 0,
      42.0, 8.0, 128.0, 2.0, NULL, NULL, 0, "Lighting.AoEnable", NULL, NULL },
    { "Lighting", "AoFalloff", NULL, "GTAO Falloff Start",
      "Distance falloff start ratio (0.05..0.90)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.ao_falloff, 0,
      0.45, 0.05, 0.90, 0.05, NULL, NULL, 0, "Lighting.AoEnable", NULL, NULL },
    { "Lighting", "AoThicknessBias", NULL, "GTAO Thickness Bias",
      "Thin-object rejection slope to prevent dark halos",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.ao_thickness_bias, 0,
      2.20, 0.00, 10.00, 0.10, NULL, NULL, 0, "Lighting.AoEnable", NULL, NULL },
    { "Lighting", "AoMinFloor", "SM5GFX_P2_AO_FLOOR", "GTAO Minimum Floor",
      "Minimum visibility floor preventing crushed black crevices",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_lit.ao_min_floor, 0,
      0.42, 0.05, 1.00, 0.02, NULL, NULL, 0, "Lighting.AoEnable", NULL, NULL },
    { "Lighting", "AoFadeStart", "SM5GFX_P2_AO_FSTART", "GTAO Fade Start",
      "World distance where GTAO begins fading out",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.ao_fade_start, 0,
      3800.0, 200.0, 40000.0, 200.0, NULL, NULL, 0, "Lighting.AoEnable", NULL, NULL },
    { "Lighting", "AoFadeEnd", "SM5GFX_P2_AO_FEND", "GTAO Fade End",
      "World distance where GTAO reaches zero",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.ao_fade_end, 0,
      7800.0, 500.0, 60000.0, 200.0, NULL, NULL, 0, "Lighting.AoEnable", NULL, NULL },
    { "Lighting", "AoSkyBounce", "SM5GFX_P2_AO_BOUNCE", "GTAO Sky Bounce",
      "Ambient sky bounce fill added inside occluded crevices",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_lit.ao_sky_bounce, 0,
      0.11, 0.00, 0.50, 0.01, NULL, NULL, 0, "Lighting.AoEnable", NULL, NULL },
    { "Lighting", "AoFogFloorBoost", "SM5GFX_P2_AO_FOG_FLOOR", "Clarity AO Floor Boost",
      "Extra AO visibility floor scaled by active atmospheric clarity factor",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.ao_fog_floor_boost, 0,
      0.06, 0.00, 0.35, 0.01, NULL, NULL, 0, "Lighting.AoEnable", NULL, NULL },
    { "Lighting", "AoFogBounceBoost", "SM5GFX_P2_AO_FOG_BOUNCE", "Clarity AO Bounce Boost",
      "Extra ambient sky bounce scaled by active atmospheric clarity factor",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.ao_fog_bounce_boost, 0,
      0.04, 0.00, 0.25, 0.01, NULL, NULL, 0, "Lighting.AoEnable", NULL, NULL },
    { "Lighting", "BilateralSharpness", NULL, "Bilateral Edge Sharpness",
      "Depth-edge rejection threshold for H+V bilateral blur",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.bilateral_sharpness, 0,
      0.055, 0.005, 0.500, 0.005, NULL, NULL, 0, "Lighting.AoEnable", NULL, NULL },
    { "Lighting", "TemporalJitter", NULL, "DLSS Temporal IGN Jitter",
      "Animate IGN sample rotation when DLSS is active (static in Native/MSAA)",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.temporal_jitter, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Lighting.Enable", NULL, NULL },

    /* Contact Shadows */
    { "Lighting", "CsStrength", "SM5GFX_P2_CS_STR", "Contact Shadow Strength",
      "Screen-space contact shadow darkening intensity",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_lit.cs_strength, 0,
      0.20, 0.00, 1.50, 0.05, NULL, NULL, 0, "Lighting.CsEnable", NULL, NULL },
    { "Lighting", "CsWorldLen", "SM5GFX_P2_CS_LEN", "Contact Shadow Ray Length",
      "World-space raymarch length toward the sun",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_lit.cs_world_len, 0,
      85.0, 15.0, 400.0, 5.0, NULL, NULL, 0, "Lighting.CsEnable", NULL, NULL },
    { "Lighting", "CsThickness", NULL, "Contact Shadow Thickness",
      "Maximum surface thickness for ray hit acceptance (world units)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.cs_thickness, 0,
      42.0, 8.0, 200.0, 2.0, NULL, NULL, 0, "Lighting.CsEnable", NULL, NULL },
    { "Lighting", "CsNormalBias", NULL, "Contact Shadow Normal Bias",
      "Surface normal offset bias preventing self-shadowing",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.cs_normal_bias, 0,
      2.80, 0.20, 20.00, 0.20, NULL, NULL, 0, "Lighting.CsEnable", NULL, NULL },
    { "Lighting", "CsFadeStart", NULL, "Contact Shadow Fade Start",
      "World distance where contact shadows begin fading",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.cs_fade_start, 0,
      2400.0, 200.0, 30000.0, 200.0, NULL, NULL, 0, "Lighting.CsEnable", NULL, NULL },
    { "Lighting", "CsFadeEnd", NULL, "Contact Shadow Fade End",
      "World distance where contact shadows reach zero",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.cs_fade_end, 0,
      4800.0, 500.0, 50000.0, 200.0, NULL, NULL, 0, "Lighting.CsEnable", NULL, NULL },

    /* Volumetrics */
    { "Lighting", "VolStrength", "SM5GFX_P2_VOL_STR", "Volumetric Strength",
      "Volumetric sun shaft scattering intensity",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_lit.vol_strength, 0,
      0.22, 0.00, 2.00, 0.02, NULL, NULL, 0, "Lighting.VolEnable", NULL, NULL },
    { "Lighting", "VolMaxDist", "SM5GFX_P2_VOL_DIST", "Volumetric Max Distance",
      "Maximum raymarch distance in world units",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.vol_max_dist, 0,
      11000.0, 1000.0, 40000.0, 500.0, NULL, NULL, 0, "Lighting.VolEnable", NULL, NULL },
    { "Lighting", "VolHgG", "SM5GFX_P2_VOL_G", "Volumetric Anisotropy (HG g)",
      "Henyey-Greenstein forward scattering phase factor (0..0.92)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.vol_hg_g, 0,
      0.72, 0.00, 0.92, 0.02, NULL, NULL, 0, "Lighting.VolEnable", NULL, NULL },
    { "Lighting", "VolHeightFalloff", NULL, "Volumetric Height Falloff",
      "Altitude density decay rate",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.vol_height_falloff, 0,
      0.00035, 0.00000, 0.01000, 0.00005, NULL, NULL, 0, "Lighting.VolEnable", NULL, NULL },
    { "Lighting", "VolShadowBias", NULL, "Volumetric Shadow Bias",
      "Depth comparison bias for volumetric shadow map lookups",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.vol_shadow_bias, 0,
      0.00080, 0.00000, 0.01000, 0.00010, NULL, NULL, 0, "Lighting.VolEnable", NULL, NULL },
    { "Lighting", "VolMaxClamp", NULL, "Volumetric Peak Clamp",
      "Maximum additive volumetric RGB contribution",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.vol_max_clamp, 0,
      0.35, 0.05, 2.00, 0.05, NULL, NULL, 0, "Lighting.VolEnable", NULL, NULL },
    { "Lighting", "VolFarOnly", NULL, "Volumetric Far Cascade Only",
      "0 = Near+Far hybrid cascade, 1 = Far cascade only",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_lit.vol_far_only, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Lighting.VolEnable", NULL, NULL },
};

void gfx_lighting_register_params(void)
{
    sm5_param_register_list(k_lit_params, SM5_ARRAY_LEN(k_lit_params));
}

void gfx_lighting_request_deps(void)
{
    if (g_lit.boot_enable)
        gfx_depth_request_intz("lighting_gtao");
}

int gfx_lighting_install(void)
{
    d3d_hub_lifecycle_t lc;

    if (g_lit_booted)
        return 1;

    if (!g_lit.boot_enable) {
        g_lit.live_enable = 0;
        SM5_LOGI("lighting", "disabled (Lighting.Enable=0)");
        return 0;
    }

    if (!d3d_hub_is_active() || !d3d_scene_pipe_is_active()) {
        SM5_LOGI("lighting", "skipped (requires d3d_hub + d3d_scene_pipe)");
        return 0;
    }

    if (!g_va.d3d.dat_dx9dev_ptr || !g_va.gfx.dat_rt_chain_ptr || !g_va.fps.dat_view_ctx_ptr) {
        SM5_LOGI("lighting", "skipped (required game VAs unavailable)");
        return 0;
    }

    QueryPerformanceFrequency(&g_lit_qpc_freq);

    memset(&lc, 0, sizeof(lc));
    lc.name                = "lighting_gtao";
    lc.on_device_created   = lit_on_device_created;
    lc.on_pre_reset        = lit_on_pre_reset;
    lc.on_rt_chain_release = lit_on_rt_chain_release;
    d3d_hub_reg_lifecycle(&lc);

    if (!d3d_scene_pipe_reg_opaque_split(lit_on_opaque_split)) {
        SM5_LOGI("lighting", "FAILED to register opaque-split callback");
        return 0;
    }

    g_lit_booted = 1;
    SM5_LOGI("lighting", "active (ao=%d(str=%.2f pow=%.2f flr=%.2f+%.2f bnc=%.2f+%.2f fade=%.0f..%.0f) cs=%d(str=%.2f len=%.0f) vol=%d(str=%.2f))",
            g_lit.ao_enable, (double)g_lit.ao_strength, (double)g_lit.ao_power,
            (double)g_lit.ao_min_floor, (double)g_lit.ao_fog_floor_boost,
            (double)g_lit.ao_sky_bounce, (double)g_lit.ao_fog_bounce_boost,
            (double)g_lit.ao_fade_start, (double)g_lit.ao_fade_end,
            g_lit.cs_enable, (double)g_lit.cs_strength, (double)g_lit.cs_world_len,
            g_lit.vol_enable, (double)g_lit.vol_strength);
    return 1;
}

void gfx_lighting_shutdown(int proc_term)
{
    if (!proc_term)
        lit_release_all("shutdown", 1);
    g_lit_booted = 0;
}

int gfx_lighting_is_active(void)
{
    return (g_lit_booted && g_lit.live_enable) ? 1 : 0;
}

void *gfx_lighting_get_half_depth_tex(int *out_w, int *out_h, int *out_vp_w, int *out_vp_h)
{
    if (!g_depth_ready_this_view || !g_depth_tex[0] || g_half_w <= 0 || g_half_h <= 0)
        return NULL;
    if (out_w)    *out_w    = g_half_w;
    if (out_h)    *out_h    = g_half_h;
    if (out_vp_w) *out_vp_w = g_rt_vp_w;
    if (out_vp_h) *out_vp_h = g_rt_vp_h;
    return (void *)g_depth_tex[0];
}
