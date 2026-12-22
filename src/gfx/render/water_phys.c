/* ============================================================================
 * water_phys.c - Physical Water Pipeline (SWATER: Water_3_0 & WaterNS_3_0)
 *
 * Architecture:
 *   - Subscribes to d3d_scene_pipe_reg_opaque_split() strictly AFTER
 *     lighting_gtao and BEFORE native DrawPostOpaqueWaterAndFadePasses_S265.
 *   - Zero-cost non-water fast skip: reads p_scene->a_oplw_slot_count[view].
 *     When 0, returns immediately with zero GPU passes and zero VRAM allocation.
 *   - Captures:
 *       s11 (T_opaque_water): hardware StretchRect copy/MSAA-resolve of RT0
 *           (matches active RT0 format: A8R8G8B8 in SDR, A16B16G16R16F in HDR).
 *       s12 (T_depth_full)  : hazard-free R32F linear opaque depth from RT[5]
 *           INTZ (or reuses lighting_gtao half-res R32F depth at 0 ms when
 *           DepthHalf=1).
 *       s13 (T_depth_half)  : zero-cost reuse of gfx_lighting_get_half_depth_tex()
 *           when Lighting is active, or lightweight 4-tap fallback downsample.
 *   - Registers a multi-module matched-pair resolver on d3d_hub for:
 *       Water_3_0.g1s   (VS 0xE9B1FE3A + PS 0x53A40F31) [Shadowed + Cascade PCF]
 *       WaterNS_3_0.g1s (VS 0xE87C3424 + PS 0xEBAA02EE) [Non-Shadowed]
 *     leaving stock game shader handles untouched.
 * ============================================================================ */
#include "gfx/render/water_phys.h"
#include "gfx/render/depth_intz.h"
#include "gfx/render/aa_msaa.h"
#include "gfx/render/postfx_hdr.h"
#include "gfx/render/lighting_gtao.h"
#include "gfx/shadow/shadow_cascade.h"
#include "gfx/stage_profile.h"
#include "d3d/d3d_hub.h"
#include "d3d/d3d_scene_pipe.h"
#include "addr/sm5_va.h"
#include "addr/sm5_offsets.h"
#include "core/sm5_log.h"
#include "core/sm5_param.h"
#include "compiled/p3_water_shaders.h"

#include <d3d9.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define WTR_HANDLE_CAP  32u
#define WTR_DEBUG_COUNT 9

typedef void (__thiscall *pfn_wtr_flush_batch_t)(void *ksg_dev);

/* ---- Runtime Configuration & Read-Only Telemetry ---- */
typedef struct wtr_cfg_s {
    int32_t  boot_enable;
    int32_t  live_enable;
    int32_t  ssr_enable;
    int32_t  refract_enable;
    int32_t  foam_enable;
    int32_t  copy_scale;
    int32_t  depth_half;
    int32_t  debug_view;
    int32_t  profile_gpu;
    int32_t  temporal_jitter;

    /* Optical, refraction, foam & specular knobs */
    float    refract_str;
    float    clarity_absorb;
    float    shore_feather_cm;
    float    normal_scale;
    float    fresnel_f0;
    float    refl_boost;
    float    wave_detail_str;
    float    foam_str;
    float    foam_width_cm;
    float    caustics_str;
    float    sss_str;
    float    ggx_spec_scale;
    float    ggx_rough_sharp;
    float    spec_clamp_sdr;

    /* In-shader water SSR knobs */
    float    ssr_str;
    float    ssr_max_dist;
    float    ssr_thickness;
    float    ssr_normal_damp;
    float    ssr_fade_end;
    int32_t  ssr_steps;

    /* Read-only live telemetry */
    uint32_t stat_vs_mapped;
    uint32_t stat_ps_mapped;
    uint32_t stat_water_binds;
    uint32_t stat_splits_run;
    uint32_t stat_splits_skipped;
    uint32_t stat_p2_depth_reused;
    uint32_t stat_resets;
    int32_t  stat_opq_w;
    int32_t  stat_opq_h;
    int32_t  stat_last_batches;
    uint32_t stat_gpu_copy_us;
    uint32_t stat_gpu_depth_us;
    uint32_t stat_gpu_total_us;
    int32_t  stat_last_hr;
} wtr_cfg_t;

/* Built-in defaults aligned 1:1 with shipping profile */
static wtr_cfg_t g_wtr = {
    1,          /* boot_enable */
    1,          /* live_enable */
    1,          /* ssr_enable */
    1,          /* refract_enable */
    1,          /* foam_enable */
    1,          /* copy_scale (1=full-res, 2=half-res) */
    1,          /* depth_half (shipping default: 1 = 0ms lighting half-depth reuse) */
    0,          /* debug_view */
    0,          /* profile_gpu */
    1,          /* temporal_jitter */

    0.032f,     /* refract_str */
    2.00f,      /* clarity_absorb (shipping default: 2.00; stage_profile overrides when active) */
    22.0f,      /* shore_feather_cm */
    1.05f,      /* normal_scale */
    0.028f,     /* fresnel_f0 */
    1.05f,      /* refl_boost */
    0.28f,      /* wave_detail_str */
    0.10f,      /* foam_str (shipping default: 0.10) */
    42.0f,      /* foam_width_cm */
    0.35f,      /* caustics_str */
    0.38f,      /* sss_str */
    0.75f,      /* ggx_spec_scale */
    0.045f,     /* ggx_rough_sharp */
    1.65f,      /* spec_clamp_sdr */

    0.92f,      /* ssr_str */
    30000.0f,   /* ssr_max_dist (shipping default: 30000.0) */
    48.0f,      /* ssr_thickness */
    0.30f,      /* ssr_normal_damp (shipping default: 0.30) */
    60000.0f,   /* ssr_fade_end (shipping default: 60000.0) */
    14,         /* ssr_steps */

    0u, 0u, 0u, 0u, 0u, 0u, 0u,
    0, 0, 0, 0u, 0u, 0u, 0
};

static const char *const k_wtr_debug_names[WTR_DEBUG_COUNT] = {
    "final", "depth", "refract", "ssr", "planar", "fresnel", "foam", "normal", "shadow"
};

/* ---- Handle Tracking Tables (orig D3D9 shader -> water kind: 1=Shadowed, 2=NS) ---- */
typedef struct wtr_handle_ent_s {
    void    *orig_sh;
    uint8_t  kind; /* 1=Water_3_0 (shadowed), 2=WaterNS_3_0 (non-shadowed) */
} wtr_handle_ent_t;

typedef struct wtr_fs_vtx_s {
    float x, y;
    float u, v;
} wtr_fs_vtx_t;

static int               g_wtr_booted       = 0;
static IDirect3DDevice9 *g_wtr_dev          = NULL;
static LARGE_INTEGER     g_wtr_qpc_freq;
static LARGE_INTEGER     g_wtr_qpc_t0;
static uint32_t          g_wtr_frame_cnt    = 0u;
static int               g_wtr_logged_first = 0;

/* Tracked game handles */
static wtr_handle_ent_t g_vs_handles[WTR_HANDLE_CAP];
static wtr_handle_ent_t g_ps_handles[WTR_HANDLE_CAP];
static void            *g_vs_mru_key = NULL;
static uint8_t          g_vs_mru_k   = 0u;
static void            *g_ps_mru_key = NULL;
static uint8_t          g_ps_mru_k   = 0u;

/* Owned compiled water & helper shaders */
static IDirect3DVertexShader9      *g_vs_sh       = NULL;
static IDirect3DVertexShader9      *g_vs_ns       = NULL;
static IDirect3DPixelShader9       *g_ps_sh_prod  = NULL;
static IDirect3DPixelShader9       *g_ps_sh_dbg   = NULL;
static IDirect3DPixelShader9       *g_ps_ns_prod  = NULL;
static IDirect3DPixelShader9       *g_ps_ns_dbg   = NULL;

static IDirect3DVertexDeclaration9 *g_fs_vdecl    = NULL;
static IDirect3DVertexBuffer9      *g_fs_vb       = NULL;
static IDirect3DVertexShader9      *g_fs_vs       = NULL;
static IDirect3DPixelShader9       *g_fs_ps_dlin  = NULL;
static IDirect3DPixelShader9       *g_fs_ps_dhalf = NULL;

/* Owned D3DPOOL_DEFAULT render targets (lazily allocated ONLY when water is visible) */
static IDirect3DTexture9 *g_opq_tex    = NULL;
static IDirect3DSurface9 *g_opq_surf   = NULL;
static int                g_opq_w = 0, g_opq_h = 0;
static D3DFORMAT          g_opq_fmt    = D3DFMT_UNKNOWN;

static IDirect3DTexture9 *g_dfull_tex  = NULL;
static IDirect3DSurface9 *g_dfull_surf = NULL;
static int                g_dfull_w = 0, g_dfull_h = 0;

static IDirect3DTexture9 *g_dhalf_tex  = NULL;
static IDirect3DSurface9 *g_dhalf_surf = NULL;
static int                g_dhalf_w = 0, g_dhalf_h = 0;

/* Per-view captured bindings & precomputed PS constants (c48..c63) */
static int                g_view_opq_valid = 0;
static int                g_view_bound_ok  = 0;
static int                g_consts_dirty   = 1;
static int                g_s11_13_dirty   = 1;
static IDirect3DTexture9 *g_bind_s11       = NULL;
static IDirect3DTexture9 *g_bind_s12       = NULL;
static IDirect3DTexture9 *g_bind_s13       = NULL;
static float              g_view_consts[64]; /* 16 x float4 -> c48..c63 */

/* Caps & GPU timestamp queries (double-buffered, 3 stamps: start, post-copy, post-depth) */
static int              g_caps_probed = 0;
static int              g_r32f_ok     = 0;
static IDirect3DQuery9 *g_ts_freq     = NULL;
static IDirect3DQuery9 *g_ts_disj[2]  = { NULL, NULL };
static IDirect3DQuery9 *g_ts_q[2][3]  = { { NULL }, { NULL } };
static int              g_ts_valid[2] = { 0, 0 };
static int              g_ts_bank     = 0;

/* ---- Utilities ---- */
static void wtr_safe_release(void **pp)
{
    if (pp && *pp) {
        IUnknown *u = (IUnknown *)(*pp);
        *pp = NULL;
        u->lpVtbl->Release(u);
    }
}

static float wtr_clampf(float x, float lo, float hi)
{
    if (!(x >= lo)) return lo;
    if (x > hi)     return hi;
    return x;
}

