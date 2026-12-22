/* ============================================================================
 * postfx_hdr.c - Unified D3D9Ex FP16 HDR + Physical Bloom + Tonemap + CAS
 *
 * Architecture:
 *   - Integrates exclusively through d3d_hub (lifecycle + raw originals),
 *     d3d_scene_pipe (Native view wrapper, StretchRect fallback, pre-PostFX),
 *     and aa_msaa (narrow HDR resolve bridge). Zero raw VA patches / naked asm.
 *   - Offline-compiled SM3.0 shaders from shaders/compiled/hdr_shaders.h
 *     (zero runtime d3dx9 / d3dcompiler dependency).
 *   - All user-facing parameters registered via sm5_param_register_list()
 *     under [HDR] for INI persistence, legacy SM5GFX_HDR* env compatibility,
 *     and future in-game overlay menu auto-generation.
 * ============================================================================ */
#include "gfx/render/postfx_hdr.h"
#include "gfx/render/aa_msaa.h"
#include "d3d/d3d_hub.h"
#include "d3d/d3d_scene_pipe.h"
#include "addr/sm5_va.h"
#include "core/sm5_log.h"
#include "core/sm5_param.h"
#include "compiled/hdr_shaders.h"

#include <d3d9.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define HDR_BLOOM_MAX_MIPS       6
#define HDR_TM_BYPASS            0
#define HDR_TM_GT7               1
#define HDR_TM_AGX               2
#define HDR_TM_ACES              3
#define HDR_TM_NEUTRAL           4
#define HDR_TM_COUNT             5

typedef void (__thiscall *pfn_hdr_flush_batch_t)(void *ksg_dev);

typedef struct {
    float x, y;
    float u, v;
} hdr_fs_vtx_t;

/* ---- Runtime Configuration & Telemetry ---- */
typedef struct {
    int32_t  boot_enable;
    int32_t  live_enable;
    int32_t  replace_bloom;
    int32_t  tonemap_mode;
    int32_t  bloom_enable;
    int32_t  bloom_levels;
    int32_t  follow_game_bloom;
    int32_t  profile_gpu;

    float    gamma_in;
    float    exposure;
    float    bloom_threshold;
    float    bloom_soft_knee;
    float    bloom_strength;
    float    bloom_scatter;
    float    bloom_radius;
    float    bloom_clamp;
    float    bloom_flash_boost;
    float    cas_sharpness;
    float    saturation;
    float    vibrance;
    float    contrast;
    float    tm_param1;
    float    gt7_desat;
    float    gt7_linear_len;
    float    vignette_strength;
    float    dither_strength;
    int32_t  use_srgb_oetf;
    float    gamma_out;
    float    tint_r;
    float    tint_g;
    float    tint_b;
    float    shadow_lift;

    /* Read-only live telemetry */
    int32_t  stat_fp16_supported;
    int32_t  stat_active_mode;
    int32_t  stat_src_w;
    int32_t  stat_src_h;
    int32_t  stat_dst_w;
    int32_t  stat_dst_h;
    uint32_t stat_frames;
    uint32_t stat_bloom_suppressed;
    uint32_t stat_shimmer_blits;
    uint32_t stat_resets;
    int32_t  stat_game_bloom_en;
    int32_t  stat_game_flash_tick;
    float    stat_game_p1;
    float    stat_game_p2;
    float    stat_game_p3;
    float    stat_game_p4;
    uint32_t stat_gpu_bloom_us;
    uint32_t stat_gpu_final_us;
    uint32_t stat_gpu_total_us;
    uint32_t stat_cpu_us;
    int32_t  stat_last_hr;
} hdr_cfg_t;

static hdr_cfg_t g_hdr = {
    0,          /* boot_enable (run.bat shipping default: 0) */
    1,          /* live_enable */
    1,          /* replace_bloom */
    HDR_TM_GT7, /* tonemap_mode */
    1,          /* bloom_enable */
    4,          /* bloom_levels (run.bat shipping default: 4) */
    1,          /* follow_game_bloom */
    0,          /* profile_gpu */
    2.20f,      /* gamma_in */
    1.20f,      /* exposure (run.bat shipping default: 1.20) */
    0.14f,      /* bloom_threshold */
    0.90f,      /* bloom_soft_knee (run.bat shipping default: 0.90) */
    1.50f,      /* bloom_strength (run.bat shipping default: 1.50) */
    0.56f,      /* bloom_scatter */
    1.15f,      /* bloom_radius */
    20.0f,      /* bloom_clamp */
    0.60f,      /* bloom_flash_boost */
    0.20f,      /* cas_sharpness */
    1.04f,      /* saturation */
    0.06f,      /* vibrance */
    1.00f,      /* contrast */
    1.00f,      /* tm_param1 */
    1.00f,      /* gt7_desat (run.bat shipping default: 1.00) */
    0.72f,      /* gt7_linear_len */
    0.00f,      /* vignette_strength */
    1.00f,      /* dither_strength */
    1,          /* use_srgb_oetf */
    2.20f,      /* gamma_out */
    1.00f,      /* tint_r */
    1.00f,      /* tint_g */
    1.00f,      /* tint_b */
    0.00f,      /* shadow_lift */
    0, 0, 0, 0, 0, 0, 0u, 0u, 0u, 0u,
    0, -1, 0.0f, 0.0f, 0.0f, 0.0f,
    0u, 0u, 0u, 0u, 0
};

static const char *const k_tonemap_names[HDR_TM_COUNT] = {
    "bypass", "gt7", "agx", "aces", "neutral"
};

/* ---- Internal State ---- */
static int g_hdr_booted     = 0;
static int g_fp16_probed    = 0;
static int g_fp16_supported = 0;

static LARGE_INTEGER g_qpc_freq;

/* Owned D3D9 device resources */
static IDirect3DDevice9            *g_owner_dev = NULL;
static IDirect3DVertexDeclaration9 *g_vdecl     = NULL;
static IDirect3DVertexBuffer9      *g_fs_vb     = NULL;
static IDirect3DVertexShader9      *g_vs_fs     = NULL;
static IDirect3DPixelShader9       *g_ps_blit   = NULL;
static IDirect3DPixelShader9       *g_ps_ds0    = NULL;
static IDirect3DPixelShader9       *g_ps_ds     = NULL;
static IDirect3DPixelShader9       *g_ps_us     = NULL;
static IDirect3DPixelShader9       *g_ps_final[HDR_TM_COUNT] = { NULL };

/* Shared 1x FP16 scene RT (used by Mode A Native & Mode B MSAA resolve) */
static IDirect3DTexture9  *g_scene_tex  = NULL;
static IDirect3DSurface9  *g_scene_surf = NULL;
static int                 g_scene_w    = 0;
static int                 g_scene_h    = 0;

/* 6-level FP16 Bloom mip chain (starting at 1/2 display resolution) */
static IDirect3DTexture9  *g_bloom_tex[HDR_BLOOM_MAX_MIPS]  = { NULL };
static IDirect3DSurface9  *g_bloom_surf[HDR_BLOOM_MAX_MIPS] = { NULL };
static int                 g_bloom_w[HDR_BLOOM_MAX_MIPS]    = { 0 };
static int                 g_bloom_h[HDR_BLOOM_MAX_MIPS]    = { 0 };
static int                 g_bloom_base_w = 0;
static int                 g_bloom_base_h = 0;
static int                 g_res_logged   = 0;

/* Double-buffered D3D9 GPU timestamp queries (zero-stall readback of previous frame) */
static IDirect3DQuery9 *g_ts_freq      = NULL;
static IDirect3DQuery9 *g_ts_disj[2]   = { NULL, NULL };
static IDirect3DQuery9 *g_ts_q[2][3]   = { { NULL, NULL, NULL }, { NULL, NULL, NULL } };
static int              g_ts_valid[2]  = { 0, 0 };
static int              g_ts_bank      = 0;

/* Native Mode A cloned CDX9Surface wrapper + active heat-shimmer source tracking */
static unsigned char       g_native_wrap[68];
static IDirect3DTexture9  *g_native_active_tex  = NULL;
static IDirect3DSurface9  *g_native_active_surf = NULL;
static int                 g_native_active_w    = 0;
static int                 g_native_active_h    = 0;

/* Per-view vanilla BloomStar suppression & parameter snapshot (2 views for 1P/2P) */
static int   g_game_wanted_bloom[2]   = { 0, 0 };
static int   g_we_suppressed_bloom[2] = { 0, 0 };
static int   g_snap_bloom_en[2]       = { 1, 1 };
static int   g_snap_flash_tick[2]     = { -1, -1 };
static float g_snap_p1[2]             = { 2.0f, 2.0f };
static float g_snap_p2[2]             = { 0.15f, 0.15f };
static float g_snap_p3[2]             = { 0.30f, 0.30f };
static float g_snap_p4[2]             = { 0.0f, 0.0f };

/* ---- Utilities ---- */
static void hdr_safe_release(void **pp)
{
    if (pp && *pp) {
        IUnknown *u = (IUnknown *)(*pp);
        *pp = NULL;
        u->lpVtbl->Release(u);
    }
}

static float hdr_clampf(float x, float lo, float hi)
{
    if (!(x >= lo)) return lo;
    if (x > hi)     return hi;
    return x;
}

static int hdr_clampi(int x, int lo, int hi)
{
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}

/* ---- Raw D3D9 State Save / Restore Helpers (bypassing all mod vtable hooks) ---- */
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
    IDirect3DBaseTexture9       *tex[2];
    DWORD                        su[2], sv[2], mag[2], minf[2], mip[2], srgbt[2], bias[2];
    DWORD                        zen, zwr, at, cull, ab, srcb, dstb, bop, sten, cw, scis, srgbw;
    float                        vsc[4];
    float                        psc[6 * 4];
} hdr_d3d_state_t;