static int wtr_finite3(const float *p)
{
    return (isfinite(p[0]) && isfinite(p[1]) && isfinite(p[2])) ? 1 : 0;
}

static int wtr_ts_bank_ready(int bank)
{
    int k;
    if (!g_ts_freq || !g_ts_disj[bank])
        return 0;
    for (k = 0; k < 3; ++k) {
        if (!g_ts_q[bank][k])
            return 0;
    }
    return 1;
}

/* ---- Handle Table Helpers ---- */
static uint8_t wtr_tbl_find(const wtr_handle_ent_t *tbl, void *sh)
{
    uint32_t i;
    if (!sh) return 0u;
    for (i = 0u; i < WTR_HANDLE_CAP; ++i) {
        if (tbl[i].orig_sh == sh)
            return tbl[i].kind;
    }
    return 0u;
}

static void wtr_tbl_upsert(wtr_handle_ent_t *tbl, void *sh, uint8_t kind, uint32_t *stat_cnt)
{
    uint32_t i;
    int empty = -1;
    if (!sh) return;
    for (i = 0u; i < WTR_HANDLE_CAP; ++i) {
        if (tbl[i].orig_sh == sh) {
            if (kind == 0u) {
                tbl[i].orig_sh = NULL;
                tbl[i].kind    = 0u;
                if (stat_cnt && *stat_cnt > 0u) (*stat_cnt)--;
            } else {
                tbl[i].kind = kind;
            }
            return;
        }
        if (empty < 0 && tbl[i].orig_sh == NULL)
            empty = (int)i;
    }
    if (kind == 0u)
        return;
    if (empty < 0)
        empty = 0;
    else if (stat_cnt)
        (*stat_cnt)++;
    tbl[empty].orig_sh = sh;
    tbl[empty].kind    = kind;
}

/* ---- D3D9 Resource Lifecycle ---- */
static void wtr_unbind_samplers(void *rawdev, const d3d_hub_orig_t *o)
{
    if (sm5_is_valid_ptr(rawdev) && o && o->SetTex) {
        o->SetTex(rawdev, 11u, NULL);
        o->SetTex(rawdev, 12u, NULL);
        o->SetTex(rawdev, 13u, NULL);
    }
    g_s11_13_dirty = 1;
}

static void wtr_release_rts(void)
{
    wtr_safe_release((void **)&g_opq_surf);
    wtr_safe_release((void **)&g_opq_tex);
    wtr_safe_release((void **)&g_dfull_surf);
    wtr_safe_release((void **)&g_dfull_tex);
    wtr_safe_release((void **)&g_dhalf_surf);
    wtr_safe_release((void **)&g_dhalf_tex);
    g_opq_w = g_opq_h = 0;
    g_opq_fmt = D3DFMT_UNKNOWN;
    g_dfull_w = g_dfull_h = 0;
    g_dhalf_w = g_dhalf_h = 0;
    g_view_opq_valid = 0;
    g_bind_s11 = g_bind_s12 = g_bind_s13 = NULL;
    g_wtr.stat_opq_w = 0;
    g_wtr.stat_opq_h = 0;
}

static void wtr_release_all(const char *reason, int drop_shaders)
{
    int b, k;
    void *rawdev = d3d_hub_rawdev();
    const d3d_hub_orig_t *o = d3d_hub_orig();

    wtr_unbind_samplers(rawdev, o);
    wtr_release_rts();
    wtr_safe_release((void **)&g_fs_vb);
    wtr_safe_release((void **)&g_ts_freq);
    for (b = 0; b < 2; ++b) {
        wtr_safe_release((void **)&g_ts_disj[b]);
        for (k = 0; k < 3; ++k)
            wtr_safe_release((void **)&g_ts_q[b][k]);
        g_ts_valid[b] = 0;
    }

    if (drop_shaders) {
        wtr_safe_release((void **)&g_vs_sh);
        wtr_safe_release((void **)&g_vs_ns);
        wtr_safe_release((void **)&g_ps_sh_prod);
        wtr_safe_release((void **)&g_ps_sh_dbg);
        wtr_safe_release((void **)&g_ps_ns_prod);
        wtr_safe_release((void **)&g_ps_ns_dbg);
        wtr_safe_release((void **)&g_fs_vdecl);
        wtr_safe_release((void **)&g_fs_vs);
        wtr_safe_release((void **)&g_fs_ps_dlin);
        wtr_safe_release((void **)&g_fs_ps_dhalf);
        memset(g_vs_handles, 0, sizeof(g_vs_handles));
        memset(g_ps_handles, 0, sizeof(g_ps_handles));
        g_vs_mru_key = NULL; g_vs_mru_k = 0u;
        g_ps_mru_key = NULL; g_ps_mru_k = 0u;
        g_wtr.stat_vs_mapped = 0u;
        g_wtr.stat_ps_mapped = 0u;
        g_wtr_dev = NULL;
        g_caps_probed = 0;
    }
    g_consts_dirty = 1;
    g_wtr.stat_resets++;
    SM5_LOGI("water", "released resources (%s, drop_shaders=%d)", reason ? reason : "?", drop_shaders);
}

static void wtr_probe_caps(IDirect3DDevice9 *dev)
{
    IDirect3D9 *d3d9 = NULL;
    D3DDEVICE_CREATION_PARAMETERS cp;
    D3DDISPLAYMODE dm;

    if (g_caps_probed || !dev)
        return;
    g_caps_probed = 1;
    g_r32f_ok = 0;
    if (FAILED(dev->lpVtbl->GetDirect3D(dev, &d3d9)) || !d3d9)
        return;
    memset(&cp, 0, sizeof(cp));
    memset(&dm, 0, sizeof(dm));
    if (SUCCEEDED(dev->lpVtbl->GetCreationParameters(dev, &cp)) &&
        SUCCEEDED(d3d9->lpVtbl->GetAdapterDisplayMode(d3d9, cp.AdapterOrdinal, &dm))) {
        HRESULT hr = d3d9->lpVtbl->CheckDeviceFormat(
            d3d9, cp.AdapterOrdinal, cp.DeviceType, dm.Format,
            D3DUSAGE_RENDERTARGET, D3DRTYPE_TEXTURE, D3DFMT_R32F);
        g_r32f_ok = SUCCEEDED(hr) ? 1 : 0;
    }
    wtr_safe_release((void **)&d3d9);
}

static int wtr_ensure_shaders(IDirect3DDevice9 *dev, const d3d_hub_orig_t *o)
{
    HRESULT hr = S_OK;
    d3d_pfn_create_vs_t fn_cvs = (o && o->CreateVS) ? o->CreateVS : (d3d_pfn_create_vs_t)dev->lpVtbl->CreateVertexShader;
    d3d_pfn_create_ps_t fn_cps = (o && o->CreatePS) ? o->CreatePS : (d3d_pfn_create_ps_t)dev->lpVtbl->CreatePixelShader;

    if (!dev)
        return 0;
    if (g_wtr_dev && g_wtr_dev != dev)
        wtr_release_all("dev-changed", 1);
    g_wtr_dev = dev;

    if (!g_vs_sh) {
        hr = fn_cvs(dev, k_water_vs_sh, (void **)&g_vs_sh);
        if (FAILED(hr)) goto fail;
    }
    if (!g_vs_ns) {
        hr = fn_cvs(dev, k_water_vs_ns, (void **)&g_vs_ns);
        if (FAILED(hr)) goto fail;
    }
    if (!g_ps_sh_prod) {
        hr = fn_cps(dev, k_water_ps_sh_prod, (void **)&g_ps_sh_prod);
        if (FAILED(hr)) goto fail;
    }
    if (!g_ps_sh_dbg) {
        hr = fn_cps(dev, k_water_ps_sh_dbg, (void **)&g_ps_sh_dbg);
        if (FAILED(hr)) goto fail;
    }
    if (!g_ps_ns_prod) {
        hr = fn_cps(dev, k_water_ps_ns_prod, (void **)&g_ps_ns_prod);
        if (FAILED(hr)) goto fail;
    }
    if (!g_ps_ns_dbg) {
        hr = fn_cps(dev, k_water_ps_ns_dbg, (void **)&g_ps_ns_dbg);
        if (FAILED(hr)) goto fail;
    }
    if (!g_fs_vs) {
        hr = fn_cvs(dev, k_water_vs_fs, (void **)&g_fs_vs);
        if (FAILED(hr)) goto fail;
    }
    if (!g_fs_ps_dlin) {
        hr = fn_cps(dev, k_water_ps_depth_lin, (void **)&g_fs_ps_dlin);
        if (FAILED(hr)) goto fail;
    }
    if (!g_fs_ps_dhalf) {
        hr = fn_cps(dev, k_water_ps_depth_half, (void **)&g_fs_ps_dhalf);
        if (FAILED(hr)) goto fail;
    }
    if (!g_fs_vdecl) {
        static const D3DVERTEXELEMENT9 elems[] = {
            { 0, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
            { 0, 8, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
            D3DDECL_END()
        };
        hr = dev->lpVtbl->CreateVertexDeclaration(dev, elems, &g_fs_vdecl);
        if (FAILED(hr)) goto fail;
    }
    if (!g_fs_vb) {
        static const wtr_fs_vtx_t tri[3] = {
            { -1.0f,  1.0f, 0.0f, 0.0f },
            {  3.0f,  1.0f, 2.0f, 0.0f },
            { -1.0f, -3.0f, 0.0f, 2.0f }
        };
        void *p = NULL;
        hr = dev->lpVtbl->CreateVertexBuffer(dev, (UINT)sizeof(tri), D3DUSAGE_WRITEONLY, 0u,
                                             D3DPOOL_DEFAULT, &g_fs_vb, NULL);
        if (FAILED(hr) || !g_fs_vb) goto fail;
        hr = g_fs_vb->lpVtbl->Lock(g_fs_vb, 0u, (UINT)sizeof(tri), &p, 0u);
        if (FAILED(hr) || !p) {
            wtr_safe_release((void **)&g_fs_vb);
            goto fail;
        }
        memcpy(p, tri, sizeof(tri));
        g_fs_vb->lpVtbl->Unlock(g_fs_vb);
    }

    if (g_wtr.profile_gpu && !g_ts_freq) {
        int b, k;
        if (SUCCEEDED(dev->lpVtbl->CreateQuery(dev, D3DQUERYTYPE_TIMESTAMPFREQ, &g_ts_freq))) {
            for (b = 0; b < 2; ++b) {
                if (FAILED(dev->lpVtbl->CreateQuery(dev, D3DQUERYTYPE_TIMESTAMPDISJOINT, &g_ts_disj[b])))
                    break;
                for (k = 0; k < 3; ++k) {
                    if (FAILED(dev->lpVtbl->CreateQuery(dev, D3DQUERYTYPE_TIMESTAMP, &g_ts_q[b][k])))
                        break;
                }
            }
        }
    }
    return 1;

fail:
    g_wtr.stat_last_hr = (int32_t)hr;
    SM5_LOGW("water", "ensure_shaders failed hr=0x%08lX", (unsigned long)hr);
    return 0;
}

static int wtr_ensure_tex_rt(IDirect3DDevice9 *dev, int w, int h, D3DFORMAT fmt,
                             IDirect3DTexture9 **ptex, IDirect3DSurface9 **psurf,
                             int *cur_w, int *cur_h, D3DFORMAT *cur_fmt, const char *tag)
{
    HRESULT hr;
    if (*ptex && *psurf && *cur_w == w && *cur_h == h && (!cur_fmt || *cur_fmt == fmt))
        return 1;

    wtr_safe_release((void **)psurf);
    wtr_safe_release((void **)ptex);
    *cur_w = *cur_h = 0;
    if (cur_fmt) *cur_fmt = D3DFMT_UNKNOWN;

    hr = dev->lpVtbl->CreateTexture(dev, (UINT)w, (UINT)h, 1u, D3DUSAGE_RENDERTARGET,
                                    fmt, D3DPOOL_DEFAULT, ptex, NULL);
    if (FAILED(hr) || !*ptex) {
        g_wtr.stat_last_hr = (int32_t)hr;
        SM5_LOGW("water", "CreateTexture %s (%dx%d fmt=%u) failed hr=0x%08lX",
                 tag, w, h, (unsigned)fmt, (unsigned long)hr);
        return 0;
    }
    hr = (*ptex)->lpVtbl->GetSurfaceLevel(*ptex, 0u, psurf);
    if (FAILED(hr) || !*psurf) {
        wtr_safe_release((void **)ptex);
        g_wtr.stat_last_hr = (int32_t)hr;
        return 0;
    }
    *cur_w = w;
    *cur_h = h;
    if (cur_fmt) *cur_fmt = fmt;
    SM5_LOGI("water", "allocated %s %dx%d fmt=%u (D3DPOOL_DEFAULT)", tag, w, h, (unsigned)fmt);
    return 1;
}

/* ---- Minimal Raw D3D9 State Save / Restore for Depth Linearization Pass ---- */
typedef struct wtr_d3d_state_s {
    IDirect3DSurface9           *rt0;
    IDirect3DSurface9           *ds;
    D3DVIEWPORT9                 vp;
    IDirect3DVertexShader9      *vs;
    IDirect3DPixelShader9       *ps;
    IDirect3DVertexDeclaration9 *vdecl;
    IDirect3DVertexBuffer9      *vb0;
    UINT                         vb0_off;
    UINT                         vb0_stride;
    IDirect3DBaseTexture9       *tex0;
    DWORD                        rs_zen, rs_zw, rs_at, rs_cull, rs_ab, rs_st, rs_cwe, rs_scis, rs_srgb, rs_msaa;
    DWORD                        ss0_min, ss0_mag, ss0_mip, ss0_au, ss0_av;
    float                        vsc0[8];
    float                        psc0[4];
} wtr_d3d_state_t;

static void wtr_save_state(IDirect3DDevice9 *dev, const d3d_hub_orig_t *o, wtr_d3d_state_t *s)
{
    d3d_pfn_get_rs_t   fn_grs   = (o && o->GetRS)   ? o->GetRS   : (d3d_pfn_get_rs_t)dev->lpVtbl->GetRenderState;
    d3d_pfn_get_tex_t  fn_gtex  = (o && o->GetTex)  ? o->GetTex  : (d3d_pfn_get_tex_t)dev->lpVtbl->GetTexture;
    d3d_pfn_get_vs_t   fn_gvs   = (o && o->GetVS)   ? o->GetVS   : (d3d_pfn_get_vs_t)dev->lpVtbl->GetVertexShader;
    d3d_pfn_get_ps_t   fn_gps   = (o && o->GetPS)   ? o->GetPS   : (d3d_pfn_get_ps_t)dev->lpVtbl->GetPixelShader;
    d3d_pfn_get_vscf_t fn_gvscf = (o && o->GetVSCF) ? o->GetVSCF : (d3d_pfn_get_vscf_t)dev->lpVtbl->GetVertexShaderConstantF;
    d3d_pfn_get_pscf_t fn_gpscf = (o && o->GetPSCF) ? o->GetPSCF : (d3d_pfn_get_pscf_t)dev->lpVtbl->GetPixelShaderConstantF;

    memset(s, 0, sizeof(*s));
    if (o && o->GetRT) o->GetRT(dev, 0u, (void **)&s->rt0);
    else dev->lpVtbl->GetRenderTarget(dev, 0u, &s->rt0);
    if (o && o->GetDS) o->GetDS(dev, (void **)&s->ds);
    else dev->lpVtbl->GetDepthStencilSurface(dev, &s->ds);
    if (o && o->GetViewport) o->GetViewport(dev, &s->vp);
    else dev->lpVtbl->GetViewport(dev, &s->vp);

    fn_gvs(dev, (void **)&s->vs);
    fn_gps(dev, (void **)&s->ps);
    if (o && o->GetVDecl) o->GetVDecl(dev, (void **)&s->vdecl);
    else dev->lpVtbl->GetVertexDeclaration(dev, &s->vdecl);
    if (o && o->GetStream) o->GetStream(dev, 0u, (void **)&s->vb0, &s->vb0_off, &s->vb0_stride);
    else dev->lpVtbl->GetStreamSource(dev, 0u, &s->vb0, &s->vb0_off, &s->vb0_stride);
    fn_gtex(dev, 0u, (void **)&s->tex0);

    fn_grs(dev, D3DRS_ZENABLE,              &s->rs_zen);
    fn_grs(dev, D3DRS_ZWRITEENABLE,         &s->rs_zw);
    fn_grs(dev, D3DRS_ALPHATESTENABLE,      &s->rs_at);
    fn_grs(dev, D3DRS_CULLMODE,             &s->rs_cull);
    fn_grs(dev, D3DRS_ALPHABLENDENABLE,     &s->rs_ab);
    fn_grs(dev, D3DRS_STENCILENABLE,        &s->rs_st);
    fn_grs(dev, D3DRS_COLORWRITEENABLE,     &s->rs_cwe);
    fn_grs(dev, D3DRS_SCISSORTESTENABLE,    &s->rs_scis);
    fn_grs(dev, D3DRS_SRGBWRITEENABLE,      &s->rs_srgb);
    fn_grs(dev, D3DRS_MULTISAMPLEANTIALIAS, &s->rs_msaa);

    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_MINFILTER, &s->ss0_min);
    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_MAGFILTER, &s->ss0_mag);
    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_MIPFILTER, &s->ss0_mip);
    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_ADDRESSU,  &s->ss0_au);
    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_ADDRESSV,  &s->ss0_av);

    fn_gvscf(dev, 0u, s->vsc0, 2u);
    fn_gpscf(dev, 0u, s->psc0, 1u);
}

static void wtr_restore_state(IDirect3DDevice9 *dev, const d3d_hub_orig_t *o, wtr_d3d_state_t *s)
{
    d3d_pfn_set_rs_t   fn_srs   = (o && o->SetRS)   ? o->SetRS   : (d3d_pfn_set_rs_t)dev->lpVtbl->SetRenderState;
    d3d_pfn_set_tex_t  fn_stex  = (o && o->SetTex)  ? o->SetTex  : (d3d_pfn_set_tex_t)dev->lpVtbl->SetTexture;
    d3d_pfn_set_ss_t   fn_sss   = (o && o->SetSS)   ? o->SetSS   : (d3d_pfn_set_ss_t)dev->lpVtbl->SetSamplerState;
    d3d_pfn_set_vs_t   fn_svs   = (o && o->SetVS)   ? o->SetVS   : (d3d_pfn_set_vs_t)dev->lpVtbl->SetVertexShader;
    d3d_pfn_set_ps_t   fn_sps   = (o && o->SetPS)   ? o->SetPS   : (d3d_pfn_set_ps_t)dev->lpVtbl->SetPixelShader;
    d3d_pfn_set_vscf_t fn_svscf = (o && o->SetVSCF) ? o->SetVSCF : (d3d_pfn_set_vscf_t)dev->lpVtbl->SetVertexShaderConstantF;
    d3d_pfn_set_pscf_t fn_spscf = (o && o->SetPSCF) ? o->SetPSCF : (d3d_pfn_set_pscf_t)dev->lpVtbl->SetPixelShaderConstantF;

    /* MSAA-safe restore order: DS=NULL -> RT0 -> DS */
    if (o && o->SetDS) o->SetDS(dev, NULL);
    else dev->lpVtbl->SetDepthStencilSurface(dev, NULL);
    if (o && o->SetRT) o->SetRT(dev, 0u, s->rt0);
    else dev->lpVtbl->SetRenderTarget(dev, 0u, s->rt0);
    if (o && o->SetDS) o->SetDS(dev, s->ds);
    else dev->lpVtbl->SetDepthStencilSurface(dev, s->ds);
    if (o && o->SetViewport) o->SetViewport(dev, &s->vp);
    else dev->lpVtbl->SetViewport(dev, &s->vp);

    fn_svs(dev, s->vs);
    fn_sps(dev, s->ps);
    if (o && o->SetVDecl) o->SetVDecl(dev, s->vdecl);
    else dev->lpVtbl->SetVertexDeclaration(dev, s->vdecl);
    if (o && o->SetStream) o->SetStream(dev, 0u, s->vb0, s->vb0_off, s->vb0_stride);
    else dev->lpVtbl->SetStreamSource(dev, 0u, s->vb0, s->vb0_off, s->vb0_stride);
    fn_stex(dev, 0u, s->tex0);

    fn_srs(dev, D3DRS_ZENABLE,              s->rs_zen);
    fn_srs(dev, D3DRS_ZWRITEENABLE,         s->rs_zw);
    fn_srs(dev, D3DRS_ALPHATESTENABLE,      s->rs_at);
    fn_srs(dev, D3DRS_CULLMODE,             s->rs_cull);
    fn_srs(dev, D3DRS_ALPHABLENDENABLE,     s->rs_ab);
    fn_srs(dev, D3DRS_STENCILENABLE,        s->rs_st);
    fn_srs(dev, D3DRS_COLORWRITEENABLE,     s->rs_cwe);
    fn_srs(dev, D3DRS_SCISSORTESTENABLE,    s->rs_scis);
    fn_srs(dev, D3DRS_SRGBWRITEENABLE,      s->rs_srgb);
    fn_srs(dev, D3DRS_MULTISAMPLEANTIALIAS, s->rs_msaa);

    fn_sss(dev, 0u, D3DSAMP_MINFILTER, s->ss0_min);
    fn_sss(dev, 0u, D3DSAMP_MAGFILTER, s->ss0_mag);
    fn_sss(dev, 0u, D3DSAMP_MIPFILTER, s->ss0_mip);
    fn_sss(dev, 0u, D3DSAMP_ADDRESSU,  s->ss0_au);
    fn_sss(dev, 0u, D3DSAMP_ADDRESSV,  s->ss0_av);

    fn_svscf(dev, 0u, s->vsc0, 2u);
    fn_spscf(dev, 0u, s->psc0, 1u);

    wtr_safe_release((void **)&s->rt0);
    wtr_safe_release((void **)&s->ds);
    wtr_safe_release((void **)&s->vs);
    wtr_safe_release((void **)&s->ps);
    wtr_safe_release((void **)&s->vdecl);
    wtr_safe_release((void **)&s->vb0);
    wtr_safe_release((void **)&s->tex0);
}