static void hdr_save_state(IDirect3DDevice9 *dev, const d3d_hub_orig_t *o, hdr_d3d_state_t *st)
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

    for (i = 0; i < 2; ++i) {
        if (o && o->GetTex) o->GetTex(dev, (DWORD)i, (void **)&st->tex[i]);
        else dev->lpVtbl->GetTexture(dev, (DWORD)i, &st->tex[i]);
        dev->lpVtbl->GetSamplerState(dev, (DWORD)i, D3DSAMP_ADDRESSU,      &st->su[i]);
        dev->lpVtbl->GetSamplerState(dev, (DWORD)i, D3DSAMP_ADDRESSV,      &st->sv[i]);
        dev->lpVtbl->GetSamplerState(dev, (DWORD)i, D3DSAMP_MAGFILTER,     &st->mag[i]);
        dev->lpVtbl->GetSamplerState(dev, (DWORD)i, D3DSAMP_MINFILTER,     &st->minf[i]);
        dev->lpVtbl->GetSamplerState(dev, (DWORD)i, D3DSAMP_MIPFILTER,     &st->mip[i]);
        dev->lpVtbl->GetSamplerState(dev, (DWORD)i, D3DSAMP_SRGBTEXTURE,   &st->srgbt[i]);
        dev->lpVtbl->GetSamplerState(dev, (DWORD)i, D3DSAMP_MIPMAPLODBIAS, &st->bias[i]);
    }

    if (o && o->GetRS) {
        o->GetRS(dev, D3DRS_ZENABLE,           &st->zen);
        o->GetRS(dev, D3DRS_ZWRITEENABLE,      &st->zwr);
        o->GetRS(dev, D3DRS_ALPHATESTENABLE,   &st->at);
        o->GetRS(dev, D3DRS_CULLMODE,          &st->cull);
        o->GetRS(dev, D3DRS_ALPHABLENDENABLE,  &st->ab);
        o->GetRS(dev, D3DRS_SRCBLEND,          &st->srcb);
        o->GetRS(dev, D3DRS_DESTBLEND,         &st->dstb);
        o->GetRS(dev, D3DRS_BLENDOP,           &st->bop);
        o->GetRS(dev, D3DRS_STENCILENABLE,     &st->sten);
        o->GetRS(dev, D3DRS_COLORWRITEENABLE,  &st->cw);
        o->GetRS(dev, D3DRS_SCISSORTESTENABLE, &st->scis);
        o->GetRS(dev, D3DRS_SRGBWRITEENABLE,   &st->srgbw);
    } else {
        dev->lpVtbl->GetRenderState(dev, D3DRS_ZENABLE,           &st->zen);
        dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE,      &st->zwr);
        dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHATESTENABLE,   &st->at);
        dev->lpVtbl->GetRenderState(dev, D3DRS_CULLMODE,          &st->cull);
        dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE,  &st->ab);
        dev->lpVtbl->GetRenderState(dev, D3DRS_SRCBLEND,          &st->srcb);
        dev->lpVtbl->GetRenderState(dev, D3DRS_DESTBLEND,         &st->dstb);
        dev->lpVtbl->GetRenderState(dev, D3DRS_BLENDOP,           &st->bop);
        dev->lpVtbl->GetRenderState(dev, D3DRS_STENCILENABLE,     &st->sten);
        dev->lpVtbl->GetRenderState(dev, D3DRS_COLORWRITEENABLE,  &st->cw);
        dev->lpVtbl->GetRenderState(dev, D3DRS_SCISSORTESTENABLE, &st->scis);
        dev->lpVtbl->GetRenderState(dev, D3DRS_SRGBWRITEENABLE,   &st->srgbw);
    }

    if (o && o->GetVSCF) o->GetVSCF(dev, 0u, st->vsc, 1u);
    else dev->lpVtbl->GetVertexShaderConstantF(dev, 0u, st->vsc, 1u);
    if (o && o->GetPSCF) o->GetPSCF(dev, 0u, st->psc, 6u);
    else dev->lpVtbl->GetPixelShaderConstantF(dev, 0u, st->psc, 6u);
}

static void hdr_restore_state(IDirect3DDevice9 *dev, const d3d_hub_orig_t *o, hdr_d3d_state_t *st)
{
    int i;
    if (o && o->SetTex) {
        o->SetTex(dev, 0u, st->tex[0]);
        o->SetTex(dev, 1u, st->tex[1]);
    } else {
        dev->lpVtbl->SetTexture(dev, 0u, st->tex[0]);
        dev->lpVtbl->SetTexture(dev, 1u, st->tex[1]);
    }
    for (i = 0; i < 2; ++i) {
        if (o && o->SetSS) {
            o->SetSS(dev, (DWORD)i, D3DSAMP_ADDRESSU,      st->su[i]);
            o->SetSS(dev, (DWORD)i, D3DSAMP_ADDRESSV,      st->sv[i]);
            o->SetSS(dev, (DWORD)i, D3DSAMP_MAGFILTER,     st->mag[i]);
            o->SetSS(dev, (DWORD)i, D3DSAMP_MINFILTER,     st->minf[i]);
            o->SetSS(dev, (DWORD)i, D3DSAMP_MIPFILTER,     st->mip[i]);
            o->SetSS(dev, (DWORD)i, D3DSAMP_SRGBTEXTURE,   st->srgbt[i]);
            o->SetSS(dev, (DWORD)i, D3DSAMP_MIPMAPLODBIAS, st->bias[i]);
        } else {
            dev->lpVtbl->SetSamplerState(dev, (DWORD)i, D3DSAMP_ADDRESSU,      st->su[i]);
            dev->lpVtbl->SetSamplerState(dev, (DWORD)i, D3DSAMP_ADDRESSV,      st->sv[i]);
            dev->lpVtbl->SetSamplerState(dev, (DWORD)i, D3DSAMP_MAGFILTER,     st->mag[i]);
            dev->lpVtbl->SetSamplerState(dev, (DWORD)i, D3DSAMP_MINFILTER,     st->minf[i]);
            dev->lpVtbl->SetSamplerState(dev, (DWORD)i, D3DSAMP_MIPFILTER,     st->mip[i]);
            dev->lpVtbl->SetSamplerState(dev, (DWORD)i, D3DSAMP_SRGBTEXTURE,   st->srgbt[i]);
            dev->lpVtbl->SetSamplerState(dev, (DWORD)i, D3DSAMP_MIPMAPLODBIAS, st->bias[i]);
        }
    }

    if (o && o->SetDS) o->SetDS(dev, NULL);
    else dev->lpVtbl->SetDepthStencilSurface(dev, NULL);
    if (o && o->SetRT) o->SetRT(dev, 0u, st->rt0);
    else dev->lpVtbl->SetRenderTarget(dev, 0u, st->rt0);
    if (o && o->SetDS) o->SetDS(dev, st->ds);
    else dev->lpVtbl->SetDepthStencilSurface(dev, st->ds);

    if (o && o->SetViewport) o->SetViewport(dev, &st->vp);
    else dev->lpVtbl->SetViewport(dev, &st->vp);
    dev->lpVtbl->SetScissorRect(dev, &st->scissor);

    if (o && o->SetVSCF) o->SetVSCF(dev, 0u, st->vsc, 1u);
    else dev->lpVtbl->SetVertexShaderConstantF(dev, 0u, st->vsc, 1u);
    if (o && o->SetPSCF) o->SetPSCF(dev, 0u, st->psc, 6u);
    else dev->lpVtbl->SetPixelShaderConstantF(dev, 0u, st->psc, 6u);

    if (o && o->SetVS) o->SetVS(dev, st->vs);
    else dev->lpVtbl->SetVertexShader(dev, st->vs);
    if (o && o->SetPS) o->SetPS(dev, st->ps);
    else dev->lpVtbl->SetPixelShader(dev, st->ps);
    if (st->vdecl) {
        if (o && o->SetVDecl) o->SetVDecl(dev, st->vdecl);
        else dev->lpVtbl->SetVertexDeclaration(dev, st->vdecl);
    } else if (st->fvf) {
        dev->lpVtbl->SetFVF(dev, st->fvf);
    }
    if (o && o->SetStream) o->SetStream(dev, 0u, st->vb0, st->vb0_off, st->vb0_stride);
    else dev->lpVtbl->SetStreamSource(dev, 0u, st->vb0, st->vb0_off, st->vb0_stride);

    if (o && o->SetRS) {
        o->SetRS(dev, D3DRS_ZENABLE,           st->zen);
        o->SetRS(dev, D3DRS_ZWRITEENABLE,      st->zwr);
        o->SetRS(dev, D3DRS_ALPHATESTENABLE,   st->at);
        o->SetRS(dev, D3DRS_CULLMODE,          st->cull);
        o->SetRS(dev, D3DRS_ALPHABLENDENABLE,  st->ab);
        o->SetRS(dev, D3DRS_SRCBLEND,          st->srcb);
        o->SetRS(dev, D3DRS_DESTBLEND,         st->dstb);
        o->SetRS(dev, D3DRS_BLENDOP,           st->bop);
        o->SetRS(dev, D3DRS_STENCILENABLE,     st->sten);
        o->SetRS(dev, D3DRS_COLORWRITEENABLE,  st->cw);
        o->SetRS(dev, D3DRS_SCISSORTESTENABLE, st->scis);
        o->SetRS(dev, D3DRS_SRGBWRITEENABLE,   st->srgbw);
    } else {
        dev->lpVtbl->SetRenderState(dev, D3DRS_ZENABLE,           st->zen);
        dev->lpVtbl->SetRenderState(dev, D3DRS_ZWRITEENABLE,      st->zwr);
        dev->lpVtbl->SetRenderState(dev, D3DRS_ALPHATESTENABLE,   st->at);
        dev->lpVtbl->SetRenderState(dev, D3DRS_CULLMODE,          st->cull);
        dev->lpVtbl->SetRenderState(dev, D3DRS_ALPHABLENDENABLE,  st->ab);
        dev->lpVtbl->SetRenderState(dev, D3DRS_SRCBLEND,          st->srcb);
        dev->lpVtbl->SetRenderState(dev, D3DRS_DESTBLEND,         st->dstb);
        dev->lpVtbl->SetRenderState(dev, D3DRS_BLENDOP,           st->bop);
        dev->lpVtbl->SetRenderState(dev, D3DRS_STENCILENABLE,     st->sten);
        dev->lpVtbl->SetRenderState(dev, D3DRS_COLORWRITEENABLE,  st->cw);
        dev->lpVtbl->SetRenderState(dev, D3DRS_SCISSORTESTENABLE, st->scis);
        dev->lpVtbl->SetRenderState(dev, D3DRS_SRGBWRITEENABLE,   st->srgbw);
    }

    hdr_safe_release((void **)&st->rt0);
    hdr_safe_release((void **)&st->ds);
    hdr_safe_release((void **)&st->vs);
    hdr_safe_release((void **)&st->ps);
    hdr_safe_release((void **)&st->vdecl);
    hdr_safe_release((void **)&st->vb0);
    hdr_safe_release((void **)&st->tex[0]);
    hdr_safe_release((void **)&st->tex[1]);
}

static void hdr_set_fs_common_states(IDirect3DDevice9 *dev, const d3d_hub_orig_t *o)
{
    if (o && o->SetRS) {
        o->SetRS(dev, D3DRS_ZENABLE,           0u);
        o->SetRS(dev, D3DRS_ZWRITEENABLE,      0u);
        o->SetRS(dev, D3DRS_ALPHATESTENABLE,   0u);
        o->SetRS(dev, D3DRS_CULLMODE,          D3DCULL_NONE);
        o->SetRS(dev, D3DRS_ALPHABLENDENABLE,  0u);
        o->SetRS(dev, D3DRS_STENCILENABLE,     0u);
        o->SetRS(dev, D3DRS_COLORWRITEENABLE,  0x0Fu);
        o->SetRS(dev, D3DRS_SCISSORTESTENABLE, 0u);
        o->SetRS(dev, D3DRS_SRGBWRITEENABLE,   0u);
    } else {
        dev->lpVtbl->SetRenderState(dev, D3DRS_ZENABLE,           0u);
        dev->lpVtbl->SetRenderState(dev, D3DRS_ZWRITEENABLE,      0u);
        dev->lpVtbl->SetRenderState(dev, D3DRS_ALPHATESTENABLE,   0u);
        dev->lpVtbl->SetRenderState(dev, D3DRS_CULLMODE,          D3DCULL_NONE);
        dev->lpVtbl->SetRenderState(dev, D3DRS_ALPHABLENDENABLE,  0u);
        dev->lpVtbl->SetRenderState(dev, D3DRS_STENCILENABLE,     0u);
        dev->lpVtbl->SetRenderState(dev, D3DRS_COLORWRITEENABLE,  0x0Fu);
        dev->lpVtbl->SetRenderState(dev, D3DRS_SCISSORTESTENABLE, 0u);
        dev->lpVtbl->SetRenderState(dev, D3DRS_SRGBWRITEENABLE,   0u);
    }
    if (o && o->SetVDecl) o->SetVDecl(dev, g_vdecl);
    else dev->lpVtbl->SetVertexDeclaration(dev, g_vdecl);
    if (o && o->SetVS) o->SetVS(dev, g_vs_fs);
    else dev->lpVtbl->SetVertexShader(dev, g_vs_fs);
}