static void wtr_draw_fs(IDirect3DDevice9 *dev, const d3d_hub_orig_t *o,
                        IDirect3DSurface9 *dst_surf, int w, int h,
                        float uv_sx, float uv_sy, float uv_bx, float uv_by)
{
    D3DVIEWPORT9 vp;
    float vsc[8];

    if (o && o->SetRT) o->SetRT(dev, 0u, dst_surf);
    else dev->lpVtbl->SetRenderTarget(dev, 0u, dst_surf);

    vp.X = 0u; vp.Y = 0u; vp.Width = (DWORD)w; vp.Height = (DWORD)h;
    vp.MinZ = 0.0f; vp.MaxZ = 1.0f;
    if (o && o->SetViewport) o->SetViewport(dev, &vp);
    else dev->lpVtbl->SetViewport(dev, &vp);

    vsc[0] = 1.0f / (float)w; vsc[1] = 1.0f / (float)h;
    vsc[2] = uv_sx;           vsc[3] = uv_sy;
    vsc[4] = uv_bx;           vsc[5] = uv_by;
    vsc[6] = 0.0f;            vsc[7] = 0.0f;
    if (o && o->SetVSCF) o->SetVSCF(dev, 0u, vsc, 2u);
    else dev->lpVtbl->SetVertexShaderConstantF(dev, 0u, vsc, 2u);

    if (o && o->DrawPrim) o->DrawPrim(dev, D3DPT_TRIANGLELIST, 0u, 1u);
    else dev->lpVtbl->DrawPrimitive(dev, D3DPT_TRIANGLELIST, 0u, 1u);
}