static void hdr_set_sampler_states(IDirect3DDevice9 *dev, const d3d_hub_orig_t *o,
                                   DWORD stage, DWORD flt)
{
    DWORD zero_f = 0u;
    if (o && o->SetSS) {
        o->SetSS(dev, stage, D3DSAMP_ADDRESSU,      D3DTADDRESS_CLAMP);
        o->SetSS(dev, stage, D3DSAMP_ADDRESSV,      D3DTADDRESS_CLAMP);
        o->SetSS(dev, stage, D3DSAMP_MAGFILTER,     flt);
        o->SetSS(dev, stage, D3DSAMP_MINFILTER,     flt);
        o->SetSS(dev, stage, D3DSAMP_MIPFILTER,     D3DTEXF_NONE);
        o->SetSS(dev, stage, D3DSAMP_SRGBTEXTURE,   0u);
        o->SetSS(dev, stage, D3DSAMP_MIPMAPLODBIAS, zero_f);
    } else {
        dev->lpVtbl->SetSamplerState(dev, stage, D3DSAMP_ADDRESSU,      D3DTADDRESS_CLAMP);
        dev->lpVtbl->SetSamplerState(dev, stage, D3DSAMP_ADDRESSV,      D3DTADDRESS_CLAMP);
        dev->lpVtbl->SetSamplerState(dev, stage, D3DSAMP_MAGFILTER,     flt);
        dev->lpVtbl->SetSamplerState(dev, stage, D3DSAMP_MINFILTER,     flt);
        dev->lpVtbl->SetSamplerState(dev, stage, D3DSAMP_MIPFILTER,     D3DTEXF_NONE);
        dev->lpVtbl->SetSamplerState(dev, stage, D3DSAMP_SRGBTEXTURE,   0u);
        dev->lpVtbl->SetSamplerState(dev, stage, D3DSAMP_MIPMAPLODBIAS, zero_f);
    }
}

static void hdr_set_sampler(IDirect3DDevice9 *dev, const d3d_hub_orig_t *o,
                            DWORD stage, IDirect3DBaseTexture9 *tex, DWORD flt)
{
    if (o && o->SetTex) o->SetTex(dev, stage, tex);
    else dev->lpVtbl->SetTexture(dev, stage, tex);
    hdr_set_sampler_states(dev, o, stage, flt);
}

/* Fast static-VB fullscreen triangle draw (zero DrawPrimitiveUP copies on full-screen pass) */
static void hdr_draw_fs_unit(IDirect3DDevice9 *dev, const d3d_hub_orig_t *o, int vp_w, int vp_h)
{
    float vsc[4];
    vsc[0] = -1.0f / (float)vp_w;
    vsc[1] =  1.0f / (float)vp_h;
    vsc[2] =  0.0f;
    vsc[3] =  0.0f;
    if (o && o->SetVSCF) o->SetVSCF(dev, 0u, vsc, 1u);
    else dev->lpVtbl->SetVertexShaderConstantF(dev, 0u, vsc, 1u);
    if (o && o->DrawPrim) o->DrawPrim(dev, D3DPT_TRIANGLELIST, 0u, 1u);
    else dev->lpVtbl->DrawPrimitive(dev, D3DPT_TRIANGLELIST, 0u, 1u);
}

static void hdr_draw_fs_tri(IDirect3DDevice9 *dev, const d3d_hub_orig_t *o,
                            int vp_w, int vp_h,
                            float u0, float v0, float u1, float v1)
{
    if (g_fs_vb && u0 == 0.0f && v0 == 0.0f && u1 == 1.0f && v1 == 1.0f) {
        if (o && o->SetStream) o->SetStream(dev, 0u, g_fs_vb, 0u, (UINT)sizeof(hdr_fs_vtx_t));
        else dev->lpVtbl->SetStreamSource(dev, 0u, g_fs_vb, 0u, (UINT)sizeof(hdr_fs_vtx_t));
        hdr_draw_fs_unit(dev, o, vp_w, vp_h);
        return;
    }

    {
        float vsc[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        float ox = 1.0f / (float)vp_w;
        float oy = 1.0f / (float)vp_h;
        float du = u1 - u0;
        float dv = v1 - v0;
        hdr_fs_vtx_t tri[3];

        if (o && o->SetVSCF) o->SetVSCF(dev, 0u, vsc, 1u);
        else dev->lpVtbl->SetVertexShaderConstantF(dev, 0u, vsc, 1u);

        tri[0].x = -1.0f - ox; tri[0].y =  1.0f + oy; tri[0].u = u0;            tri[0].v = v0;
        tri[1].x =  3.0f - ox; tri[1].y =  1.0f + oy; tri[1].u = u0 + 2.0f*du;  tri[1].v = v0;
        tri[2].x = -1.0f - ox; tri[2].y = -3.0f + oy; tri[2].u = u0;            tri[2].v = v0 + 2.0f*dv;

        dev->lpVtbl->DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 1u, tri, sizeof(hdr_fs_vtx_t));
    }
}

/* ---- Resource Allocation & Lifecycle ---- */
static void hdr_release_rts(void)
{
    int i;
    hdr_safe_release((void **)&g_scene_surf);
    hdr_safe_release((void **)&g_scene_tex);
    g_scene_w = 0;
    g_scene_h = 0;
    for (i = 0; i < HDR_BLOOM_MAX_MIPS; ++i) {
        hdr_safe_release((void **)&g_bloom_surf[i]);
        hdr_safe_release((void **)&g_bloom_tex[i]);
        g_bloom_w[i] = 0;
        g_bloom_h[i] = 0;
    }
    g_bloom_base_w = 0;
    g_bloom_base_h = 0;
    g_native_active_tex  = NULL;
    g_native_active_surf = NULL;
    g_native_active_w = 0;
    g_native_active_h = 0;
}

static void hdr_release_all(const char *reason, int full_release)
{
    int had_any = (g_scene_tex || g_bloom_tex[0] || (full_release && (g_vs_fs || g_vdecl))) ? 1 : 0;
    hdr_release_rts();

    if (full_release) {
        int i, b, k;
        hdr_safe_release((void **)&g_fs_vb);
        hdr_safe_release((void **)&g_vdecl);
        hdr_safe_release((void **)&g_vs_fs);
        hdr_safe_release((void **)&g_ps_blit);
        hdr_safe_release((void **)&g_ps_ds0);
        hdr_safe_release((void **)&g_ps_ds);
        hdr_safe_release((void **)&g_ps_us);
        for (i = 0; i < HDR_TM_COUNT; ++i)
            hdr_safe_release((void **)&g_ps_final[i]);
        hdr_safe_release((void **)&g_ts_freq);
        for (b = 0; b < 2; ++b) {
            hdr_safe_release((void **)&g_ts_disj[b]);
            for (k = 0; k < 3; ++k)
                hdr_safe_release((void **)&g_ts_q[b][k]);
            g_ts_valid[b] = 0;
        }
        g_owner_dev = NULL;
        g_fp16_probed = 0;
    }
    g_res_logged = 0;
    if (had_any) {
        g_hdr.stat_resets++;
        SM5_LOGI("hdr", "released resources (%s, full=%d, count=%lu)",
                reason ? reason : "?", full_release, (unsigned long)g_hdr.stat_resets);
    }
}

int gfx_hdr_probe_fp16(void *ksg_dev)
{
    IDirect3D9 *d3d9;
    HRESULT h1, h2;

    if (g_fp16_probed)
        return g_fp16_supported;
    if (!ksg_dev && g_va.d3d.dat_dx9dev_ptr)
        ksg_dev = *(void **)(uintptr_t)g_va.d3d.dat_dx9dev_ptr;
    if (!sm5_is_valid_ptr(ksg_dev))
        return 0;

    d3d9 = *(IDirect3D9 **)((char *)ksg_dev + 0xF4);
    if (!sm5_is_valid_ptr(d3d9))
        return 0;

    /* Verify A16B16G16R16F supports RENDERTARGET + bilinear FILTER + POSTPIXELSHADER_BLENDING */
    h1 = d3d9->lpVtbl->CheckDeviceFormat(
        d3d9, 0u, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
        D3DUSAGE_RENDERTARGET | D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING,
        D3DRTYPE_TEXTURE, D3DFMT_A16B16G16R16F);
    h2 = d3d9->lpVtbl->CheckDeviceFormat(
        d3d9, 0u, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
        D3DUSAGE_QUERY_FILTER,
        D3DRTYPE_TEXTURE, D3DFMT_A16B16G16R16F);

    g_fp16_supported = (SUCCEEDED(h1) && SUCCEEDED(h2)) ? 1 : 0;
    g_fp16_probed    = 1;
    g_hdr.stat_fp16_supported = g_fp16_supported;
    SM5_LOGI("hdr", "probe D3DFMT_A16B16G16R16F RT+Blend=%08lX Filter=%08lX -> %s",
            (unsigned long)h1, (unsigned long)h2, g_fp16_supported ? "SUPPORTED" : "UNSUPPORTED");
    return g_fp16_supported;
}

static int hdr_ensure_shaders(IDirect3DDevice9 *dev)
{
    const d3d_hub_orig_t *o = d3d_hub_orig();
    HRESULT hr;

    if (g_owner_dev != dev) {
        hdr_release_all("dev-changed", 1);
        g_owner_dev = dev;
    }

    if (!g_vdecl) {
        static const D3DVERTEXELEMENT9 elems[3] = {
            { 0, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
            { 0, 8, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
            D3DDECL_END()
        };
        hr = dev->lpVtbl->CreateVertexDeclaration(dev, elems, &g_vdecl);
        if (FAILED(hr)) { g_hdr.stat_last_hr = (int32_t)hr; return 0; }
    }

    if (!g_fs_vb) {
        static const hdr_fs_vtx_t k_unit_tri[3] = {
            { -1.0f,  1.0f, 0.0f, 0.0f },
            {  3.0f,  1.0f, 2.0f, 0.0f },
            { -1.0f, -3.0f, 0.0f, 2.0f }
        };
        hr = dev->lpVtbl->CreateVertexBuffer(
            dev, (UINT)sizeof(k_unit_tri), D3DUSAGE_WRITEONLY, 0u,
            D3DPOOL_DEFAULT, &g_fs_vb, NULL);
        if (SUCCEEDED(hr) && g_fs_vb) {
            void *p_vb = NULL;
            if (SUCCEEDED(g_fs_vb->lpVtbl->Lock(g_fs_vb, 0u, (UINT)sizeof(k_unit_tri), &p_vb, 0u)) && p_vb) {
                memcpy(p_vb, k_unit_tri, sizeof(k_unit_tri));
                g_fs_vb->lpVtbl->Unlock(g_fs_vb);
            } else {
                hdr_safe_release((void **)&g_fs_vb);
            }
        }
    }

    /* Raw CreateVS/CreatePS bypasses shader interception hooks */
    if (!g_vs_fs) {
        hr = (o && o->CreateVS)
            ? o->CreateVS(dev, k_hdr_vs_fs, (void **)&g_vs_fs)
            : dev->lpVtbl->CreateVertexShader(dev, k_hdr_vs_fs, &g_vs_fs);
        if (FAILED(hr)) { g_hdr.stat_last_hr = (int32_t)hr; return 0; }
    }
    if (!g_ps_blit) {
        hr = (o && o->CreatePS)
            ? o->CreatePS(dev, k_hdr_ps_blit_ldr, (void **)&g_ps_blit)
            : dev->lpVtbl->CreatePixelShader(dev, k_hdr_ps_blit_ldr, &g_ps_blit);
        if (FAILED(hr)) { g_hdr.stat_last_hr = (int32_t)hr; return 0; }
    }
    if (!g_ps_ds0) {
        hr = (o && o->CreatePS)
            ? o->CreatePS(dev, k_hdr_ps_bloom_ds0, (void **)&g_ps_ds0)
            : dev->lpVtbl->CreatePixelShader(dev, k_hdr_ps_bloom_ds0, &g_ps_ds0);
        if (FAILED(hr)) { g_hdr.stat_last_hr = (int32_t)hr; return 0; }
    }
    if (!g_ps_ds) {
        hr = (o && o->CreatePS)
            ? o->CreatePS(dev, k_hdr_ps_bloom_ds, (void **)&g_ps_ds)
            : dev->lpVtbl->CreatePixelShader(dev, k_hdr_ps_bloom_ds, &g_ps_ds);
        if (FAILED(hr)) { g_hdr.stat_last_hr = (int32_t)hr; return 0; }
    }
    if (!g_ps_us) {
        hr = (o && o->CreatePS)
            ? o->CreatePS(dev, k_hdr_ps_bloom_us, (void **)&g_ps_us)
            : dev->lpVtbl->CreatePixelShader(dev, k_hdr_ps_bloom_us, &g_ps_us);
        if (FAILED(hr)) { g_hdr.stat_last_hr = (int32_t)hr; return 0; }
    }

    {
        static const DWORD *const k_final_bc[HDR_TM_COUNT] = {
            k_hdr_ps_final_bypass,
            k_hdr_ps_final_gt7,
            k_hdr_ps_final_agx,
            k_hdr_ps_final_aces,
            k_hdr_ps_final_neutral
        };
        int i;
        for (i = 0; i < HDR_TM_COUNT; ++i) {
            if (!g_ps_final[i]) {
                hr = (o && o->CreatePS)
                    ? o->CreatePS(dev, k_final_bc[i], (void **)&g_ps_final[i])
                    : dev->lpVtbl->CreatePixelShader(dev, k_final_bc[i], &g_ps_final[i]);
                if (FAILED(hr)) {
                    g_hdr.stat_last_hr = (int32_t)hr;
                    SM5_LOGI("hdr", "CreatePS(final[%d]) failed hr=%08lX", i, (unsigned long)hr);
                    return 0;
                }
            }
        }
    }

    if (!g_ts_freq && g_hdr.profile_gpu) {
        int b, k;
        if (SUCCEEDED(dev->lpVtbl->CreateQuery(dev, D3DQUERYTYPE_TIMESTAMPFREQ, &g_ts_freq))) {
            for (b = 0; b < 2; ++b) {
                dev->lpVtbl->CreateQuery(dev, D3DQUERYTYPE_TIMESTAMPDISJOINT, &g_ts_disj[b]);
                for (k = 0; k < 3; ++k)
                    dev->lpVtbl->CreateQuery(dev, D3DQUERYTYPE_TIMESTAMP, &g_ts_q[b][k]);
            }
        }
    }

    return 1;
}

static void hdr_release_bloom_chain(void)
{
    int i;
    for (i = 0; i < HDR_BLOOM_MAX_MIPS; ++i) {
        hdr_safe_release((void **)&g_bloom_surf[i]);
        hdr_safe_release((void **)&g_bloom_tex[i]);
        g_bloom_w[i] = 0;
        g_bloom_h[i] = 0;
    }
    g_bloom_base_w = 0;
    g_bloom_base_h = 0;
}

static int hdr_ensure_bloom_chain(IDirect3DDevice9 *dev, int base_w, int base_h)
{
    int i, w, h;
    if (g_bloom_tex[0] && g_bloom_base_w == base_w && g_bloom_base_h == base_h)
        return 1;

    hdr_release_bloom_chain();

    w = base_w;
    h = base_h;
    for (i = 0; i < HDR_BLOOM_MAX_MIPS; ++i) {
        HRESULT hr;
        w = (w + 1) / 2;
        h = (h + 1) / 2;
        if (w < 2) w = 2;
        if (h < 2) h = 2;
        hr = dev->lpVtbl->CreateTexture(
            dev, (UINT)w, (UINT)h, 1u,
            D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT,
            &g_bloom_tex[i], NULL);
        if (FAILED(hr) || !g_bloom_tex[i]) {
            g_hdr.stat_last_hr = (int32_t)hr;
            SM5_LOGI("hdr", "CreateTexture(bloom[%d] %dx%d FP16) failed hr=%08lX", i, w, h, (unsigned long)hr);
            hdr_release_bloom_chain();
            return 0;
        }
        hr = g_bloom_tex[i]->lpVtbl->GetSurfaceLevel(g_bloom_tex[i], 0u, &g_bloom_surf[i]);
        if (FAILED(hr) || !g_bloom_surf[i]) {
            g_hdr.stat_last_hr = (int32_t)hr;
            hdr_release_bloom_chain();
            return 0;
        }
        g_bloom_w[i] = w;
        g_bloom_h[i] = h;
    }

    g_bloom_base_w = base_w;
    g_bloom_base_h = base_h;
    if (!g_res_logged) {
        g_res_logged = 1;
        SM5_LOGI("hdr", "6-level FP16 Bloom chain ready for %dx%d (%dx%d -> %dx%d)",
                base_w, base_h, g_bloom_w[0], g_bloom_h[0],
                g_bloom_w[HDR_BLOOM_MAX_MIPS - 1], g_bloom_h[HDR_BLOOM_MAX_MIPS - 1]);
    }
    return 1;
}

int gfx_hdr_acquire_scene_rt(void *rawdev_p, int w, int h, void **out_tex, void **out_surf)
{
    IDirect3DDevice9 *dev = (IDirect3DDevice9 *)rawdev_p;
    HRESULT hr;

    if (!dev || w <= 0 || h <= 0)
        return 0;
    if (!gfx_hdr_probe_fp16(NULL))
        return 0;
    if (!hdr_ensure_shaders(dev))
        return 0;

    if (!g_scene_tex || g_scene_w != w || g_scene_h != h) {
        hdr_safe_release((void **)&g_scene_surf);
        hdr_safe_release((void **)&g_scene_tex);
        g_scene_w = 0;
        g_scene_h = 0;

        hr = dev->lpVtbl->CreateTexture(
            dev, (UINT)w, (UINT)h, 1u,
            D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT,
            &g_scene_tex, NULL);
        if (FAILED(hr) || !g_scene_tex) {
            g_hdr.stat_last_hr = (int32_t)hr;
            SM5_LOGI("hdr", "CreateTexture(scene_hdr %dx%d FP16) failed hr=%08lX", w, h, (unsigned long)hr);
            return 0;
        }
        hr = g_scene_tex->lpVtbl->GetSurfaceLevel(g_scene_tex, 0u, &g_scene_surf);
        if (FAILED(hr) || !g_scene_surf) {
            g_hdr.stat_last_hr = (int32_t)hr;
            hdr_safe_release((void **)&g_scene_tex);
            return 0;
        }
        g_scene_w = w;
        g_scene_h = h;
        SM5_LOGI("hdr", "scene_hdr FP16 RT created %dx%d (tex=%p surf=%p)",
                w, h, (void *)g_scene_tex, (void *)g_scene_surf);
    }

    if (out_tex)  *out_tex  = (void *)g_scene_tex;
    if (out_surf) *out_surf = (void *)g_scene_surf;
    return 1;
}

/* ---- Cross-Format FP16 -> BGRA8 Blit (Heat Shimmer RT[0] & DLSS Debug Views) ---- */
int gfx_hdr_blit_to_ldr(void *rawdev_p,
                        void *src_tex_p, int src_w, int src_h, const RECT *src_rect,
                        void *dst_surf_p, int dst_w, int dst_h, const RECT *dst_rect,
                        int linear_filter)
{
    IDirect3DDevice9 *dev = (IDirect3DDevice9 *)rawdev_p;
    IDirect3DBaseTexture9 *src_tex = (IDirect3DBaseTexture9 *)src_tex_p;
    IDirect3DSurface9 *dst_surf = (IDirect3DSurface9 *)dst_surf_p;
    const d3d_hub_orig_t *o = d3d_hub_orig();
    hdr_d3d_state_t st;
    D3DVIEWPORT9 vp;
    float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;

    if (!dev || !src_tex || !dst_surf || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0)
        return 0;
    if (!hdr_ensure_shaders(dev))
        return 0;

    if (src_rect) {
        u0 = (float)src_rect->left   / (float)src_w;
        v0 = (float)src_rect->top    / (float)src_h;
        u1 = (float)src_rect->right  / (float)src_w;
        v1 = (float)src_rect->bottom / (float)src_h;
    }
    if (dst_rect) {
        int dw_r = (int)(dst_rect->right - dst_rect->left);
        int dh_r = (int)(dst_rect->bottom - dst_rect->top);
        if (dw_r <= 0 || dh_r <= 0)
            return 1;
        vp.X      = (DWORD)(dst_rect->left > 0 ? dst_rect->left : 0);
        vp.Y      = (DWORD)(dst_rect->top  > 0 ? dst_rect->top  : 0);
        vp.Width  = (DWORD)dw_r;
        vp.Height = (DWORD)dh_r;
    } else {
        vp.X      = 0u;
        vp.Y      = 0u;
        vp.Width  = (DWORD)dst_w;
        vp.Height = (DWORD)dst_h;
    }
    vp.MinZ = 0.0f;
    vp.MaxZ = 1.0f;

    hdr_save_state(dev, o, &st);

    if (o && o->SetDS) o->SetDS(dev, NULL);
    else dev->lpVtbl->SetDepthStencilSurface(dev, NULL);
    if (o && o->SetRT) o->SetRT(dev, 0u, dst_surf);
    else dev->lpVtbl->SetRenderTarget(dev, 0u, dst_surf);
    if (o && o->SetViewport) o->SetViewport(dev, &vp);
    else dev->lpVtbl->SetViewport(dev, &vp);

    hdr_set_fs_common_states(dev, o);
    hdr_set_sampler(dev, o, 0u, src_tex, linear_filter ? D3DTEXF_LINEAR : D3DTEXF_POINT);
    if (o && o->SetPS) o->SetPS(dev, g_ps_blit);
    else dev->lpVtbl->SetPixelShader(dev, g_ps_blit);

    hdr_draw_fs_tri(dev, o, (int)vp.Width, (int)vp.Height, u0, v0, u1, v1);

    hdr_restore_state(dev, o, &st);
    g_hdr.stat_shimmer_blits++;
    return 1;
}

/* ---- Unified 6-Level FP16 Bloom + Single-Pass Fused Final PostFX ---- */
int gfx_hdr_run_postfx(void *rawdev_p,
                       void *src_tex_p, int src_w, int src_h,
                       void *dst_surf_p, int dst_w, int dst_h,
                       int view_idx)
{
    IDirect3DDevice9 *dev = (IDirect3DDevice9 *)rawdev_p;
    IDirect3DBaseTexture9 *src_tex = (IDirect3DBaseTexture9 *)src_tex_p;
    IDirect3DSurface9 *dst_surf = (IDirect3DSurface9 *)dst_surf_p;
    const d3d_hub_orig_t *o = d3d_hub_orig();
    hdr_d3d_state_t st;
    LARGE_INTEGER t0, t1;
    int v_idx = (view_idx == 1) ? 1 : 0;
    int do_bloom, n_levels, tm_mode, prof, tb, pb, is_2p, use_srgb;
    float gamma_in, exposure, bloom_str, bloom_th, bloom_knee, bloom_clamp, bloom_scat, bloom_rad;
    float cas_sharp, sat, vib, contrast, tm_p1, gt7_desat, vig_str, dith_str, inv_gout, shadow_lift;
    D3DVIEWPORT9 vp, out_vp;
    float out_u0 = 0.0f, out_v0 = 0.0f, out_u1 = 1.0f, out_v1 = 1.0f;

    if (!dev || !src_tex || !dst_surf || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0)
        return 0;
    if (!hdr_ensure_shaders(dev))
        return 0;

    QueryPerformanceCounter(&t0);

    gamma_in    = hdr_clampf(g_hdr.gamma_in,          1.0f,  3.0f);
    exposure    = hdr_clampf(g_hdr.exposure,          0.05f, 8.0f);
    bloom_th    = hdr_clampf(g_hdr.bloom_threshold,   0.0f,  16.0f);
    bloom_knee  = hdr_clampf(g_hdr.bloom_soft_knee,   0.0f,  1.0f);
    bloom_str   = hdr_clampf(g_hdr.bloom_strength,    0.0f,  4.0f);
    bloom_scat  = hdr_clampf(g_hdr.bloom_scatter,     0.1f,  0.98f);
    bloom_rad   = hdr_clampf(g_hdr.bloom_radius,      0.25f, 3.0f);
    bloom_clamp = hdr_clampf(g_hdr.bloom_clamp,       1.0f,  256.0f);
    cas_sharp   = hdr_clampf(g_hdr.cas_sharpness,     0.0f,  1.0f);
    sat         = hdr_clampf(g_hdr.saturation,        0.0f,  2.5f);
    vib         = hdr_clampf(g_hdr.vibrance,         -1.0f,  1.5f);
    contrast    = hdr_clampf(g_hdr.contrast,          0.5f,  2.0f);
    tm_p1       = hdr_clampf(g_hdr.tm_param1,         0.5f,  2.0f);
    gt7_desat   = hdr_clampf(g_hdr.gt7_desat,         0.0f,  1.0f);
    vig_str     = hdr_clampf(g_hdr.vignette_strength, 0.0f,  1.5f);
    dith_str    = hdr_clampf(g_hdr.dither_strength,   0.0f,  4.0f);
    shadow_lift = hdr_clampf(g_hdr.shadow_lift,       0.0f,  2.0f);
    use_srgb    = g_hdr.use_srgb_oetf ? 1 : 0;
    inv_gout    = 1.0f / hdr_clampf(g_hdr.gamma_out,  1.0f,  3.0f);
    tm_mode     = hdr_clampi(g_hdr.tonemap_mode,      0,     HDR_TM_COUNT - 1);
    n_levels    = hdr_clampi(g_hdr.bloom_levels,      1,     HDR_BLOOM_MAX_MIPS);

    /* Couple with game's per-stage PostFxController (Renbu 30-frame flash & stage bloom gate) */
    if (g_hdr.follow_game_bloom == 2 && !g_snap_bloom_en[v_idx]) {
        bloom_str = 0.0f;
    } else if (g_hdr.follow_game_bloom >= 1 && g_snap_flash_tick[v_idx] >= 0) {
        float flash_norm = hdr_clampf(g_snap_p4[v_idx] * 2.5f, 0.0f, 1.0f);
        bloom_str += hdr_clampf(g_hdr.bloom_flash_boost, 0.0f, 2.0f) * flash_norm;
    }

    do_bloom = (g_hdr.bloom_enable && bloom_str > 1e-5f) ? 1 : 0;
    if (do_bloom && !hdr_ensure_bloom_chain(dev, dst_w, dst_h))
        do_bloom = 0;

    hdr_save_state(dev, o, &st);

    /* Respect active viewport ONLY in 2P split-screen so 1P DLSS SR never gets cropped */
    {
        const uint32_t *stage_rt = NULL;
        if (g_va.fps.dat_stage_rt_ptr)
            stage_rt = *(const uint32_t * const *)(uintptr_t)g_va.fps.dat_stage_rt_ptr;
        is_2p = (view_idx != 0 || (sm5_is_valid_ptr(stage_rt) && ((*stage_rt) & 1u))) ? 1 : 0;
    }
    if (is_2p && st.vp.Width > 0u && st.vp.Height > 0u &&
        (int)(st.vp.X + st.vp.Width) <= dst_w && (int)(st.vp.Y + st.vp.Height) <= dst_h) {
        out_vp = st.vp;
    } else {
        out_vp.X = 0u; out_vp.Y = 0u;
        out_vp.Width = (DWORD)dst_w; out_vp.Height = (DWORD)dst_h;
    }
    out_vp.MinZ = 0.0f;
    out_vp.MaxZ = 1.0f;
    if (out_vp.X != 0u || out_vp.Y != 0u || (int)out_vp.Width != dst_w || (int)out_vp.Height != dst_h) {
        out_u0 = (float)out_vp.X / (float)dst_w;
        out_v0 = (float)out_vp.Y / (float)dst_h;
        out_u1 = (float)(out_vp.X + out_vp.Width)  / (float)dst_w;
        out_v1 = (float)(out_vp.Y + out_vp.Height) / (float)dst_h;
    }

    /* Optional D3D9 GPU timestamp profiler (zero-stall double-buffered readback) */
    tb = g_ts_bank;
    pb = tb ^ 1;
    prof = (g_hdr.profile_gpu && g_ts_freq && g_ts_disj[tb] &&
            g_ts_q[tb][0] && g_ts_q[tb][1] && g_ts_q[tb][2]) ? 1 : 0;
    if (prof && g_ts_valid[pb] && g_ts_disj[pb] &&
        g_ts_q[pb][0] && g_ts_q[pb][1] && g_ts_q[pb][2]) {
        BOOL disj = TRUE;
        UINT64 fq = 0ull, q0 = 0ull, q1 = 0ull, q2 = 0ull;
        if (g_ts_disj[pb]->lpVtbl->GetData(g_ts_disj[pb], &disj, sizeof(disj), 0u) == S_OK && !disj &&
            g_ts_freq->lpVtbl->GetData(g_ts_freq, &fq, sizeof(fq), 0u) == S_OK && fq > 0ull &&
            g_ts_q[pb][0]->lpVtbl->GetData(g_ts_q[pb][0], &q0, sizeof(q0), 0u) == S_OK &&
            g_ts_q[pb][1]->lpVtbl->GetData(g_ts_q[pb][1], &q1, sizeof(q1), 0u) == S_OK &&
            g_ts_q[pb][2]->lpVtbl->GetData(g_ts_q[pb][2], &q2, sizeof(q2), 0u) == S_OK) {
            double to_us = 1e6 / (double)fq;
            g_hdr.stat_gpu_bloom_us = (q1 >= q0) ? (uint32_t)((double)(q1 - q0) * to_us) : 0u;
            g_hdr.stat_gpu_final_us = (q2 >= q1) ? (uint32_t)((double)(q2 - q1) * to_us) : 0u;
            g_hdr.stat_gpu_total_us = (q2 >= q0) ? (uint32_t)((double)(q2 - q0) * to_us) : 0u;
            g_ts_valid[pb] = 0;
        }
    }

    if (prof) {
        g_ts_disj[tb]->lpVtbl->Issue(g_ts_disj[tb], D3DISSUE_BEGIN);
        g_ts_freq->lpVtbl->Issue(g_ts_freq, D3DISSUE_END);
        g_ts_q[tb][0]->lpVtbl->Issue(g_ts_q[tb][0], D3DISSUE_END);
    }

    if (o && o->SetDS) o->SetDS(dev, NULL);
    else dev->lpVtbl->SetDepthStencilSurface(dev, NULL);
    hdr_set_fs_common_states(dev, o);
    if (g_fs_vb) {
        if (o && o->SetStream) o->SetStream(dev, 0u, g_fs_vb, 0u, (UINT)sizeof(hdr_fs_vtx_t));
        else dev->lpVtbl->SetStreamSource(dev, 0u, g_fs_vb, 0u, (UINT)sizeof(hdr_fs_vtx_t));
    }

    /* ---- Pass Group 1: 6-Level Jimenez/Karis Physical FP16 Bloom ---- */
    if (do_bloom) {
        float cb[8];
        float knee = bloom_th * bloom_knee + 1e-5f;
        int i;

        /* Configure stage-0 LINEAR CLAMP sampler states once for all Bloom passes */
        hdr_set_sampler_states(dev, o, 0u, D3DTEXF_LINEAR);

        /* 1a. Prefilter + 5-box Karis Downsample: src_tex -> bloom[0] */
        if (o && o->SetRT) o->SetRT(dev, 0u, g_bloom_surf[0]);
        else dev->lpVtbl->SetRenderTarget(dev, 0u, g_bloom_surf[0]);
        vp.X = 0u; vp.Y = 0u; vp.Width = (DWORD)g_bloom_w[0]; vp.Height = (DWORD)g_bloom_h[0];
        vp.MinZ = 0.0f; vp.MaxZ = 1.0f;
        if (o && o->SetViewport) o->SetViewport(dev, &vp);
        else dev->lpVtbl->SetViewport(dev, &vp);

        cb[0] = 1.0f / (float)src_w;
        cb[1] = 1.0f / (float)src_h;
        cb[2] = bloom_clamp;
        cb[3] = 2.0f * knee;
        cb[4] = bloom_th;
        cb[5] = knee;
        cb[6] = 1.0f / (4.0f * knee);
        cb[7] = exposure;
        if (o && o->SetPSCF) o->SetPSCF(dev, 0u, cb, 2u);
        else dev->lpVtbl->SetPixelShaderConstantF(dev, 0u, cb, 2u);

        if (o && o->SetTex) o->SetTex(dev, 0u, src_tex);
        else dev->lpVtbl->SetTexture(dev, 0u, src_tex);
        if (o && o->SetPS) o->SetPS(dev, g_ps_ds0);
        else dev->lpVtbl->SetPixelShader(dev, g_ps_ds0);
        if (g_fs_vb)
            hdr_draw_fs_unit(dev, o, g_bloom_w[0], g_bloom_h[0]);
        else
            hdr_draw_fs_tri(dev, o, g_bloom_w[0], g_bloom_h[0], 0.0f, 0.0f, 1.0f, 1.0f);

        /* 1b. Downsample chain: bloom[i-1] -> bloom[i] (i = 1..n_levels-1) */
        if (n_levels > 1) {
            if (o && o->SetPS) o->SetPS(dev, g_ps_ds);
            else dev->lpVtbl->SetPixelShader(dev, g_ps_ds);
            for (i = 1; i < n_levels; ++i) {
                if (o && o->SetRT) o->SetRT(dev, 0u, g_bloom_surf[i]);
                else dev->lpVtbl->SetRenderTarget(dev, 0u, g_bloom_surf[i]);
                vp.Width = (DWORD)g_bloom_w[i];
                vp.Height = (DWORD)g_bloom_h[i];
                if (o && o->SetViewport) o->SetViewport(dev, &vp);
                else dev->lpVtbl->SetViewport(dev, &vp);

                cb[0] = 1.0f / (float)g_bloom_w[i - 1];
                cb[1] = 1.0f / (float)g_bloom_h[i - 1];
                cb[2] = 0.0f;
                cb[3] = 0.0f;
                if (o && o->SetPSCF) o->SetPSCF(dev, 0u, cb, 1u);
                else dev->lpVtbl->SetPixelShaderConstantF(dev, 0u, cb, 1u);

                if (o && o->SetTex) o->SetTex(dev, 0u, (IDirect3DBaseTexture9 *)g_bloom_tex[i - 1]);
                else dev->lpVtbl->SetTexture(dev, 0u, (IDirect3DBaseTexture9 *)g_bloom_tex[i - 1]);
                if (g_fs_vb)
                    hdr_draw_fs_unit(dev, o, g_bloom_w[i], g_bloom_h[i]);
                else
                    hdr_draw_fs_tri(dev, o, g_bloom_w[i], g_bloom_h[i], 0.0f, 0.0f, 1.0f, 1.0f);
            }

            /* 1c. Energy-normalized 9-tap 3x3 Tent Lerp Upsample chain (stops at mip[1]) */
            if (n_levels > 2) {
                if (o && o->SetRS) {
                    o->SetRS(dev, D3DRS_ALPHABLENDENABLE, 1u);
                    o->SetRS(dev, D3DRS_SRCBLEND,         D3DBLEND_SRCALPHA);
                    o->SetRS(dev, D3DRS_DESTBLEND,        D3DBLEND_INVSRCALPHA);
                    o->SetRS(dev, D3DRS_BLENDOP,          D3DBLENDOP_ADD);
                } else {
                    dev->lpVtbl->SetRenderState(dev, D3DRS_ALPHABLENDENABLE, 1u);
                    dev->lpVtbl->SetRenderState(dev, D3DRS_SRCBLEND,         D3DBLEND_SRCALPHA);
                    dev->lpVtbl->SetRenderState(dev, D3DRS_DESTBLEND,        D3DBLEND_INVSRCALPHA);
                    dev->lpVtbl->SetRenderState(dev, D3DRS_BLENDOP,          D3DBLENDOP_ADD);
                }
                if (o && o->SetPS) o->SetPS(dev, g_ps_us);
                else dev->lpVtbl->SetPixelShader(dev, g_ps_us);

                for (i = n_levels - 1; i >= 2; --i) {
                    if (o && o->SetRT) o->SetRT(dev, 0u, g_bloom_surf[i - 1]);
                    else dev->lpVtbl->SetRenderTarget(dev, 0u, g_bloom_surf[i - 1]);
                    vp.Width  = (DWORD)g_bloom_w[i - 1];
                    vp.Height = (DWORD)g_bloom_h[i - 1];
                    if (o && o->SetViewport) o->SetViewport(dev, &vp);
                    else dev->lpVtbl->SetViewport(dev, &vp);

                    cb[0] = bloom_rad / (float)g_bloom_w[i];
                    cb[1] = bloom_rad / (float)g_bloom_h[i];
                    cb[2] = bloom_scat;
                    cb[3] = 0.0f;
                    if (o && o->SetPSCF) o->SetPSCF(dev, 0u, cb, 1u);
                    else dev->lpVtbl->SetPixelShaderConstantF(dev, 0u, cb, 1u);

                    if (o && o->SetTex) o->SetTex(dev, 0u, (IDirect3DBaseTexture9 *)g_bloom_tex[i]);
                    else dev->lpVtbl->SetTexture(dev, 0u, (IDirect3DBaseTexture9 *)g_bloom_tex[i]);
                    if (g_fs_vb)
                        hdr_draw_fs_unit(dev, o, g_bloom_w[i - 1], g_bloom_h[i - 1]);
                    else
                        hdr_draw_fs_tri(dev, o, g_bloom_w[i - 1], g_bloom_h[i - 1], 0.0f, 0.0f, 1.0f, 1.0f);
                }

                if (o && o->SetRS) o->SetRS(dev, D3DRS_ALPHABLENDENABLE, 0u);
                else dev->lpVtbl->SetRenderState(dev, D3DRS_ALPHABLENDENABLE, 0u);
            }
        }
    }

    if (prof)
        g_ts_q[tb][1]->lpVtbl->Issue(g_ts_q[tb][1], D3DISSUE_END);

    /* ---- Pass 2: Single-Pass Fused Final PostFX -> dst_surf (RT[3] / RT[2] BGRA8) ---- */
    {
        float cp[6 * 4];
        IDirect3DPixelShader9 *ps_use = g_ps_final[tm_mode] ? g_ps_final[tm_mode] : g_ps_final[HDR_TM_GT7];
        DWORD scene_flt = (src_w == dst_w && src_h == dst_h) ? D3DTEXF_POINT : D3DTEXF_LINEAR;
        float gt7_a  = hdr_clampf(tm_p1, 0.5f, 2.0f);
        float gt7_l  = hdr_clampf(g_hdr.gt7_linear_len, 0.20f, 0.90f);
        float gt7_l0 = ((1.0f - 0.22f) * gt7_l) / gt7_a;
        float gt7_S0 = 0.22f + gt7_l0;
        float gt7_S1 = 0.22f + gt7_a * gt7_l0;
        float gt7_omS1 = hdr_clampf(1.0f - gt7_S1, 1e-4f, 1.0f);
        float gt7_CP_log2e = -(gt7_a / gt7_omS1) * 1.44269504f;

        if (o && o->SetRT) o->SetRT(dev, 0u, dst_surf);
        else dev->lpVtbl->SetRenderTarget(dev, 0u, dst_surf);
        if (o && o->SetViewport) o->SetViewport(dev, &out_vp);
        else dev->lpVtbl->SetViewport(dev, &out_vp);

        /* c0: (inv_src_w, inv_src_h, eff_gamma_in, exposure) */
        cp[0]  = 1.0f / (float)src_w;
        cp[1]  = 1.0f / (float)src_h;
        cp[2]  = use_srgb ? (gamma_in * (2.4f / 2.2f)) : gamma_in;
        cp[3]  = exposure;
        /* c1: (bloom_strength, cas_peak [<=0], saturation, vibrance) */
        cp[4]  = do_bloom ? bloom_str : 0.0f;
        cp[5]  = -0.20f * cas_sharp;
        cp[6]  = sat;
        cp[7]  = vib;
        /* c2: (contrast, vignette_strength, dither_str, tm_p1) */
        cp[8]  = contrast;
        cp[9]  = vig_str;
        cp[10] = dith_str;
        cp[11] = tm_p1;
        /* c3: (dst_w, dst_h, inv_gamma_out, use_srgb_oetf) */
        cp[12] = (float)dst_w;
        cp[13] = (float)dst_h;
        cp[14] = inv_gout;
        cp[15] = use_srgb ? 1.0f : 0.0f;
        /* c4: (tint_r, tint_g, tint_b, gt7_chroma_desat) */
        cp[16] = hdr_clampf(g_hdr.tint_r, 0.2f, 2.0f);
        cp[17] = hdr_clampf(g_hdr.tint_g, 0.2f, 2.0f);
        cp[18] = hdr_clampf(g_hdr.tint_b, 0.2f, 2.0f);
        cp[19] = gt7_desat;
        /* c5: (shadow_lift, gt7_S0, gt7_one_minus_S1, gt7_CP_log2e) */
        cp[20] = shadow_lift;
        cp[21] = gt7_S0;
        cp[22] = gt7_omS1;
        cp[23] = gt7_CP_log2e;

        if (o && o->SetPSCF) o->SetPSCF(dev, 0u, cp, 6u);
        else dev->lpVtbl->SetPixelShaderConstantF(dev, 0u, cp, 6u);

        hdr_set_sampler(dev, o, 0u, src_tex, scene_flt);
        hdr_set_sampler(dev, o, 1u,
                        do_bloom ? (IDirect3DBaseTexture9 *)(n_levels >= 2 ? g_bloom_tex[1] : g_bloom_tex[0]) : src_tex,
                        D3DTEXF_LINEAR);
        if (o && o->SetPS) o->SetPS(dev, ps_use);
        else dev->lpVtbl->SetPixelShader(dev, ps_use);

        if (g_fs_vb && out_u0 == 0.0f && out_v0 == 0.0f && out_u1 == 1.0f && out_v1 == 1.0f)
            hdr_draw_fs_unit(dev, o, (int)out_vp.Width, (int)out_vp.Height);
        else
            hdr_draw_fs_tri(dev, o, (int)out_vp.Width, (int)out_vp.Height, out_u0, out_v0, out_u1, out_v1);
    }

    if (prof) {
        g_ts_q[tb][2]->lpVtbl->Issue(g_ts_q[tb][2], D3DISSUE_END);
        g_ts_disj[tb]->lpVtbl->Issue(g_ts_disj[tb], D3DISSUE_END);
        g_ts_valid[tb] = 1;
        g_ts_bank ^= 1;
    }

    hdr_restore_state(dev, o, &st);

    QueryPerformanceCounter(&t1);
    g_hdr.stat_active_mode = (int32_t)d3d_scene_pipe_cur_mode();
    g_hdr.stat_src_w = src_w;
    g_hdr.stat_src_h = src_h;
    g_hdr.stat_dst_w = dst_w;
    g_hdr.stat_dst_h = dst_h;
    g_hdr.stat_frames++;
    if (g_qpc_freq.QuadPart > 0) {
        g_hdr.stat_cpu_us =
            (uint32_t)(((t1.QuadPart - t0.QuadPart) * 1000000LL) / g_qpc_freq.QuadPart);
    }
    return 1;
}

/* ---- Mode A (Native / 2P) Scene Wrapper ---- */
static char hdr_pipe_wrap_native_view(int view_idx, d3d_pfn_draw_view_t fn_orig)
{
    void *ksg_dev;
    IDirect3DDevice9 *rawdev;
    const d3d_hub_orig_t *o;
    uint32_t *cur, *cached;
    void *orig_rt, *orig_ds;
    IDirect3DSurface9 *orig_rt_raw, *orig_ds_raw;
    int w, h;
    void *sc_tex = NULL, *sc_surf = NULL;
    char ret;

    if (!g_hdr.live_enable || !g_va.d3d.dat_dx9dev_ptr)
        return fn_orig(view_idx);

    ksg_dev = *(void **)(uintptr_t)g_va.d3d.dat_dx9dev_ptr;
    if (!sm5_is_valid_ptr(ksg_dev) || !gfx_hdr_probe_fp16(ksg_dev))
        return fn_orig(view_idx);

    rawdev = *(IDirect3DDevice9 **)((char *)ksg_dev + 0xF8);
    cur    = *(uint32_t **)((char *)ksg_dev + 0x7C);
    cached = *(uint32_t **)((char *)ksg_dev + 0x80);
    if (!sm5_is_valid_ptr(rawdev) || !sm5_is_valid_ptr(cur) || !sm5_is_valid_ptr(cached) || cur[1] < 1u)
        return fn_orig(view_idx);

    orig_ds = (void *)(uintptr_t)cur[2];
    orig_rt = (void *)(uintptr_t)cur[3];
    if (!sm5_is_valid_ptr(orig_rt) || !sm5_is_valid_ptr(orig_ds))
        return fn_orig(view_idx);

    orig_rt_raw = *(IDirect3DSurface9 **)((char *)orig_rt + 8);
    orig_ds_raw = *(IDirect3DSurface9 **)((char *)orig_ds + 8);
    w = (int)*(const uint32_t *)((const char *)orig_rt + 0x18);
    h = (int)*(const uint32_t *)((const char *)orig_rt + 0x1C);
    if (!sm5_is_valid_ptr(orig_rt_raw) || !sm5_is_valid_ptr(orig_ds_raw) || w <= 0 || h <= 0)
        return fn_orig(view_idx);

    if (!gfx_hdr_acquire_scene_rt(rawdev, w, h, &sc_tex, &sc_surf))
        return fn_orig(view_idx);

    o = d3d_hub_orig();

    /* Clone native 68B CDX9Surface wrapper -> redirect RT0 to FP16 scene_hdr */
    memcpy(g_native_wrap, orig_rt, 68);
    *(uint32_t *)(g_native_wrap + 4) = 0x10000u;
    *(void **)(g_native_wrap + 8)    = sc_surf;

    cur[3] = (uint32_t)(uintptr_t)g_native_wrap;
    *(void **)((char *)ksg_dev + 8) = (void *)g_native_wrap;
    cached[3] = cur[3];

    if (o && o->SetRT) o->SetRT(rawdev, 0u, sc_surf);
    else rawdev->lpVtbl->SetRenderTarget(rawdev, 0u, (IDirect3DSurface9 *)sc_surf);
    if (o && o->Clear) o->Clear(rawdev, 0u, NULL, D3DCLEAR_TARGET, 0xFF323232u, 1.0f, 0u);
    else rawdev->lpVtbl->Clear(rawdev, 0u, NULL, D3DCLEAR_TARGET, 0xFF323232u, 1.0f, 0u);

    *((unsigned char *)ksg_dev + 0x90) = 0;
    *((unsigned char *)ksg_dev + 0x91) = 0;

    g_native_active_tex  = (IDirect3DTexture9 *)sc_tex;
    g_native_active_surf = (IDirect3DSurface9 *)sc_surf;
    g_native_active_w    = w;
    g_native_active_h    = h;

    ret = fn_orig(view_idx);

    if (g_va.gfx.fn_flush_prim_batch && *(uint32_t *)((char *)ksg_dev + 0xC0) != 0u)
        ((pfn_hdr_flush_batch_t)(uintptr_t)g_va.gfx.fn_flush_prim_batch)(ksg_dev);

    g_native_active_tex  = NULL;
    g_native_active_surf = NULL;

    /* Run unified 6-level FP16 Bloom + CAS + Tonemap + IGN directly into orig_rt_raw */
    gfx_hdr_run_postfx(rawdev, sc_tex, w, h, orig_rt_raw, w, h, view_idx);

    /* Restore game RT stack & raw bindings cleanly */
    cur[2] = (uint32_t)(uintptr_t)orig_ds;
    cur[3] = (uint32_t)(uintptr_t)orig_rt;
    *(void **)((char *)ksg_dev + 8) = orig_rt;
    cached[2] = cur[2];
    cached[3] = cur[3];
    if (o && o->SetDS) o->SetDS(rawdev, NULL);
    else rawdev->lpVtbl->SetDepthStencilSurface(rawdev, NULL);
    if (o && o->SetRT) o->SetRT(rawdev, 0u, orig_rt_raw);
    else rawdev->lpVtbl->SetRenderTarget(rawdev, 0u, orig_rt_raw);
    if (o && o->SetDS) o->SetDS(rawdev, orig_ds_raw);
    else rawdev->lpVtbl->SetDepthStencilSurface(rawdev, orig_ds_raw);
    *((unsigned char *)ksg_dev + 0x90) = 0;
    *((unsigned char *)ksg_dev + 0x91) = 0;

    return ret;
}

/* ---- Cross-Format StretchRect Fallback (Mode A FP16 -> RT[0] BGRA8) ---- */
static int hdr_pipe_stretch_fallback(void *ksg_dev, int idx, const RECT *src_rect,
                                     void *dst_wrap, const RECT *dst_rect, int *out_ret)
{
    uint32_t *cur;
    void *src_wrap = NULL;
    IDirect3DDevice9 *rawdev;
    IDirect3DSurface9 *src_surf, *dst_surf;
    int dst_w, dst_h;

    if (!g_native_active_surf || !g_native_active_tex || !sm5_is_valid_ptr(ksg_dev) || !sm5_is_valid_ptr(dst_wrap))
        return 0;

    cur = *(uint32_t **)((char *)ksg_dev + 0x7C);
    if (sm5_is_valid_ptr(cur) && idx >= 0 && idx < (int)cur[1])
        src_wrap = (void *)(uintptr_t)cur[3 + idx];
    if (!sm5_is_valid_ptr(src_wrap))
        return 0;

    src_surf = *(IDirect3DSurface9 **)((char *)src_wrap + 8);
    if (src_surf != g_native_active_surf)
        return 0;

    if (g_va.gfx.fn_flush_prim_batch && *(uint32_t *)((char *)ksg_dev + 0xC0) != 0u)
        ((pfn_hdr_flush_batch_t)(uintptr_t)g_va.gfx.fn_flush_prim_batch)(ksg_dev);

    rawdev   = *(IDirect3DDevice9 **)((char *)ksg_dev + 0xF8);
    dst_surf = *(IDirect3DSurface9 **)((char *)dst_wrap + 8);
    dst_w    = (int)*(const uint32_t *)((const char *)dst_wrap + 0x18);
    dst_h    = (int)*(const uint32_t *)((const char *)dst_wrap + 0x1C);
    if (!sm5_is_valid_ptr(rawdev) || !sm5_is_valid_ptr(dst_surf) || dst_w <= 0 || dst_h <= 0)
        return 0;

    if (gfx_hdr_blit_to_ldr(rawdev, g_native_active_tex, g_native_active_w, g_native_active_h,
                            src_rect, dst_surf, dst_w, dst_h, dst_rect, 1)) {
        if (out_ret) *out_ret = 0; /* S_OK */
        return 1;
    }
    return 0;
}

/* ---- Pre-PostFX Frame-Boundary Callback (1P / 2P) ---- */
static void hdr_on_pre_postfx(void *p_postfx_ctrl, int view_idx)
{
    unsigned char *pfx = (unsigned char *)p_postfx_ctrl;
    unsigned char *slot0;
    uint8_t cur_en, cur_flag;
    int v;

    if (!sm5_is_valid_ptr(pfx) || view_idx < 0 || view_idx > 1)
        return;
    v = view_idx;

    /* RSG_PostFxController_R::a_slots[v][0] is at +0x58 + v * 0x48 (stride 12B) */
    slot0    = pfx + 0x58 + v * 0x48;
    cur_en   = slot0[0];
    cur_flag = slot0[1];

    if (cur_en != 0u)
        g_game_wanted_bloom[v] = 1;
    else if (cur_flag == 0u && !g_we_suppressed_bloom[v])
        g_game_wanted_bloom[v] = 0;

    g_snap_bloom_en[v]   = (cur_en != 0u || cur_flag != 0u || g_game_wanted_bloom[v]) ? 1 : 0;
    g_snap_p1[v]         = *(const float *)(pfx + 0x1C);
    g_snap_p2[v]         = *(const float *)(pfx + 0x20);
    g_snap_p3[v]         = *(const float *)(pfx + 0x24);
    g_snap_p4[v]         = *(const float *)(pfx + 0x28);
    g_snap_flash_tick[v] = *(const int32_t *)(pfx + 0x54);

    if (v == 0) {
        g_hdr.stat_game_bloom_en   = g_snap_bloom_en[0];
        g_hdr.stat_game_flash_tick = g_snap_flash_tick[0];
        g_hdr.stat_game_p1         = g_snap_p1[0];
        g_hdr.stat_game_p2         = g_snap_p2[0];
        g_hdr.stat_game_p3         = g_snap_p3[0];
        g_hdr.stat_game_p4         = g_snap_p4[0];
    }

    if (g_hdr.live_enable && g_hdr.replace_bloom && gfx_hdr_probe_fp16(NULL)) {
        if (slot0[0] != 0u)
            slot0[0] = 0u;
        g_we_suppressed_bloom[v] = 1;
        g_hdr.stat_bloom_suppressed++;
    } else if (g_we_suppressed_bloom[v]) {
        /* Live toggle OFF: restore vanilla BloomStar atomically on this frame boundary */
        slot0[0] = (uint8_t)(g_game_wanted_bloom[v] ? 1u : 0u);
        g_we_suppressed_bloom[v] = 0;
    }
}

/* ---- D3D Hub Lifecycle Callbacks ---- */
static void hdr_on_device_created(void *ksg_dev, void *rawdev)
{
    (void)rawdev;
    g_fp16_probed = 0;
    gfx_hdr_probe_fp16(ksg_dev);
}

static void hdr_on_pre_reset(void *ksg_dev, int b_full)
{
    (void)ksg_dev;
    (void)b_full;
    hdr_release_all("pre-reset", 1);
}

static void hdr_on_rt_release(void *rt_chain)
{
    (void)rt_chain;
    hdr_release_all("rt-release", 0);
}

/* ---- Parameter Registry ---- */
static const char *const k_follow_bloom_names[] = { "Manual", "Renbu Boost", "Stage Gate" };
static const int         k_follow_bloom_vals[]  = { 0, 1, 2 };

static const sm5_param_t k_hdr_params[] = {
    { "HDR", "Enable", "SM5GFX_HDR", "Enable FP16 HDR Pipeline",
      "Master boot switch for FP16 HDR scene target, physical bloom, tonemap, and CAS",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_EXPERIMENTAL, &g_hdr.boot_enable, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "HDR", "LiveEnable", NULL, "HDR Live Toggle",
      "Toggle FP16 HDR PostFX on/off at runtime for instant A/B comparison",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hdr.live_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "ReplaceBloom", "SM5GFX_HDR_REPLACE_BLOOM", "Replace Vanilla Bloom",
      "Suppress legacy 8-bit CPostEffectBloomStar when HDR is active",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hdr.replace_bloom, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "Tonemap", "SM5GFX_HDR_TONEMAP", "Tonemap Operator",
      "HDR to LDR tonemap curve (bypass / gt7 / agx / aces / neutral)",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hdr.tonemap_mode, 0,
      1.0, 0.0, 4.0, 1.0, NULL, k_tonemap_names, HDR_TM_COUNT, "HDR.Enable", NULL, NULL },
    { "HDR", "Gt7LinearLen", "SM5GFX_HDR_GT7_LIN", "GT7 Linear Section Length",
      "GT7/Uchimura linear section length before shoulder rolloff",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.gt7_linear_len, 0,
      0.72, 0.20, 0.90, 0.02, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "Gt7Desat", "SM5GFX_HDR_GT7_DESAT", "GT7 Highlight Desaturation",
      "GT7 highlight chroma desaturation blend (0 = vivid, 1 = natural rolloff)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.gt7_desat, 0,
      1.00, 0.00, 1.00, 0.02, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "BloomEnable", "SM5GFX_HDR_BLOOM", "Enable Physical Bloom",
      "Enable 6-level Jimenez/Karis physical FP16 bloom",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hdr.bloom_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "BloomLevels", "SM5GFX_HDR_BLOOM_LEVELS", "Bloom Mip Levels",
      "Number of half-resolution FP16 bloom mip levels (1..6)",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.bloom_levels, 0,
      4.0, 1.0, 6.0, 1.0, NULL, NULL, 0, "HDR.BloomEnable", NULL, NULL },
    { "HDR", "FollowGameBloom", "SM5GFX_HDR_FOLLOW_GAME", "Follow Game Bloom",
      "0 = manual, 1 = add Renbu flash boost, 2 = gate by stage bloom flag",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.follow_game_bloom, 0,
      1.0, 0.0, 2.0, 1.0, NULL, k_follow_bloom_names, 3, "HDR.BloomEnable", NULL, NULL, k_follow_bloom_vals },
    { "HDR", "GammaIn", "SM5GFX_HDR_GAMMA_IN", "Input Gamma",
      "Input EOTF gamma (2.20 = exact IEC 61966-2-1 sRGB round-trip)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.gamma_in, 0,
      2.20, 1.00, 3.00, 0.05, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "Exposure", "SM5GFX_HDR_EXPOSURE", "Exposure",
      "Linear scene exposure multiplier before tonemapping",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hdr.exposure, 0,
      1.20, 0.05, 8.00, 0.05, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "BloomThreshold", "SM5GFX_HDR_BLOOM_TH", "Bloom Threshold",
      "Linear luminance threshold for bloom prefilter",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hdr.bloom_threshold, 0,
      0.14, 0.00, 16.00, 0.02, NULL, NULL, 0, "HDR.BloomEnable", NULL, NULL },
    { "HDR", "BloomSoftKnee", "SM5GFX_HDR_BLOOM_KNEE", "Bloom Soft Knee",
      "Soft-knee transition ratio around bloom threshold",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.bloom_soft_knee, 0,
      0.90, 0.00, 1.00, 0.05, NULL, NULL, 0, "HDR.BloomEnable", NULL, NULL },
    { "HDR", "BloomStrength", "SM5GFX_HDR_BLOOM_STR", "Bloom Strength",
      "Final physical bloom composite intensity",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hdr.bloom_strength, 0,
      1.50, 0.00, 4.00, 0.05, NULL, NULL, 0, "HDR.BloomEnable", NULL, NULL },
    { "HDR", "BloomScatter", "SM5GFX_HDR_BLOOM_SCAT", "Bloom Scatter",
      "Per-level tent upsample scatter factor",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.bloom_scatter, 0,
      0.56, 0.10, 0.98, 0.02, NULL, NULL, 0, "HDR.BloomEnable", NULL, NULL },
    { "HDR", "BloomRadius", "SM5GFX_HDR_BLOOM_RAD", "Bloom Radius",
      "3x3 tent filter radius in texels",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.bloom_radius, 0,
      1.15, 0.25, 3.00, 0.05, NULL, NULL, 0, "HDR.BloomEnable", NULL, NULL },
    { "HDR", "BloomClamp", "SM5GFX_HDR_BLOOM_CLAMP", "Bloom Clamp",
      "Maximum linear spike clamp in bloom prefilter",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.bloom_clamp, 0,
      20.0, 1.0, 256.0, 1.0, NULL, NULL, 0, "HDR.BloomEnable", NULL, NULL },
    { "HDR", "BloomFlashBoost", NULL, "Renbu Flash Bloom Boost",
      "Additional bloom intensity at peak Renbu/Musou flash",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.bloom_flash_boost, 0,
      0.60, 0.00, 2.00, 0.05, NULL, NULL, 0, "HDR.BloomEnable", NULL, NULL },
    { "HDR", "CasSharpness", "SM5GFX_HDR_CAS", "CAS Sharpness",
      "AMD FidelityFX Contrast Adaptive Sharpening intensity (0..1)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hdr.cas_sharpness, 0,
      0.20, 0.00, 1.00, 0.05, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "Saturation", "SM5GFX_HDR_SAT", "Saturation",
      "Perceptual post-tonemap saturation multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hdr.saturation, 0,
      1.04, 0.00, 2.50, 0.02, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "Vibrance", "SM5GFX_HDR_VIB", "Vibrance",
      "Low-saturation color vibrance boost",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hdr.vibrance, 0,
      0.06, -1.00, 1.50, 0.02, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "Contrast", "SM5GFX_HDR_CONTRAST", "Contrast",
      "Mid-grey linear contrast multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hdr.contrast, 0,
      1.00, 0.50, 2.00, 0.02, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "TonemapParam1", NULL, "Tonemap Slope / Punch",
      "GT7 contrast slope or AgX punch power",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.tm_param1, 0,
      1.00, 0.50, 2.00, 0.05, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "Vignette", "SM5GFX_HDR_VIGNETTE", "Vignette",
      "Subtle lens edge darkening (0 = off)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hdr.vignette_strength, 0,
      0.00, 0.00, 1.50, 0.05, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "Dither", "SM5GFX_HDR_DITHER", "IGN Dither",
      "Interleaved Gradient Noise 1/255 output dithering amplitude",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.dither_strength, 0,
      1.00, 0.00, 4.00, 0.10, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "UseSrgbOetf", NULL, "Exact sRGB OETF",
      "1 = exact IEC 61966-2-1 sRGB OETF, 0 = pure power-law GammaOut",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.use_srgb_oetf, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "GammaOut", NULL, "Output Gamma",
      "Custom OETF gamma when UseSrgbOetf = 0",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.gamma_out, 0,
      2.20, 1.00, 3.00, 0.05, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "TintR", NULL, "White Balance R",
      "Red channel white-balance multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.tint_r, 0,
      1.00, 0.20, 2.00, 0.02, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "TintG", NULL, "White Balance G",
      "Green channel white-balance multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.tint_g, 0,
      1.00, 0.20, 2.00, 0.02, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "TintB", NULL, "White Balance B",
      "Blue channel white-balance multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.tint_b, 0,
      1.00, 0.20, 2.00, 0.02, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "ShadowLift", "SM5GFX_HDR_SHADOW_LIFT", "Shadow Lift",
      "Black-floor-preserving backlit shadow recovery (0..2)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hdr.shadow_lift, 0,
      0.00, 0.00, 2.00, 0.05, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
    { "HDR", "ProfileGpu", "SM5GFX_HDR_PROFILE", "GPU Timestamp Profiler",
      "Enable D3D9 GPU timestamp queries for bloom & final passes (debug)",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hdr.profile_gpu, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "HDR.Enable", NULL, NULL },
};

void gfx_hdr_register_params(void)
{
    sm5_param_register_list(k_hdr_params, SM5_ARRAY_LEN(k_hdr_params));
}

int gfx_hdr_install(void)
{
    d3d_hub_lifecycle_t lc;
    d3d_pipe_hdr_hooks_t hh;
    gfx_msaa_hdr_bridge_t bridge;

    if (g_hdr_booted)
        return 1;

    QueryPerformanceFrequency(&g_qpc_freq);

    if (!g_hdr.boot_enable) {
        g_hdr.live_enable = 0;
        SM5_LOGI("hdr", "disabled (HDR.Enable=0)");
        return 0;
    }

    if (!d3d_scene_pipe_is_active() || !d3d_hub_is_active()) {
        SM5_LOGI("hdr", "skipped (requires d3d_hub + d3d_scene_pipe)");
        g_hdr.live_enable = 0;
        return 0;
    }

    if (!g_va.d3d.dat_dx9dev_ptr) {
        SM5_LOGI("hdr", "skipped (dat_dx9dev_ptr VA unavailable)");
        g_hdr.live_enable = 0;
        return 0;
    }

    memset(&lc, 0, sizeof(lc));
    lc.name                = "postfx_hdr";
    lc.on_device_created   = hdr_on_device_created;
    lc.on_pre_reset        = hdr_on_pre_reset;
    lc.on_rt_chain_release = hdr_on_rt_release;
    d3d_hub_reg_lifecycle(&lc);

    memset(&hh, 0, sizeof(hh));
    hh.name                  = "postfx_hdr";
    hh.wrap_native_view      = hdr_pipe_wrap_native_view;
    hh.stretch_rect_fallback = hdr_pipe_stretch_fallback;
    d3d_scene_pipe_reg_hdr(&hh);

    if (!d3d_scene_pipe_reg_pre_postfx(hdr_on_pre_postfx)) {
        SM5_LOGI("hdr", "WARNING failed to arm pre-PostFX hook (vanilla BloomStar not suppressed)");
        g_hdr.replace_bloom = 0;
    }

    memset(&bridge, 0, sizeof(bridge));
    bridge.want_fp16        = gfx_hdr_want_fp16;
    bridge.acquire_scene_rt = gfx_hdr_acquire_scene_rt;
    bridge.blit_to_ldr      = gfx_hdr_blit_to_ldr;
    bridge.run_postfx       = gfx_hdr_run_postfx;
    gfx_msaa_set_hdr_bridge(&bridge);

    g_hdr_booted = 1;
    SM5_LOGI("hdr", "active (tm=%s lin=%.2f desat=%.2f bloom=%d/%dlvl str=%.2f th=%.2f knee=%.2f scat=%.2f cas=%.2f exp=%.2f repl_old=%d)",
            k_tonemap_names[hdr_clampi(g_hdr.tonemap_mode, 0, HDR_TM_COUNT - 1)],
            (double)g_hdr.gt7_linear_len, (double)g_hdr.gt7_desat,
            g_hdr.bloom_enable, g_hdr.bloom_levels,
            (double)g_hdr.bloom_strength, (double)g_hdr.bloom_threshold,
            (double)g_hdr.bloom_soft_knee, (double)g_hdr.bloom_scatter,
            (double)g_hdr.cas_sharpness, (double)g_hdr.exposure,
            g_hdr.replace_bloom);
    return 1;
}

void gfx_hdr_shutdown(int proc_term)
{
    gfx_msaa_set_hdr_bridge(NULL);
    if (!proc_term)
        hdr_release_all("shutdown", 1);
    g_hdr_booted = 0;
}

int gfx_hdr_is_active(void)
{
    return g_hdr_booted;
}

int gfx_hdr_want_fp16(void)
{
    if (!g_hdr_booted || !g_hdr.live_enable)
        return 0;
    return gfx_hdr_probe_fp16(NULL);
}