/* ---- Configure Water Samplers s11 (Opaque), s12 (DepthFull), s13 (DepthHalf) ---- */
static void wtr_bind_water_samplers(void *rawdev, const d3d_hub_orig_t *o)
{
    if (!rawdev || !o || !o->SetTex || !o->SetSS)
        return;

    o->SetTex(rawdev, 11u, g_bind_s11);
    o->SetTex(rawdev, 12u, g_bind_s12);
    o->SetTex(rawdev, 13u, g_bind_s13);

    if (g_s11_13_dirty) {
        DWORD st;
        /* s11: T_opaque_water -> LINEAR / CLAMP */
        o->SetSS(rawdev, 11u, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        o->SetSS(rawdev, 11u, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        o->SetSS(rawdev, 11u, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        o->SetSS(rawdev, 11u, D3DSAMP_ADDRESSU,  D3DTADDRESS_CLAMP);
        o->SetSS(rawdev, 11u, D3DSAMP_ADDRESSV,  D3DTADDRESS_CLAMP);

        /* s12 & s13: R32F linear depth -> POINT / CLAMP */
        for (st = 12u; st <= 13u; ++st) {
            o->SetSS(rawdev, st, D3DSAMP_MINFILTER, D3DTEXF_POINT);
            o->SetSS(rawdev, st, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
            o->SetSS(rawdev, st, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
            o->SetSS(rawdev, st, D3DSAMP_ADDRESSU,  D3DTADDRESS_CLAMP);
            o->SetSS(rawdev, st, D3DSAMP_ADDRESSV,  D3DTADDRESS_CLAMP);
        }
        g_s11_13_dirty = 0;
    }
}

/* ---- Core Opaque-Split Capture (runs AFTER lighting_gtao, BEFORE native SWATER) ---- */
static void wtr_on_opaque_split(int view_idx, d3d_pipe_mode_t mode)
{
    char *p_scene;
    uint32_t mode2_cnt;
    void *ksg_dev;
    IDirect3DDevice9 *dev;
    const d3d_hub_orig_t *o;
    void **rt_chain, *rt5_wrap;
    IDirect3DBaseTexture9 *intz_tex;
    int intz_w, intz_h;
    char *vctx, *cam;
    const float *cam_view, *cam_proj;
    float z_near, z_far, p00, p11, p20, p21, p22, p32;
    float amb_col[3] = { 0.25f, 0.35f, 0.50f };
    float sun_col[3] = { 1.00f, 0.95f, 0.85f };
    float sun_dir_y  = 0.64f;
    int cascade_ready = 0, soft_sh_live = 0;
    int vp_x, vp_y, vp_w, vp_h;
    float opq_sx = 1.0f, opq_sy = 1.0f, opq_bx = 0.0f, opq_by = 0.0f;
    wtr_d3d_state_t st;
    D3DSURFACE_DESC rt_desc;
    int prof = 0, tb = 0;
    IDirect3DTexture9 *p2_half_tex = NULL;
    int p2_hw = 0, p2_hh = 0, p2_vpw = 0, p2_vph = 0;
    int reuse_p2_half = 0;

    g_view_opq_valid = 0;
    g_consts_dirty   = 1;

    if (!g_wtr.live_enable)
        return;

    /* Zero-cost fast skip when current view has 0 visible water batches */
    p_scene = *(char *const *)g_va.gfx.dat_scene_ptr;
    if (!sm5_is_valid_ptr(p_scene)) {
        g_wtr.stat_splits_skipped++;
        return;
    }
    mode2_cnt = *(const uint32_t *)(p_scene + SM5_OFF_SCENE_OPLW_COUNT + 4u * (unsigned)(view_idx & 1));
    g_wtr.stat_last_batches = (int32_t)mode2_cnt;
    if (mode2_cnt == 0u) {
        g_wtr.stat_splits_skipped++;
        return;
    }

    ksg_dev = *(void *const *)g_va.d3d.dat_dx9dev_ptr;
    if (!sm5_is_valid_ptr(ksg_dev))
        return;
    if (g_va.gfx.fn_flush_prim_batch &&
        *(const uint32_t *)((const char *)ksg_dev + SM5_OFF_DX9DEV_DRAW_PENDING) != 0u) {
        ((pfn_wtr_flush_batch_t)g_va.gfx.fn_flush_prim_batch)(ksg_dev);
    }

    /* Mode B (MSAA): guarantee RT[5] INTZ opaque depth is ready (no-op if lighting already replayed) */
    if (mode == D3D_PIPE_MODE_MSAA)
        gfx_msaa_ensure_z_replayed();

    dev = *(IDirect3DDevice9 *const *)((const char *)ksg_dev + SM5_OFF_DX9DEV_ID3DDEV);
    rt_chain = *(void **const *)g_va.gfx.dat_rt_chain_ptr;
    if (!sm5_is_valid_ptr(dev) || !sm5_is_valid_ptr(rt_chain))
        return;
    rt5_wrap = rt_chain[5];
    if (!sm5_is_valid_ptr(rt5_wrap))
        return;
    intz_tex = *(IDirect3DBaseTexture9 *const *)((const char *)rt5_wrap + SM5_OFF_RTWRAP_TEX);
    intz_w   = (int)*(const uint16_t *)((const char *)rt5_wrap + SM5_OFF_RTWRAP_W);
    intz_h   = (int)*(const uint16_t *)((const char *)rt5_wrap + SM5_OFF_RTWRAP_H);
    if (!sm5_is_valid_ptr(intz_tex) || intz_w < 64 || intz_h < 64)
        return;

    /* Read camera view/proj matrices (includes live DLSS Halton jitter when active) */
    vctx = *(char *const *)g_va.fps.dat_view_ctx_ptr;
    if (!sm5_is_valid_ptr(vctx))
        return;
    cam = vctx + SM5_OFF_CAM_SLOT_BASE + (unsigned)(view_idx & 1) * SM5_OFF_CAM_STRIDE;
    cam_view = (const float *)(cam + SM5_OFF_CAM_VIEW);
    cam_proj = (const float *)(cam + SM5_OFF_CAM_PROJ);
    z_near   = *(const float *)(cam + SM5_OFF_CAM_NEAR);
    z_far    = *(const float *)(cam + SM5_OFF_CAM_FAR);

    p00 = cam_proj[0]; p11 = cam_proj[5];
    p20 = cam_proj[8]; p21 = cam_proj[9];
    p22 = cam_proj[10]; p32 = cam_proj[14];
    if (!isfinite(p00) || !isfinite(p11) || !isfinite(p22) || !isfinite(p32) ||
        fabsf(p00) < 0.05f || fabsf(p11) < 0.05f || fabsf(cam_proj[11] + 1.0f) > 0.05f)
        return;
    if (!isfinite(z_near) || z_near < 1.0f)    z_near = 64.0f;
    if (!isfinite(z_far)  || z_far  <= z_near) z_far  = 150000.0f;

    wtr_probe_caps(dev);
    if (!g_r32f_ok)
        return;

    o = d3d_hub_orig();
    if (!wtr_ensure_shaders(dev, o))
        return;

    /* Read live scene ambient & primary sun color for physically matched foam/deep tint */
    if (g_va.fixes.dat_shmgr_ptr) {
        char *mgr = *(char *const *)g_va.fixes.dat_shmgr_ptr;
        if (sm5_is_valid_ptr(mgr)) {
            char *ctx = *(char *const *)(mgr + SM5_OFF_SHMGR_VIEW_COLOR);
            if (sm5_is_valid_ptr(ctx)) {
                uint32_t ndir      = *(const uint32_t *)(ctx + SM5_OFF_VCS_DIR_COUNT);
                const float *p_dir = *(const float *const *)(ctx + SM5_OFF_VCS_DIR_LIGHTS);
                const float *p_amb = (const float *)(ctx + SM5_OFF_VCS_AMBIENT);
                if (ndir >= 1u && sm5_is_valid_ptr(p_dir) && wtr_finite3(p_dir)) {
                    float ll = sqrtf(p_dir[0] * p_dir[0] + p_dir[1] * p_dir[1] + p_dir[2] * p_dir[2]);
                    if (ll > 1e-4f) sun_dir_y = -p_dir[1] / ll;
                    if (wtr_finite3(p_dir + 4)) {
                        sun_col[0] = wtr_clampf(p_dir[4], 0.0f, 3.0f);
                        sun_col[1] = wtr_clampf(p_dir[5], 0.0f, 3.0f);
                        sun_col[2] = wtr_clampf(p_dir[6], 0.0f, 3.0f);
                    }
                }
                if (wtr_finite3(p_amb)) {
                    amb_col[0] = wtr_clampf(p_amb[0], 0.0f, 2.5f);
                    amb_col[1] = wtr_clampf(p_amb[1], 0.0f, 2.5f);
                    amb_col[2] = wtr_clampf(p_amb[2], 0.0f, 2.5f);
                }
            }
        }
    }

    /* Lightweight query of active RT0 & viewport first (avoids ~50 D3D9 Get/Set calls
     * when DepthHalf=1 reuses lighting_gtao depth and only StretchRect runs). */
    {
        IDirect3DSurface9 *cur_rt0 = NULL;
        D3DVIEWPORT9 cur_vp;
        memset(&cur_vp, 0, sizeof(cur_vp));
        if (o && o->GetRT) o->GetRT(dev, 0u, (void **)&cur_rt0);
        else dev->lpVtbl->GetRenderTarget(dev, 0u, &cur_rt0);
        if (o && o->GetViewport) o->GetViewport(dev, &cur_vp);
        else dev->lpVtbl->GetViewport(dev, &cur_vp);

        if (!cur_rt0 || cur_vp.Width < 64u || cur_vp.Height < 64u ||
            FAILED(cur_rt0->lpVtbl->GetDesc(cur_rt0, &rt_desc))) {
            wtr_safe_release((void **)&cur_rt0);
            return;
        }

        vp_x = (int)cur_vp.X;
        vp_y = (int)cur_vp.Y;
        vp_w = (int)cur_vp.Width;
        vp_h = (int)cur_vp.Height;

        /* Collect previous bank's GPU timestamps if profiler enabled */
        tb = g_ts_bank;
        if (g_wtr.profile_gpu && wtr_ts_bank_ready(tb)) {
            int pb = tb ^ 1;
            prof = 1;
            if (g_ts_valid[pb] && wtr_ts_bank_ready(pb)) {
                BOOL disj = TRUE;
                UINT64 fq = 0ull, ts[3] = { 0 };
                if (g_ts_disj[pb]->lpVtbl->GetData(g_ts_disj[pb], &disj, sizeof(disj), 0u) == S_OK && !disj &&
                    g_ts_freq->lpVtbl->GetData(g_ts_freq, &fq, sizeof(fq), 0u) == S_OK && fq > 0ull &&
                    g_ts_q[pb][0]->lpVtbl->GetData(g_ts_q[pb][0], &ts[0], sizeof(ts[0]), 0u) == S_OK &&
                    g_ts_q[pb][1]->lpVtbl->GetData(g_ts_q[pb][1], &ts[1], sizeof(ts[1]), 0u) == S_OK &&
                    g_ts_q[pb][2]->lpVtbl->GetData(g_ts_q[pb][2], &ts[2], sizeof(ts[2]), 0u) == S_OK) {
                    double to_us = 1e6 / (double)fq;
                    g_wtr.stat_gpu_copy_us  = (ts[1] >= ts[0]) ? (uint32_t)((double)(ts[1] - ts[0]) * to_us) : 0u;
                    g_wtr.stat_gpu_depth_us = (ts[2] >= ts[1]) ? (uint32_t)((double)(ts[2] - ts[1]) * to_us) : 0u;
                    g_wtr.stat_gpu_total_us = (ts[2] >= ts[0]) ? (uint32_t)((double)(ts[2] - ts[0]) * to_us) : 0u;
                    g_ts_valid[pb] = 0;
                }
            }
            g_ts_disj[tb]->lpVtbl->Issue(g_ts_disj[tb], D3DISSUE_BEGIN);
            g_ts_freq->lpVtbl->Issue(g_ts_freq, D3DISSUE_END);
            g_ts_q[tb][0]->lpVtbl->Issue(g_ts_q[tb][0], D3DISSUE_END);
        }

        /* ---- 1. Hardware StretchRect Capture / MSAA-Resolve of Opaque Scene -> s11 ---- */
        {
            int is_msaa = (rt_desc.MultiSampleType != D3DMULTISAMPLE_NONE) ? 1 : 0;
            int scale   = (g_wtr.copy_scale >= 2 && !is_msaa) ? 2 : 1;
            int dst_w   = is_msaa ? (int)rt_desc.Width  : ((vp_w / scale) > 64 ? (vp_w / scale) : 64);
            int dst_h   = is_msaa ? (int)rt_desc.Height : ((vp_h / scale) > 64 ? (vp_h / scale) : 64);
            d3d_pfn_stretch_rect_t fn_sr = (o && o->StretchRect) ? o->StretchRect : (d3d_pfn_stretch_rect_t)dev->lpVtbl->StretchRect;
            HRESULT hr;

            if (!wtr_ensure_tex_rt(dev, dst_w, dst_h, rt_desc.Format,
                                   &g_opq_tex, &g_opq_surf, &g_opq_w, &g_opq_h, &g_opq_fmt, "T_opaque_water")) {
                if (prof) g_ts_disj[tb]->lpVtbl->Issue(g_ts_disj[tb], D3DISSUE_END);
                wtr_safe_release((void **)&cur_rt0);
                return;
            }
            g_wtr.stat_opq_w = dst_w;
            g_wtr.stat_opq_h = dst_h;

            if (is_msaa) {
                /* MSAA resolve requires NULL rects and matching full dimensions */
                hr = fn_sr(dev, cur_rt0, NULL, g_opq_surf, NULL, D3DTEXF_NONE);
                opq_sx = (float)vp_w / (float)rt_desc.Width;
                opq_sy = (float)vp_h / (float)rt_desc.Height;
                opq_bx = (float)vp_x / (float)rt_desc.Width;
                opq_by = (float)vp_y / (float)rt_desc.Height;
            } else {
                RECT src_rc;
                src_rc.left   = vp_x;
                src_rc.top    = vp_y;
                src_rc.right  = vp_x + vp_w;
                src_rc.bottom = vp_y + vp_h;
                hr = fn_sr(dev, cur_rt0, &src_rc, g_opq_surf, NULL,
                           (scale > 1) ? D3DTEXF_LINEAR : D3DTEXF_NONE);
                opq_sx = 1.0f; opq_sy = 1.0f; opq_bx = 0.0f; opq_by = 0.0f;
            }
            wtr_safe_release((void **)&cur_rt0);
            if (FAILED(hr)) {
                g_wtr.stat_last_hr = (int32_t)hr;
                if (prof) g_ts_disj[tb]->lpVtbl->Issue(g_ts_disj[tb], D3DISSUE_END);
                return;
            }
        }
    }
    if (prof) g_ts_q[tb][1]->lpVtbl->Issue(g_ts_q[tb][1], D3DISSUE_END);

    /* ---- 2. Hazard-Free Linear Opaque Depth (s12 = Full, s13 = Half) ---- */
    p2_half_tex = (IDirect3DTexture9 *)gfx_lighting_get_half_depth_tex(&p2_hw, &p2_hh, &p2_vpw, &p2_vph);
    if (p2_half_tex && p2_vpw == vp_w && p2_vph == vp_h) {
        reuse_p2_half = 1;
        g_wtr.stat_p2_depth_reused++;
    }

    if (g_wtr.depth_half && reuse_p2_half) {
        /* Zero-ms depth mode: bind lighting_gtao's fresh half-res R32F depth to BOTH s12 & s13 */
        g_bind_s12 = p2_half_tex;
        g_bind_s13 = p2_half_tex;
    } else {
        d3d_pfn_set_rs_t   fn_srs   = (o && o->SetRS)   ? o->SetRS   : (d3d_pfn_set_rs_t)dev->lpVtbl->SetRenderState;
        d3d_pfn_set_vs_t   fn_svs   = (o && o->SetVS)   ? o->SetVS   : (d3d_pfn_set_vs_t)dev->lpVtbl->SetVertexShader;
        d3d_pfn_set_ps_t   fn_sps   = (o && o->SetPS)   ? o->SetPS   : (d3d_pfn_set_ps_t)dev->lpVtbl->SetPixelShader;
        d3d_pfn_set_tex_t  fn_stex  = (o && o->SetTex)  ? o->SetTex  : (d3d_pfn_set_tex_t)dev->lpVtbl->SetTexture;
        d3d_pfn_set_ss_t   fn_sss   = (o && o->SetSS)   ? o->SetSS   : (d3d_pfn_set_ss_t)dev->lpVtbl->SetSamplerState;
        d3d_pfn_set_pscf_t fn_spscf = (o && o->SetPSCF) ? o->SetPSCF : (d3d_pfn_set_pscf_t)dev->lpVtbl->SetPixelShaderConstantF;
        float dc[4];
        float vp_uv_sx = (float)vp_w / (float)intz_w;
        float vp_uv_sy = (float)vp_h / (float)intz_h;
        float vp_uv_bx = (float)vp_x / (float)intz_w;
        float vp_uv_by = (float)vp_y / (float)intz_h;

        if (!wtr_ensure_tex_rt(dev, vp_w, vp_h, D3DFMT_R32F,
                               &g_dfull_tex, &g_dfull_surf, &g_dfull_w, &g_dfull_h, NULL, "T_depth_full")) {
            if (prof) g_ts_disj[tb]->lpVtbl->Issue(g_ts_disj[tb], D3DISSUE_END);
            return;
        }

        wtr_save_state(dev, o, &st);

        /* Unbind DS -> 100% hazard-free RT[5] INTZ read */
        if (o && o->SetDS) o->SetDS(dev, NULL);
        else dev->lpVtbl->SetDepthStencilSurface(dev, NULL);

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

        if (o && o->SetVDecl) o->SetVDecl(dev, g_fs_vdecl);
        else dev->lpVtbl->SetVertexDeclaration(dev, g_fs_vdecl);
        if (o && o->SetStream) o->SetStream(dev, 0u, g_fs_vb, 0u, (UINT)sizeof(wtr_fs_vtx_t));
        else dev->lpVtbl->SetStreamSource(dev, 0u, g_fs_vb, 0u, (UINT)sizeof(wtr_fs_vtx_t));
        fn_svs(dev, g_fs_vs);

        fn_sss(dev, 0u, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        fn_sss(dev, 0u, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        fn_sss(dev, 0u, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        fn_sss(dev, 0u, D3DSAMP_ADDRESSU,  D3DTADDRESS_CLAMP);
        fn_sss(dev, 0u, D3DSAMP_ADDRESSV,  D3DTADDRESS_CLAMP);

        dc[0] = -p32; dc[1] = -p22; dc[2] = z_near; dc[3] = z_far;
        fn_sps(dev, g_fs_ps_dlin);
        fn_spscf(dev, 0u, dc, 1u);
        fn_stex(dev, 0u, intz_tex);
        wtr_draw_fs(dev, o, g_dfull_surf, vp_w, vp_h, vp_uv_sx, vp_uv_sy, vp_uv_bx, vp_uv_by);
        g_bind_s12 = g_dfull_tex;

        if (reuse_p2_half) {
            g_bind_s13 = p2_half_tex;
        } else {
            int hw = (vp_w >> 1) > 64 ? (vp_w >> 1) : 64;
            int hh = (vp_h >> 1) > 64 ? (vp_h >> 1) : 64;
            if (wtr_ensure_tex_rt(dev, hw, hh, D3DFMT_R32F,
                                  &g_dhalf_tex, &g_dhalf_surf, &g_dhalf_w, &g_dhalf_h, NULL, "T_depth_half")) {
                dc[0] = 1.0f / (float)vp_w; dc[1] = 1.0f / (float)vp_h; dc[2] = 0.0f; dc[3] = 0.0f;
                fn_sps(dev, g_fs_ps_dhalf);
                fn_spscf(dev, 0u, dc, 1u);
                fn_stex(dev, 0u, (IDirect3DBaseTexture9 *)g_dfull_tex);
                wtr_draw_fs(dev, o, g_dhalf_surf, hw, hh, 1.0f, 1.0f, 0.0f, 0.0f);
                g_bind_s13 = g_dhalf_tex;
            } else {
                g_bind_s13 = g_dfull_tex;
            }
        }

        wtr_restore_state(dev, o, &st);
    }

    if (prof) {
        g_ts_q[tb][2]->lpVtbl->Issue(g_ts_q[tb][2], D3DISSUE_END);
        g_ts_disj[tb]->lpVtbl->Issue(g_ts_disj[tb], D3DISSUE_END);
        g_ts_valid[tb] = 1;
        g_ts_bank ^= 1;
    }

    g_bind_s11       = g_opq_tex;
    g_view_opq_valid = 1;
    g_wtr_frame_cnt++;
    g_wtr.stat_splits_run++;

    /* ---- 3. Precompute ALL View-Invariant PS Constants (c48..c63) on CPU ---- */
    {
        float *c = g_view_consts;
        LARGE_INTEGER now;
        float anim_t = 0.0f;
        float temporal_phase = (g_wtr.temporal_jitter && mode == D3D_PIPE_MODE_DLSS)
                             ? (float)(g_wtr_frame_cnt & 63u)
                             : 0.0f;
        float spec_clamp = gfx_hdr_want_fp16() ? 12.0f : wtr_clampf(g_wtr.spec_clamp_sdr, 0.25f, 16.0f);
        float rough_s    = wtr_clampf(g_wtr.ggx_rough_sharp, 0.015f, 0.35f);
        float a1         = rough_s * rough_s;
        float r2         = wtr_clampf(rough_s * 2.8f + 0.08f, 0.08f, 0.65f);
        float a2         = r2 * r2;
        float fade_end   = wtr_clampf(g_wtr.ssr_fade_end, 1000.0f, 60000.0f);
        float stg_clar   = gfx_stage_prof_water_clarity(); /* <0 = follow global clarity_absorb */
        float clarity    = wtr_clampf((stg_clar >= 0.0f) ? stg_clar : g_wtr.clarity_absorb,
                                      0.05f, 24.0f);
        float feather    = wtr_clampf(g_wtr.shore_feather_cm, 1.0f, 200.0f);
        float foam_w     = wtr_clampf(g_wtr.foam_width_cm, 4.0f, 250.0f);
        float sun_up     = wtr_clampf(sun_dir_y * 1.4f + 0.15f, 0.0f, 1.0f);
        float lit_r      = amb_col[0] + sun_col[0] * (0.35f * sun_up);
        float lit_g      = amb_col[1] + sun_col[1] * (0.35f * sun_up);
        float lit_b      = amb_col[2] + sun_col[2] * (0.35f * sun_up);

        if (a1 < 0.0006f) a1 = 0.0006f;

        QueryPerformanceCounter(&now);
        if (g_wtr_qpc_freq.QuadPart > 0)
            anim_t = (float)((double)(now.QuadPart - g_wtr_qpc_t0.QuadPart) / (double)g_wtr_qpc_freq.QuadPart);
        anim_t = fmodf(anim_t, 3600.0f);

        gfx_shadow_cascade_get_flags(&cascade_ready, &soft_sh_live);

        /* c48: g_w_vp */
        c[0]  = (float)vp_x; c[1] = (float)vp_y;
        c[2]  = 1.0f / (float)vp_w; c[3] = 1.0f / (float)vp_h;
        /* c49: g_w_opq_uv */
        c[4]  = opq_sx; c[5] = opq_sy; c[6] = opq_bx; c[7] = opq_by;
        /* c50: g_w_proj_info */
        c[8]  =  2.0f / p00;
        c[9]  = -2.0f / p11;
        c[10] = (-1.0f + p20) / p00;
        c[11] = ( 1.0f + p21) / p11;
        /* c51: g_w_inv_proj */
        c[12] =  0.5f * p00;
        c[13] = -0.5f * p11;
        c[14] =  0.5f - 0.5f * p20;
        c[15] =  0.5f + 0.5f * p21;
        /* c52..c54: RH view matrix columns + z_near / sky_cut / temporal_phase */
        c[16] = cam_view[0]; c[17] = cam_view[4]; c[18] = cam_view[8];  c[19] = z_near;
        c[20] = cam_view[1]; c[21] = cam_view[5]; c[22] = cam_view[9];  c[23] = z_far * 0.90f;
        c[24] = cam_view[2]; c[25] = cam_view[6]; c[26] = cam_view[10]; c[27] = temporal_phase;
        /* c55: g_w_env0 = (amb_deep.rgb, anim_time) */
        c[28] = amb_col[0] * 0.035f;
        c[29] = amb_col[1] * 0.065f;
        c[30] = amb_col[2] * 0.075f;
        c[31] = anim_t;
        /* c56: g_w_opt0 = (refract_str, clarity_absorb, inv_shore_feather, normal_scale) */
        c[32] = g_wtr.refract_enable ? wtr_clampf(g_wtr.refract_str, 0.0f, 0.15f) : 0.0f;
        c[33] = clarity;
        c[34] = 1.0f / feather;
        c[35] = wtr_clampf(g_wtr.normal_scale, 0.10f, 3.0f);
        /* c57: g_w_opt1 = (fresnel_f0, refl_boost, wave_detail_str, inv_ssr_fade_span) */
        c[36] = wtr_clampf(g_wtr.fresnel_f0, 0.005f, 0.35f);
        c[37] = wtr_clampf(g_wtr.refl_boost, 0.0f, 2.5f);
        c[38] = wtr_clampf(g_wtr.wave_detail_str, 0.0f, 1.0f);
        c[39] = 1.0f / (fade_end * 0.35f);
        /* c58: g_w_opt2 = (foam_str, inv_foam_w, caustics_str, sss_str) */
        c[40] = g_wtr.foam_enable ? wtr_clampf(g_wtr.foam_str, 0.0f, 1.5f) : 0.0f;
        c[41] = 1.0f / foam_w;
        c[42] = g_wtr.refract_enable ? wtr_clampf(g_wtr.caustics_str, 0.0f, 2.0f) : 0.0f;
        c[43] = wtr_clampf(g_wtr.sss_str, 0.0f, 2.0f);
        /* c59: g_w_opt3 = (ssr_str, ssr_max_dist, ssr_thickness, ssr_normal_damp) */
        c[44] = g_wtr.ssr_enable ? wtr_clampf(g_wtr.ssr_str, 0.0f, 1.0f) : 0.0f;
        c[45] = wtr_clampf(g_wtr.ssr_max_dist, 400.0f, 60000.0f);
        c[46] = wtr_clampf(g_wtr.ssr_thickness, 8.0f, 400.0f);
        c[47] = wtr_clampf(g_wtr.ssr_normal_damp, 0.05f, 1.0f);
        /* c60: g_w_opt4 = (ggx_spec_scale / PI, ggx_a1_sq, inv_spec_clamp, ssr_fade_end) */
        c[48] = wtr_clampf(g_wtr.ggx_spec_scale, 0.0f, 4.0f) * 0.318309886f;
        c[49] = a1 * a1;
        c[50] = 1.0f / spec_clamp;
        c[51] = fade_end;
        /* c61: g_w_flags = (cascade_ready, soft_sh_live, debug_view, opq_valid) */
        c[52] = cascade_ready ? 1.0f : 0.0f;
        c[53] = soft_sh_live  ? 1.0f : 0.0f;
        c[54] = (float)((g_wtr.debug_view >= 0 && g_wtr.debug_view < WTR_DEBUG_COUNT)
                        ? g_wtr.debug_view : 0);
        c[55] = 1.0f; /* opq_valid */
        /* c62: g_w_absorb = (-1.442695 * absorb_rgb, ssr_steps) */
        c[56] = -1.44269504f * 0.0052f * clarity;
        c[57] = -1.44269504f * 0.0026f * clarity;
        c[58] = -1.44269504f * 0.0018f * clarity;
        c[59] = (float)(g_wtr.ssr_steps < 6 ? 6 : (g_wtr.ssr_steps > 20 ? 20 : g_wtr.ssr_steps));
        /* c63: g_w_foam_col = (foam_lit.rgb, ggx_a2_sq) */
        c[60] = (lit_r * 0.82f + 0.14f) * 0.95f;
        c[61] = (lit_g * 0.82f + 0.16f) * 0.98f;
        c[62] = (lit_b * 0.82f + 0.18f) * 1.00f;
        c[63] = a2 * a2;
    }
}

/* ---- Multi-Module Hub Pair Resolver Callbacks ---- */
static int wtr_resolve_pair(void *rawdev, void *orig_vs, void *orig_ps,
                            void **out_vs, void **out_ps)
{
    uint8_t vk, pk;
    int want_dbg;

    if (!g_wtr.live_enable || !orig_vs || !orig_ps || !g_view_opq_valid)
        return 0;

    if (orig_vs == g_vs_mru_key) {
        vk = g_vs_mru_k;
    } else {
        vk = wtr_tbl_find(g_vs_handles, orig_vs);
        g_vs_mru_key = orig_vs;
        g_vs_mru_k   = vk;
    }
    if (vk == 0u)
        return 0;

    if (orig_ps == g_ps_mru_key) {
        pk = g_ps_mru_k;
    } else {
        pk = wtr_tbl_find(g_ps_handles, orig_ps);
        g_ps_mru_key = orig_ps;
        g_ps_mru_k   = pk;
    }
    if (pk != vk)
        return 0;

    if (!wtr_ensure_shaders((IDirect3DDevice9 *)rawdev, d3d_hub_orig()))
        return 0;

    want_dbg = (g_wtr.debug_view > 0 && g_wtr.debug_view < WTR_DEBUG_COUNT) ? 1 : 0;
    if (vk == 1u) {
        *out_vs = (void *)g_vs_sh;
        *out_ps = (void *)(want_dbg ? g_ps_sh_dbg : g_ps_sh_prod);
    } else {
        *out_vs = (void *)g_vs_ns;
        *out_ps = (void *)(want_dbg ? g_ps_ns_dbg : g_ps_ns_prod);
    }
    return 1;
}

static void wtr_on_pair_bound(void *rawdev, void *orig_vs, void *orig_ps)
{
    const d3d_hub_orig_t *o = d3d_hub_orig();
    (void)orig_vs; (void)orig_ps;

    g_wtr.stat_water_binds++;
    g_view_bound_ok = 1;

    if (g_consts_dirty && o && o->SetPSCF) {
        o->SetPSCF(rawdev, 48u, g_view_consts, 16u);
        g_consts_dirty = 0;
    }
    wtr_bind_water_samplers(rawdev, o);

    if (!g_wtr_logged_first) {
        g_wtr_logged_first = 1;
        SM5_LOGI("water", "first upgraded SWATER pair bound (opq=%dx%d fmt=%u ssr=%d refr=%d foam=%d)",
                 g_opq_w, g_opq_h, (unsigned)g_opq_fmt,
                 g_wtr.ssr_enable, g_wtr.refract_enable, g_wtr.foam_enable);
    }
}

/* ---- Shader Creation Subscribers ---- */
static void wtr_on_vs_created(void *handle, DWORD crc, const DWORD *orig_bc, DWORD orig_len, int replaced_tag)
{
    uint8_t kind = 0u;
    (void)orig_bc; (void)orig_len; (void)replaced_tag;
    if (!handle) return;
    if (g_vs_mru_key == handle) { g_vs_mru_key = NULL; g_vs_mru_k = 0u; }

    if (crc == GFX_WATER_VS_SH_CRC)      kind = 1u;
    else if (crc == GFX_WATER_VS_NS_CRC) kind = 2u;

    if (kind != 0u) {
        wtr_tbl_upsert(g_vs_handles, handle, kind, &g_wtr.stat_vs_mapped);
        SM5_LOGI("water", "mapped VS handle=%p crc=0x%08X kind=%u", handle, (unsigned)crc, (unsigned)kind);
    } else if (wtr_tbl_find(g_vs_handles, handle) != 0u) {
        wtr_tbl_upsert(g_vs_handles, handle, 0u, &g_wtr.stat_vs_mapped);
    }
}

static void wtr_on_ps_created(void *handle, DWORD crc, const DWORD *orig_bc, DWORD orig_len, int replaced_tag)
{
    uint8_t kind = 0u;
    (void)orig_bc; (void)orig_len; (void)replaced_tag;
    if (!handle) return;
    if (g_ps_mru_key == handle) { g_ps_mru_key = NULL; g_ps_mru_k = 0u; }

    if (crc == GFX_WATER_PS_SH_CRC)      kind = 1u;
    else if (crc == GFX_WATER_PS_NS_CRC) kind = 2u;

    if (kind != 0u) {
        wtr_tbl_upsert(g_ps_handles, handle, kind, &g_wtr.stat_ps_mapped);
        SM5_LOGI("water", "mapped PS handle=%p crc=0x%08X kind=%u", handle, (unsigned)crc, (unsigned)kind);
    } else if (wtr_tbl_find(g_ps_handles, handle) != 0u) {
        wtr_tbl_upsert(g_ps_handles, handle, 0u, &g_wtr.stat_ps_mapped);
    }
}

/* ---- Lifecycle & View Callbacks ---- */
static void wtr_on_device_created(void *ksg_dev, void *rawdev)
{
    (void)ksg_dev;
    if (g_wtr_dev && g_wtr_dev != (IDirect3DDevice9 *)rawdev)
        wtr_release_all("device-created", 1);
    g_s11_13_dirty = 1;
    g_consts_dirty = 1;
}

static void wtr_on_pre_reset(void *ksg_dev, int b_full)
{
    (void)ksg_dev;
    /* Keep compiled water SM3.0 shaders and game shader handle maps across
     * Reset/ResetEx (Alt+Enter), since D3D9 shaders survive Reset and the game
     * never recreates them. Release only D3DPOOL_DEFAULT RTs, VB, and queries. */
    wtr_release_all(b_full ? "pre-reset-full" : "pre-reset", 0);
    g_s11_13_dirty = 1;
    g_view_opq_valid = 0;
    g_view_bound_ok = 0;
}

static void wtr_on_rt_chain_release(void *rt_chain)
{
    (void)rt_chain;
    wtr_release_all("rt-chain-release", 0);
}

static void wtr_on_view_cb(int view_idx, int is_begin)
{
    (void)view_idx;
    if (is_begin) {
        g_view_opq_valid = 0;
        g_view_bound_ok  = 0;
        g_consts_dirty   = 1;
        g_s11_13_dirty   = 1;
    } else {
        if (g_view_bound_ok)
            wtr_unbind_samplers(d3d_hub_rawdev(), d3d_hub_orig());
        g_view_opq_valid = 0;
        g_view_bound_ok  = 0;
        g_consts_dirty   = 1;
    }
}

/* ---- Parameter Registry ---- */
static const char *const k_wtr_copy_scale_names[] = { "Full Res (1x)", "Half Res (1/2)" };
static const int         k_wtr_copy_scale_vals[]  = { 1, 2 };

static const sm5_param_t k_wtr_params[] = {
    { "Water", "Enable", "SM5GFX_P3_WATER", "Enable Physical Water",
      "Master boot switch for physical refraction, SSR, caustics, and foam on Water_3_0 / WaterNS_3_0",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_wtr.boot_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Water", "LiveEnable", "SM5GFX_P3_WATER_LIVE", "Water Live Toggle",
      "Instant A/B runtime toggle for physical water shaders",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_wtr.live_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Water.Enable", NULL, NULL },
    { "Water", "SsrEnable", "SM5GFX_P3_WATER_SSR", "Water Screen-Space Reflections",
      "Enable in-shader water SSR with 1024x1024 planar sky fallback",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_wtr.ssr_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Water.Enable", NULL, NULL },
    { "Water", "RefractEnable", "SM5GFX_P3_WATER_REFRACT", "Underwater Refraction",
      "Enable leak-free underwater depth refraction, Beer-Lambert absorption, and caustics",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_wtr.refract_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Water.Enable", NULL, NULL },
    { "Water", "FoamEnable", "SM5GFX_P3_WATER_FOAM", "Shoreline & Obstacle Foam",
      "Enable animated shoreline and obstacle contact foam",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_wtr.foam_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Water.Enable", NULL, NULL },
    { "Water", "CopyScale", "SM5GFX_P3_WATER_COPY_SCALE", "Opaque Snapshot Divider",
      "Resolution divider for opaque refraction/SSR snapshot (1=full-res, 2=half-res)",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_wtr.copy_scale, 0,
      1.0, 1.0, 2.0, 1.0, NULL, k_wtr_copy_scale_names, 2, "Water.Enable", NULL, NULL, k_wtr_copy_scale_vals },
    { "Water", "DepthHalf", "SM5GFX_P3_WATER_DEPTH_HALF", "Reuse Half-Res Depth",
      "1 = reuse Lighting half-res R32F depth at 0 ms (shipping default), 0 = full-res depth pass",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_wtr.depth_half, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Water.Enable", NULL, NULL },
    { "Water", "DebugView", NULL, "Water Debug View",
      "Visualize water intermediates (final / depth / refract / ssr / planar / fresnel / foam / normal / shadow)",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_wtr.debug_view, 0,
      0.0, 0.0, 8.0, 1.0, NULL, k_wtr_debug_names, WTR_DEBUG_COUNT, "Water.Enable", NULL, NULL },
    { "Water", "ProfileGpu", "SM5GFX_P3_WATER_PROFILE", "GPU Timestamp Profiler",
      "Enable D3D9 GPU timestamp queries for water capture passes (debug)",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_wtr.profile_gpu, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Water.Enable", NULL, NULL },
    { "Water", "TemporalJitter", NULL, "DLSS Temporal SSR Jitter",
      "Animate SSR raymarch IGN phase in DLSS mode (static in Native/MSAA)",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_wtr.temporal_jitter, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Water.Enable", NULL, NULL },

    /* Optical, Refraction, Foam & Specular */
    { "Water", "RefractStr", "SM5GFX_P3_WATER_REFR_STR", "Refraction Strength",
      "Underwater UV refraction distortion amplitude",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_wtr.refract_str, 0,
      0.032, 0.000, 0.150, 0.002, NULL, NULL, 0, "Water.RefractEnable", NULL, NULL },
    { "Water", "ClarityAbsorb", "SM5GFX_P3_WATER_CLARITY", "Global Absorption Clarity",
      "Beer-Lambert absorption density fallback when StageProfile is disabled",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_wtr.clarity_absorb, 0,
      2.00, 0.05, 24.00, 0.10, NULL, NULL, 0, "Water.RefractEnable", NULL, NULL },
    { "Water", "ShoreFeatherCm", "SM5GFX_P3_WATER_FEATHER", "Shoreline Feather (cm)",
      "Vertical water depth over which shoreline alpha smoothly feathers",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_wtr.shore_feather_cm, 0,
      22.0, 1.0, 200.0, 1.0, NULL, NULL, 0, "Water.Enable", NULL, NULL },
    { "Water", "NormalScale", "SM5GFX_P3_WATER_NORM", "Wave Normal Scale",
      "Water wave normal relief multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_wtr.normal_scale, 0,
      1.05, 0.10, 3.00, 0.05, NULL, NULL, 0, "Water.Enable", NULL, NULL },
    { "Water", "FresnelF0", "SM5GFX_P3_WATER_F0", "Physical Fresnel F0",
      "Schlick Fresnel reflectance at normal incidence (~0.020-0.030 for water)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_wtr.fresnel_f0, 0,
      0.028, 0.005, 0.350, 0.002, NULL, NULL, 0, "Water.Enable", NULL, NULL },
    { "Water", "ReflBoost", "SM5GFX_P3_WATER_REFL", "Reflection Brightness",
      "Multiplier on hybrid planar + SSR water reflections",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_wtr.refl_boost, 0,
      1.05, 0.00, 2.50, 0.05, NULL, NULL, 0, "Water.Enable", NULL, NULL },
    { "Water", "WaveDetailStr", "SM5GFX_P3_WATER_DETAIL", "Capillary Ripple Detail",
      "3rd-octave high-frequency capillary wave normal strength",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_wtr.wave_detail_str, 0,
      0.28, 0.00, 1.00, 0.02, NULL, NULL, 0, "Water.Enable", NULL, NULL },
    { "Water", "FoamStr", "SM5GFX_P3_WATER_FOAM_STR", "Foam Opacity",
      "Shoreline and obstacle contact foam opacity (shipping default: 0.10)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_wtr.foam_str, 0,
      0.10, 0.00, 1.50, 0.02, NULL, NULL, 0, "Water.FoamEnable", NULL, NULL },
    { "Water", "FoamWidthCm", "SM5GFX_P3_WATER_FOAM_W", "Foam Depth Band (cm)",
      "Vertical water depth band width for shoreline/obstacle contact foam",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_wtr.foam_width_cm, 0,
      42.0, 4.0, 250.0, 2.0, NULL, NULL, 0, "Water.FoamEnable", NULL, NULL },
    { "Water", "CausticsStr", "SM5GFX_P3_WATER_CAUSTICS", "Shallow Caustics Strength",
      "Sunlit shallow riverbed caustics intensity",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_wtr.caustics_str, 0,
      0.35, 0.00, 2.00, 0.05, NULL, NULL, 0, "Water.RefractEnable", NULL, NULL },
    { "Water", "SssStr", "SM5GFX_P3_WATER_SSS", "Wave Subsurface Scattering",
      "Backlit turquoise wave crest subsurface scattering intensity",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_wtr.sss_str, 0,
      0.38, 0.00, 2.00, 0.02, NULL, NULL, 0, "Water.Enable", NULL, NULL },
    { "Water", "GgxSpecScale", "SM5GFX_P3_WATER_SPEC", "Sun Glint Intensity",
      "Dual-lobe GGX sun/moon water sparkle multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_wtr.ggx_spec_scale, 0,
      0.75, 0.00, 4.00, 0.05, NULL, NULL, 0, "Water.Enable", NULL, NULL },
    { "Water", "GgxRoughSharp", "SM5GFX_P3_WATER_ROUGH", "Sun Sparkle Roughness",
      "Primary sharp sun glint roughness",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_wtr.ggx_rough_sharp, 0,
      0.045, 0.015, 0.350, 0.005, NULL, NULL, 0, "Water.Enable", NULL, NULL },
    { "Water", "SpecClampSdr", NULL, "SDR Glint Roll-off Knee",
      "Hue-preserving sun glint clamp in SDR mode (HDR uses 12.0 automatically)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_wtr.spec_clamp_sdr, 0,
      1.65, 0.25, 16.00, 0.05, NULL, NULL, 0, "Water.Enable", NULL, NULL },

    /* In-Shader Water SSR */
    { "Water", "SsrStr", "SM5GFX_P3_WATER_SSR_STR", "SSR Blend Weight",
      "SSR blend weight over planar sky reflection",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_wtr.ssr_str, 0,
      0.92, 0.00, 1.00, 0.02, NULL, NULL, 0, "Water.SsrEnable", NULL, NULL },
    { "Water", "SsrMaxDist", "SM5GFX_P3_WATER_SSR_DIST", "SSR Max Ray Distance",
      "Maximum SSR raymarch distance in world units (cm)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_wtr.ssr_max_dist, 0,
      30000.0, 400.0, 60000.0, 500.0, NULL, NULL, 0, "Water.SsrEnable", NULL, NULL },
    { "Water", "SsrThickness", "SM5GFX_P3_WATER_SSR_THICK", "SSR Hit Thickness (cm)",
      "Base depth-hit acceptance thickness in world units (cm)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_wtr.ssr_thickness, 0,
      48.0, 8.0, 400.0, 2.0, NULL, NULL, 0, "Water.SsrEnable", NULL, NULL },
    { "Water", "SsrNormalDamp", "SM5GFX_P3_WATER_SSR_NDAMP", "SSR Ripple Damping",
      "Wave normal tilt damping for stable architectural reflections",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_wtr.ssr_normal_damp, 0,
      0.30, 0.05, 1.00, 0.02, NULL, NULL, 0, "Water.SsrEnable", NULL, NULL },
    { "Water", "SsrFadeEnd", "SM5GFX_P3_WATER_SSR_FADE", "SSR Fadeout Distance",
      "World distance where SSR smoothly fades back to planar reflection",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_wtr.ssr_fade_end, 0,
      60000.0, 1000.0, 60000.0, 1000.0, NULL, NULL, 0, "Water.SsrEnable", NULL, NULL },
    { "Water", "SsrSteps", "SM5GFX_P3_WATER_SSR_STEPS", "SSR Raymarch Steps",
      "Coarse quadratic SSR raymarch step count (6..20)",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_wtr.ssr_steps, 0,
      14.0, 6.0, 20.0, 1.0, NULL, NULL, 0, "Water.SsrEnable", NULL, NULL },
};

void gfx_water_register_params(void)
{
    sm5_param_register_list(k_wtr_params, SM5_ARRAY_LEN(k_wtr_params));
}

void gfx_water_request_deps(void)
{
    if (g_wtr.boot_enable)
        gfx_depth_request_intz("water_phys");
}

int gfx_water_install(void)
{
    d3d_hub_lifecycle_t     lc;
    d3d_hub_shader_sub_t    sh;
    d3d_hub_pair_resolver_t pr;

    if (g_wtr_booted)
        return 1;

    if (!g_wtr.boot_enable) {
        g_wtr.live_enable = 0;
        SM5_LOGI("water", "disabled (Water.Enable=0)");
        return 0;
    }

    if (!d3d_hub_is_active() || !d3d_scene_pipe_is_active()) {
        SM5_LOGI("water", "skipped (requires d3d_hub + d3d_scene_pipe)");
        return 0;
    }

    if (!g_va.d3d.dat_dx9dev_ptr || !g_va.gfx.dat_rt_chain_ptr ||
        !g_va.fps.dat_view_ctx_ptr || !g_va.gfx.dat_scene_ptr) {
        SM5_LOGI("water", "skipped (required game VAs unavailable in current EXE profile)");
        return 0;
    }

    QueryPerformanceFrequency(&g_wtr_qpc_freq);
    QueryPerformanceCounter(&g_wtr_qpc_t0);

    /* Register opaque-split first so a failure leaves zero orphaned d3d_hub callbacks */
    if (!d3d_scene_pipe_reg_opaque_split(wtr_on_opaque_split)) {
        SM5_LOGW("water", "FAILED to register opaque-split callback");
        return 0;
    }

    memset(&lc, 0, sizeof(lc));
    lc.name                = "water_phys";
    lc.on_device_created   = wtr_on_device_created;
    lc.on_pre_reset        = wtr_on_pre_reset;
    lc.on_rt_chain_release = wtr_on_rt_chain_release;
    d3d_hub_reg_lifecycle(&lc);

    memset(&sh, 0, sizeof(sh));
    sh.name          = "water_phys";
    sh.want_slots    = D3D_SLOT_CREATE_VS | D3D_SLOT_CREATE_PS;
    sh.on_vs_created = wtr_on_vs_created;
    sh.on_ps_created = wtr_on_ps_created;
    d3d_hub_reg_shader(&sh);

    memset(&pr, 0, sizeof(pr));
    pr.name          = "water_phys";
    pr.resolve_pair  = wtr_resolve_pair;
    pr.on_pair_bound = wtr_on_pair_bound;
    d3d_hub_reg_pair_resolver(&pr);

    d3d_scene_pipe_reg_view_cb(wtr_on_view_cb);

    g_wtr_booted = 1;
    SM5_LOGI("water", "active (stage_prof=%d clarity=%.2f, live=%d ssr=%d(str=%.2f dist=%.0f steps=%d) "
             "refr=%d(str=%.3f cl=%.2f) foam=%d(str=%.2f w=%.0fcm) cscale=%d dhalf=%d)",
             gfx_stage_prof_is_active(), (double)gfx_stage_prof_water_clarity(),
             g_wtr.live_enable, g_wtr.ssr_enable,
             (double)g_wtr.ssr_str, (double)g_wtr.ssr_max_dist, g_wtr.ssr_steps,
             g_wtr.refract_enable, (double)g_wtr.refract_str, (double)g_wtr.clarity_absorb,
             g_wtr.foam_enable, (double)g_wtr.foam_str, (double)g_wtr.foam_width_cm,
             g_wtr.copy_scale, g_wtr.depth_half);
    return 1;
}

void gfx_water_shutdown(int proc_term)
{
    if (!g_wtr_booted)
        return;
    if (!proc_term)
        wtr_release_all("shutdown", 1);
    g_wtr_booted = 0;
}

int gfx_water_is_active(void)
{
    return (g_wtr_booted && g_wtr.live_enable) ? 1 : 0;
}
