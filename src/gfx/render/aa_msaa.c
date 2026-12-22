/* ============================================================================
 * aa_msaa.c - Hardware Scene MSAA (2x/4x/8x), Swapchain MSAA Bypass,
 *             Hardware Alpha-to-Coverage (ATOC), oC0.w-Only Alpha PS Stripper
 *             & Zero-Overhead INTZ Z-Replay
 *
 * Integrates exclusively through d3d_hub (lifecycle/shader/tracker) and
 * d3d_scene_pipe (MSAA backend). All game addresses come from g_va.*.
 *
 * XMM liveness audit (IDA read-only, SM5_clean_fix7.exe):
 *   All 3 active stub sites (0x4921CE, 0x40B4BB, 0x6268F7) have 0 live XMM
 *   registers across the call sites -> 0 runtime XMM save overhead.
 * ============================================================================ */
#include "aa_msaa.h"
#include "depth_intz.h"
#include "d3d/d3d_hub.h"
#include "d3d/d3d_scene_pipe.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"

#include <emmintrin.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ---- D3D9 Constants & Vtable Slots ---- */
#define D3DFMT_A8R8G8B8            21u
#define D3DFMT_X8R8G8B8            22u
#define D3DFMT_D24S8               75u
#define D3DFMT_A16B16G16R16F       113u
#define D3DFMT_FOURCC_NULL         0x4C4C554Eu /* 'N','U','L','L' */
#define D3DFMT_FOURCC_ATOC         0x434F5441u /* 'A','T','O','C' */
#define D3DDEVTYPE_HAL             1u
#define D3DRTYPE_SURFACE           1u
#define D3DUSAGE_RENDERTARGET      1u

#define D3DCLEAR_TARGET            1u
#define D3DCLEAR_ZBUFFER           2u
#define D3DCLEAR_STENCIL           4u

#define D3DTEXF_NONE               0u
#define D3DTEXF_POINT              1u

#define D3DRS_ZENABLE              7u
#define D3DRS_ZWRITEENABLE         14u
#define D3DRS_ALPHATESTENABLE      15u
#define D3DRS_SRCBLEND             19u
#define D3DRS_DESTBLEND            20u
#define D3DRS_CULLMODE             22u
#define D3DRS_ZFUNC                23u
#define D3DRS_ALPHAREF             24u
#define D3DRS_ALPHAFUNC            25u
#define D3DRS_ALPHABLENDENABLE     27u
#define D3DRS_MULTISAMPLEANTIALIAS 161u
#define D3DRS_COLORWRITEENABLE     168u
#define D3DRS_SCISSORTESTENABLE    174u
#define D3DRS_SLOPESCALEDEPTHBIAS  175u
#define D3DRS_ADAPTIVETESS_Y       181u
#define D3DRS_DEPTHBIAS            195u

#define D3D9_I9_CHECK_FMT          10
#define D3D9_I9_CHECK_MS           11

#define D3D9_VT_CREATE_RT          28
#define D3D9_VT_CREATE_DS          29
#define D3D9_VT_STRETCH_RECT       34
#define D3D9_VT_SET_RT             37
#define D3D9_VT_SET_DS             39
#define D3D9_VT_CLEAR              43
#define D3D9_VT_SET_VIEWPORT       47
#define D3D9_VT_GET_VIEWPORT       48
#define D3D9_VT_SET_RS             57
#define D3D9_VT_GET_RS             58
#define D3D9_VT_GET_TEX            64
#define D3D9_VT_SET_TEX            65
#define D3D9_VT_DRAW_PRIM          81
#define D3D9_VT_DRAW_IP            82
#define D3D9_VT_SET_VDECL          87
#define D3D9_VT_GET_VDECL          88
#define D3D9_VT_CREATE_VS          91
#define D3D9_VT_SET_VS             92
#define D3D9_VT_GET_VS             93
#define D3D9_VT_SET_VSCF           94
#define D3D9_VT_GET_VSCF           95
#define D3D9_VT_SET_VSCB           98
#define D3D9_VT_GET_VSCB           99
#define D3D9_VT_SET_STREAM         100
#define D3D9_VT_GET_STREAM         101
#define D3D9_VT_SET_INDICES        104
#define D3D9_VT_GET_INDICES        105
#define D3D9_VT_CREATE_PS          106
#define D3D9_VT_SET_PS             107
#define D3D9_VT_GET_PS             108
#define D3D9_VT_SET_PSCF           109
#define D3D9_VT_GET_PSCF           110

#define MSAA_MAX_Z_DRAWS           12288u
#define MSAA_MAX_Z_CHUNKS          49152u
#define MSAA_MAX_Z_FLOATS          (2u * 1024u * 1024u) /* 8 MiB flat float arena */
#define MSAA_VSC_MERGE_GAP         6u
#define MSAA_MAX_STREAMS           4
#define MSAA_PS_CONST_TRACK        32u /* c0..c31 (covers shadow-relocated c26 alpha-remap) */

typedef struct {
    DWORD X, Y, Width, Height;
    float MinZ, MaxZ;
} msaa_viewport_t;

/* ---- Runtime Config & Telemetry ---- */
typedef struct {
    int      req_samples;       /* 0, 2, 4, 8 (default 4) */
    int      live_enable;       /* 0/1 live toggle for scene MSAA */
    int      live_depth_replay; /* 0/1 live toggle for INTZ Z-Replay */
    int      live_depth_alpha;  /* 0=opaque, 1=always alpha foliage (default), 2=auto-DOF */
    int      live_atoc;         /* 0/1 live toggle for hardware ATOC */
    int      swapchain_boot;    /* 0/1 swapchain backbuffer MSAA (default 1) */
    int      req_quality;       /* MultiSampleQuality (default 0) */

    /* Read-only runtime telemetry */
    int      stat_active_samples;
    int      stat_active_quality;
    int      stat_rt_w;
    int      stat_rt_h;
    int      stat_null_rt_ok;
    int      stat_atoc_supported;
    uint32_t stat_z_draws_total;
    uint32_t stat_z_draws_opaque;
    uint32_t stat_z_draws_alpha;
    uint32_t stat_z_floats_used;
    uint32_t stat_z_us;
    uint32_t stat_z_replays;
    uint32_t stat_resolves;
    uint32_t stat_mismatch_guards;
    uint32_t stat_resets;
    uint32_t stat_z_overflows;
    uint32_t stat_z_chunks;
    uint32_t stat_z_vscb_sets;
    uint32_t stat_atoc_draws;
} msaa_cfg_t;

static msaa_cfg_t g_cfg = {
    4, 1, 1, 1, 1, 1, 0,
    0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

static int                   g_msaa_active    = 0;
static int                   g_ext_disabled   = 0;
static const char           *g_ext_dis_reason = NULL;
static gfx_msaa_hdr_bridge_t g_hdr_bridge;
static int                   g_has_hdr_bridge = 0;

/* Cached VAs for naked asm stubs */
static uintptr_t g_va_draw_lensflare     __attribute__((used)) = 0u;
static uintptr_t g_va_draw_effect_passes __attribute__((used)) = 0u;
static uintptr_t g_va_apply_color_write  __attribute__((used)) = 0u;
static volatile uint32_t g_in_msaa_flag  __attribute__((used)) = 0u;

static const char *const k_msaa_sample_names[] = { "Off", "2x MSAA", "4x MSAA", "8x MSAA" };
static const int         k_msaa_sample_vals[]  = { 0, 2, 4, 8 };
static const char *const k_depth_alpha_names[] = { "opaque_only", "always_alpha", "auto_dof" };

static const sm5_param_t k_msaa_params[] = {
    { "AntiAliasing", "MsaaSamples",     "SM5GFX_MSAA",             "Hardware MSAA Samples",
      "Hardware scene MSAA sample count (0=off, 2=2x, 4=4x, 8=8x)",
      SM5_PARAM_ENUM, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.req_samples, 0,
      4.0, 0.0, 8.0, 2.0, NULL, k_msaa_sample_names, 4, NULL, "Upscale.Enable", NULL, k_msaa_sample_vals },
    { "AntiAliasing", "MsaaEnable",      "SM5GFX_MSAA_LIVE",        "Scene MSAA Live Toggle",
      "Live A/B toggle for 3D battle scene MSAA (when MsaaSamples > 0)",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg.live_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "AntiAliasing.MsaaSamples", NULL, NULL },
    { "AntiAliasing", "MsaaSwapchain",   "SM5GFX_MSAA_SWAPCHAIN",   "Swapchain MSAA Bypass",
      "Enable hardware MSAA on swapchain backbuffer (FrontEnd/Camp) without disabling PostFx",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.swapchain_boot, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "AntiAliasing.MsaaSamples", NULL, NULL },
    { "AntiAliasing", "MsaaAtoc",        "SM5GFX_MSAA_ATOC",        "Alpha-to-Coverage (ATOC)",
      "Hardware Alpha-to-Coverage anti-aliasing for foliage, grass, and hair",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg.live_atoc, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "AntiAliasing.MsaaSamples", NULL, NULL },
    { "AntiAliasing", "MsaaDepthReplay", "SM5GFX_MSAA_DEPTH",       "INTZ Z-Replay",
      "Populate 1x INTZ depth buffer for soft particles, lens flare, DOF, and HUD occlusion",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.live_depth_replay, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "AntiAliasing.MsaaSamples", NULL, NULL },
    { "AntiAliasing", "MsaaDepthAlpha",  "SM5GFX_MSAA_DEPTH_ALPHA", "Z-Replay Alpha Foliage",
      "0=opaque only, 1=always alpha foliage (with oC0.w PS stripper), 2=auto when DOF active",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.live_depth_alpha, 0,
      1.0, 0.0, 2.0, 1.0, NULL, k_depth_alpha_names, 3, "AntiAliasing.MsaaDepthReplay", NULL, NULL },
    { "AntiAliasing", "MsaaQuality",     "SM5GFX_MSAA_QUALITY",     "MSAA Quality Level",
      "D3D9 MultiSampleQuality level (0 = standard)",
      SM5_PARAM_INT, SM5_APPLY_RESTART, SM5_PF_ADVANCED, &g_cfg.req_quality, 0,
      0.0, 0.0, 16.0, 1.0, NULL, NULL, 0, "AntiAliasing.MsaaSamples", NULL, NULL },
};

void gfx_msaa_register_params(void)
{
    sm5_param_register_list(k_msaa_params, SM5_ARRAY_LEN(k_msaa_params));
}

void gfx_msaa_set_hdr_bridge(const gfx_msaa_hdr_bridge_t *bridge)
{
    if (bridge) {
        g_hdr_bridge = *bridge;
        g_has_hdr_bridge = 1;
    } else {
        memset(&g_hdr_bridge, 0, sizeof(g_hdr_bridge));
        g_has_hdr_bridge = 0;
    }
}

void gfx_msaa_set_external_disable(const char *reason)
{
    g_ext_disabled   = 1;
    g_ext_dis_reason = reason ? reason : "external";
    SM5_LOGI("aa_msaa", "Disabled externally by '%s'", g_ext_dis_reason);
}

/* ---- D3D9 COM method typedefs ---- */
typedef long (__stdcall *pfn_iunknown_release_t)(void *obj);
typedef long (__stdcall *pfn_check_fmt_t)(void *d3d9, UINT adp, UINT devtype, UINT adpfmt, DWORD usage, UINT rtype, UINT chkfmt);
typedef long (__stdcall *pfn_check_ms_t)(void *d3d9, UINT adp, UINT devtype, UINT fmt, BOOL win, UINT ms, DWORD *pq);
typedef long (__stdcall *pfn_create_rt_t)(void *dev, UINT w, UINT h, UINT fmt, UINT ms, DWORD q, BOOL lockable, void **pp, void *sh);
typedef long (__stdcall *pfn_create_ds_t)(void *dev, UINT w, UINT h, UINT fmt, UINT ms, DWORD q, BOOL discard, void **pp, void *sh);
typedef long (__stdcall *pfn_stretch_rect_t)(void *dev, void *src, const RECT *sr, void *dst, const RECT *dr, UINT flt);
typedef long (__stdcall *pfn_set_rt_t)(void *dev, DWORD idx, void *surf);
typedef long (__stdcall *pfn_set_ds_t)(void *dev, void *surf);
typedef long (__stdcall *pfn_clear_t)(void *dev, DWORD cnt, const void *rects, DWORD flags, DWORD col, float z, DWORD st);
typedef long (__stdcall *pfn_set_vp_t)(void *dev, const msaa_viewport_t *vp);
typedef long (__stdcall *pfn_get_vp_t)(void *dev, msaa_viewport_t *vp);
typedef long (__stdcall *pfn_set_rs_t)(void *dev, DWORD state, DWORD val);
typedef long (__stdcall *pfn_get_rs_t)(void *dev, DWORD state, DWORD *val);
typedef long (__stdcall *pfn_set_tex_t)(void *dev, DWORD stage, void *tex);
typedef long (__stdcall *pfn_get_tex_t)(void *dev, DWORD stage, void **tex);
typedef long (__stdcall *pfn_draw_prim_t)(void *dev, UINT pt, UINT sv, UINT pc);
typedef long (__stdcall *pfn_draw_ip_t)(void *dev, UINT pt, INT bvi, UINT mvi, UINT nv, UINT si, UINT pc);
typedef long (__stdcall *pfn_set_vdecl_t)(void *dev, void *decl);
typedef long (__stdcall *pfn_get_vdecl_t)(void *dev, void **decl);
typedef long (__stdcall *pfn_create_vs_t)(void *dev, const DWORD *func, void **pp);
typedef long (__stdcall *pfn_set_vs_t)(void *dev, void *vs);
typedef long (__stdcall *pfn_get_vs_t)(void *dev, void **vs);
typedef long (__stdcall *pfn_set_vscf_t)(void *dev, UINT start, const float *data, UINT cnt);
typedef long (__stdcall *pfn_get_vscf_t)(void *dev, UINT start, float *data, UINT cnt);
typedef long (__stdcall *pfn_set_vscb_t)(void *dev, UINT start, const BOOL *data, UINT cnt);
typedef long (__stdcall *pfn_get_vscb_t)(void *dev, UINT start, BOOL *data, UINT cnt);
typedef long (__stdcall *pfn_set_stream_t)(void *dev, UINT sn, void *vb, UINT off, UINT stride);
typedef long (__stdcall *pfn_get_stream_t)(void *dev, UINT sn, void **vb, UINT *off, UINT *stride);
typedef long (__stdcall *pfn_set_idx_t)(void *dev, void *ib);
typedef long (__stdcall *pfn_get_idx_t)(void *dev, void **ib);
typedef long (__stdcall *pfn_create_ps_t)(void *dev, const DWORD *func, void **pp);
typedef long (__stdcall *pfn_set_ps_t)(void *dev, void *ps);
typedef long (__stdcall *pfn_get_ps_t)(void *dev, void **ps);
typedef long (__stdcall *pfn_set_pscf_t)(void *dev, UINT start, const float *data, UINT cnt);
typedef long (__stdcall *pfn_get_pscf_t)(void *dev, UINT start, float *data, UINT cnt);
typedef void (__thiscall *pfn_flush_batch_t)(void *ksg_dev);

/* Route all raw D3D9 device calls through d3d_hub_orig() (zero legacy vtable hook duplication) */
#define HUB_ORIG(slot) (d3d_hub_orig()->slot)

/* ---- Owned D3DPOOL_DEFAULT MSAA / Aux surfaces & cloned CDX9Surface wrappers ---- */
static void *g_surf_owner_rawdev   = NULL;
static int   g_surf_w              = 0;
static int   g_surf_h              = 0;
static int   g_surf_samples        = 0;
static int   g_surf_quality        = 0;
static int   g_surf_logged         = 0;
static int   g_caps_probed         = 0;
static int   g_null_rt_supported   = 0;
static int   g_atoc_supported      = 0;
static int   g_fp16_msaa_supported = 0;
static int   g_surf_is_fp16        = 0;

static void *g_msaa_color_raw = NULL;
static void *g_msaa_depth_raw = NULL;
static void *g_null_rt_raw    = NULL;
static void *g_aux_ds1x_raw   = NULL;

static unsigned char g_msaa_color_wrap[68];
static unsigned char g_msaa_depth_wrap[68];

/* Active per-view state */
static int      g_in_msaa_scene        = 0;
static int      g_z_subpass_depth      = 0;
static int      g_z_recording          = 0;
static int      g_z_replaying          = 0;
static int      g_z_rec_active         = 0;
static int      g_z_track_alpha        = 1;
static int      g_z_replayed_this_view = 0;
static int      g_atoc_cur_on          = 0;
static int      g_atoc_forced_ab0      = 0;
static uint32_t g_atoc_draws_cur       = 0;
static void    *g_cur_ksg_dev          = NULL;
static void    *g_cur_orig_rt_raw      = NULL;
static void    *g_cur_orig_ds_raw      = NULL;
static void    *g_bound_raw_rt0        = NULL;
static void    *g_bound_raw_ds         = NULL;

static inline void msaa_sync_rec_active(void)
{
    g_z_rec_active = (g_z_recording && !g_z_replaying && g_z_subpass_depth == 0) ? 1 : 0;
}

static inline int msaa_want_depth_alpha(void)
{
    int m = g_cfg.live_depth_alpha;
    if (m == 1) return 1;
    if (m == 2) return gfx_depth_is_dof_enabled() ? 1 : 0;
    return 0;
}


/* ---- R133/R158: Automatic D3D9 VS Bytecode oPos/Alpha Mask Cache & Alpha-Only PS Stripper ----
 * 1) Statically backward-slices each IDirect3DVertexShader9 once on first sight to find:
 *    - pos_mask[8]:   exact c0..c255 registers contributing to oPos (opaque Z-only replay)
 *    - alpha_mask[8]: exact c0..c255 registers contributing to oPos + oT0..2 + oD0 (alpha Z-replay)
 *    R158 fixes:
 *    - Proper D3D9 bytecode `ilen == 0` handling (else/endif/ret/endloop/endrep/break/nop have
 *      0 parameter tokens — forcing ilen=1 previously desynchronized the parser on vs_2_0/vs_3_0!).
 *    - Fixed-point backward taint with D3DSPR_ADDR (a0) tracking + vs_3_0 dcl_position support.
 *    - Safe relative-index span (rn..159 for bone palettes <104, rn..255 for cloth/instance >=104).
 *    - Full pointer-reuse immunity: cleared on BOTH device-reset AND rt-release (stage exit),
 *      plus evicted immediately by CreateVertexShader hook (vt[91]) on heap address reuse.
 * 2) Statically backward-slices each alpha-tested IDirect3DPixelShader9 from oC0.w to synthesize
 *    a tiny 4-8 instruction alpha-only PS (eliminating 5x 8192^2 shadow map fetches + lighting/fog
 *    during Z-Replay!) and exact 32-bit ps_cmask (c0..c31, including B89N-relocated c26). */
#define MSAA_VS_MASK_CACHE_CAP 256u
#define MSAA_PS_ALPHA_CACHE_CAP 128u
typedef long (__stdcall *pfn_shader_getfunc_t)(void *sh, void *pData, UINT *pSize);

typedef struct {
    void    *vs;
    uint32_t pos_mask[8];
    uint32_t alpha_mask[8];
} msaa_vs_mask_entry_t;

typedef struct {
    void    *orig_ps;
    void    *alpha_ps;    /* synthesized minimal oC0.w-only PS, or NULL -> fallback to orig_ps */
    uint32_t ps_cmask;    /* 32-bit mask of c0..c31 needed by oC0.w */
    uint8_t  uses_tex0;   /* 1 if s0 is sampled by oC0.w */
    uint8_t  synth_ok;    /* 1 if alpha_ps was synthesized */
    uint8_t  _pad[2];
} msaa_ps_alpha_entry_t;

static msaa_vs_mask_entry_t  g_vs_mask_cache[MSAA_VS_MASK_CACHE_CAP];
static uint32_t             g_vs_mask_count = 0;
static void                *g_vs_mask_mru_ptr = NULL;
static const uint32_t      *g_vs_mask_mru_pmask = NULL;
static const uint32_t      *g_vs_mask_mru_amask = NULL;
static const uint32_t       g_vs_mask_all_ones[8] = {
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu
};

static msaa_ps_alpha_entry_t g_ps_alpha_cache[MSAA_PS_ALPHA_CACHE_CAP];
static uint32_t             g_ps_alpha_count = 0;
static void                *g_ps_alpha_mru_ptr = NULL;
static const msaa_ps_alpha_entry_t *g_ps_alpha_mru_ent = NULL;
static const msaa_ps_alpha_entry_t  g_ps_alpha_fallback = { NULL, NULL, 0xFFFFFFFFu, 1u, 0u, {0, 0} };

static uint32_t             g_z_view_written_mask[8]; /* VS regs modified on rawdev during this view */
static uint32_t             g_z_union_pos_mask[8];    /* union of active VS masks of all recorded draws */
static const uint32_t      *g_z_last_or_pmask = NULL; /* R158: fast guard to guarantee union_pos_mask covers all recorded draws */
static uint32_t             g_z_view_ps_written_mask = 0; /* PS c0..c31 modified during this view */
static uint32_t             g_z_union_ps_mask = 0;        /* union of active PS alpha masks */
static const uint32_t      *g_trk_vs_pmask = g_vs_mask_all_ones; /* cached oPos mask for g_trk_vs */
static const uint32_t      *g_trk_vs_amask = g_vs_mask_all_ones; /* cached oPos+UV/alpha mask for g_trk_vs */
static int                  g_trk_full_valid = 0;     /* 1 while g_trk_* mirrors rawdev cleanly */

static void msaa_com_release(void **pp);

static void msaa_vs_mask_cache_clear(void)
{
    g_vs_mask_count     = 0;
    g_vs_mask_mru_ptr   = NULL;
    g_vs_mask_mru_pmask = NULL;
    g_vs_mask_mru_amask = NULL;
    g_trk_vs_pmask      = g_vs_mask_all_ones;
    g_trk_vs_amask      = g_vs_mask_all_ones;
}

static void msaa_vs_mask_cache_evict(void *vs)
{
    uint32_t i;
    if (!vs)
        return;
    if (g_vs_mask_mru_ptr == vs) {
        g_vs_mask_mru_ptr   = NULL;
        g_vs_mask_mru_pmask = NULL;
        g_vs_mask_mru_amask = NULL;
    }
    for (i = 0; i < g_vs_mask_count; ++i) {
        if (g_vs_mask_cache[i].vs == vs) {
            if (i + 1u < g_vs_mask_count)
                g_vs_mask_cache[i] = g_vs_mask_cache[g_vs_mask_count - 1u];
            g_vs_mask_count--;
            if (g_vs_mask_mru_ptr != NULL) {
                /* Last slot may have moved; clear MRU pointer safely */
                g_vs_mask_mru_ptr   = NULL;
                g_vs_mask_mru_pmask = NULL;
                g_vs_mask_mru_amask = NULL;
            }
            return;
        }
    }
}

static void msaa_ps_alpha_cache_clear(void)
{
    uint32_t i;
    for (i = 0; i < g_ps_alpha_count; ++i) {
        if (g_ps_alpha_cache[i].alpha_ps)
            msaa_com_release(&g_ps_alpha_cache[i].alpha_ps);
    }
    g_ps_alpha_count   = 0;
    g_ps_alpha_mru_ptr = NULL;
    g_ps_alpha_mru_ent = NULL;
}

static void msaa_ps_alpha_cache_evict(void *ps)
{
    uint32_t i;
    if (!ps)
        return;
    if (g_ps_alpha_mru_ptr == ps) {
        g_ps_alpha_mru_ptr = NULL;
        g_ps_alpha_mru_ent = NULL;
    }
    for (i = 0; i < g_ps_alpha_count; ++i) {
        if (g_ps_alpha_cache[i].orig_ps == ps) {
            if (g_ps_alpha_cache[i].alpha_ps)
                msaa_com_release(&g_ps_alpha_cache[i].alpha_ps);
            if (i + 1u < g_ps_alpha_count)
                g_ps_alpha_cache[i] = g_ps_alpha_cache[g_ps_alpha_count - 1u];
            g_ps_alpha_count--;
            g_ps_alpha_mru_ptr = NULL;
            g_ps_alpha_mru_ent = NULL;
            return;
        }
    }
}

static int msaa_vs_is_non_alu_op(uint16_t op)
{
    switch (op) {
        case 0x0000u: /* NOP */
        case 0x0019u: /* CALL */
        case 0x001Au: /* CALLNZ */
        case 0x001Bu: /* LOOP */
        case 0x001Cu: /* RET */
        case 0x001Du: /* ENDLOOP */
        case 0x001Eu: /* LABEL */
        case 0x001Fu: /* DCL */
        case 0x0026u: /* REP */
        case 0x0027u: /* ENDREP */
        case 0x0028u: /* IF */
        case 0x0029u: /* IFC */
        case 0x002Au: /* ELSE */
        case 0x002Bu: /* ENDIF */
        case 0x002Cu: /* BREAK */
        case 0x002Du: /* BREAKC */
        case 0x002Fu: /* DEFB */
        case 0x0030u: /* DEFI */
        case 0x0051u: /* DEF */
        case 0x0052u: /* DEFI (alt) */
        case 0x0053u: /* DEFB (alt) */
            return 1;
        default:
            return 0;
    }
}

static void msaa_vs_analyze_masks(void *vs, uint32_t out_pos[8], uint32_t out_alpha[8])
{
    typedef struct {
        uint16_t op;
        uint8_t  dst_type;
        uint8_t  nsrc;
        uint16_t dst_num;
        uint8_t  src_type[4];
        uint8_t  src_rel[4];
        uint16_t src_num[4];
    } vs_ins_t;

    static DWORD    s_code[4096];
    static vs_ins_t s_ins[512];
    void **vt;
    pfn_shader_getfunc_t fn_getfn;
    UINT sz = sizeof(s_code);
    UINT ndw, i, nins = 0;
    UINT ver_major;
    uint16_t pos_out_num = 0;
    uint32_t alpha_out_mask = 0; /* vs_3_0 output regs carrying TEXCOORD0..2 or COLOR0 */
    int mode;

    memset(out_pos,   0xFF, 8 * sizeof(uint32_t));
    memset(out_alpha, 0xFF, 8 * sizeof(uint32_t));
    if (!vs)
        return;
    vt = *(void ***)vs;
    if (!vt)
        return;
    fn_getfn = (pfn_shader_getfunc_t)vt[4]; /* IDirect3DVertexShader9::GetFunction */
    if (!fn_getfn || fn_getfn(vs, s_code, &sz) != 0 || sz < 8u || sz > sizeof(s_code))
        return;

    ndw = sz >> 2;
    if ((s_code[0] >> 16) != 0xFFFEu) /* must be vs_x_x */
        return;
    ver_major = (s_code[0] >> 8) & 0xFFu;
    if (ver_major < 2u) /* vs_1_x lacks instruction length field -> stay conservative */
        return;

    i = 1u;
    while (i < ndw) {
        DWORD tok = s_code[i];
        uint16_t op = (uint16_t)(tok & 0xFFFFu);
        UINT ilen;
        if (op == 0xFFFFu) /* D3DSIO_END */
            break;
        if (op == 0xFFFEu) { /* D3DSIO_COMMENT */
            i += 1u + ((tok >> 16) & 0x7FFFu);
            continue;
        }
        /* R158 FIX: Do NOT force ilen=1 when ilen==0! else/endif/ret/endloop/endrep/break/nop
         * legitimately have 0 parameter tokens in vs_2_0/vs_3_0! */
        ilen = (tok >> 24) & 0xFu;
        if (i + 1u + ilen > ndw)
            return; /* malformed -> stay all-ones */

        if (op == 0x001Fu && ilen >= 2u) { /* DCL */
            DWORD sem = s_code[i + 1u];
            DWORD dt  = s_code[i + 2u];
            uint8_t  rt   = (uint8_t)(((dt >> 28) & 0x7u) | ((dt >> 8) & 0x18u));
            uint16_t rn   = (uint16_t)(dt & 0x7FFu);
            uint32_t use  = sem & 0x1Fu;
            uint32_t uidx = (sem >> 16) & 0xFu;
            if (rt == 6u && rn < 32u) { /* D3DSPR_OUTPUT (vs_3_0) */
                if (use == 0u && uidx == 0u)
                    pos_out_num = rn;
                else if ((use == 5u && uidx <= 2u) || (use == 10u && uidx == 0u))
                    alpha_out_mask |= (1u << rn);
            }
        } else if (!msaa_vs_is_non_alu_op(op) && ilen >= 1u) {
            UINT idx = 1u;
            DWORD dt = s_code[i + idx];
            vs_ins_t *ins;
            if (nins >= 512u)
                return; /* too long -> stay conservatively all-ones */
            ins = &s_ins[nins];
            ins->op       = op;
            ins->dst_type = (uint8_t)(((dt >> 28) & 0x7u) | ((dt >> 8) & 0x18u));
            ins->dst_num  = (uint16_t)(dt & 0x7FFu);
            ins->nsrc     = 0;
            idx++;
            if ((dt & 0x2000u) != 0u) idx++;
            while (idx <= ilen && ins->nsrc < 4u) {
                DWORD st = s_code[i + idx];
                uint8_t  rt  = (uint8_t)(((st >> 28) & 0x7u) | ((st >> 8) & 0x18u));
                uint16_t rn  = (uint16_t)(st & 0x7FFu);
                uint8_t  rel = (uint8_t)((st & 0x2000u) ? 1u : 0u);
                ins->src_type[ins->nsrc] = rt;
                ins->src_num[ins->nsrc]  = rn;
                ins->src_rel[ins->nsrc]  = rel;
                ins->nsrc++;
                idx++;
                if (rel) idx++;
            }
            nins++;
        }
        i += 1u + ilen;
    }

    if (nins == 0u)
        return;

    for (mode = 0; mode < 2; ++mode) {
        uint32_t *dst_mask = (mode == 0) ? out_pos : out_alpha;
        uint32_t taint_temp = 0;
        int      taint_addr = 0;
        UINT     pass;
        uint32_t any_bit = 0;

        memset(dst_mask, 0, 8 * sizeof(uint32_t));
        for (pass = 0; pass < 16u; ++pass) {
            uint32_t prev_temp = taint_temp;
            int      prev_addr = taint_addr;
            int k;
            for (k = (int)nins - 1; k >= 0; --k) {
                const vs_ins_t *ins = &s_ins[k];
                int is_tainted = 0;
                uint8_t s;
                if (ver_major < 3u) {
                    if (ins->dst_type == 4u && ins->dst_num == 0u) {
                        is_tainted = 1; /* oPos (VS 2.0 RASTOUT:0) */
                    } else if (mode == 1 &&
                               ((ins->dst_type == 6u && ins->dst_num <= 2u) ||
                                (ins->dst_type == 5u && ins->dst_num == 0u))) {
                        is_tainted = 1; /* oT0..oT2, oD0 for alpha-tested PS */
                    }
                } else {
                    if (ins->dst_type == 6u && ins->dst_num == pos_out_num) {
                        is_tainted = 1;
                    } else if (mode == 1 && ins->dst_type == 6u && ins->dst_num < 32u &&
                               ((alpha_out_mask >> ins->dst_num) & 1u) != 0u) {
                        is_tainted = 1;
                    }
                }
                if (!is_tainted) {
                    if (ins->dst_type == 0u && ins->dst_num < 32u &&
                        (taint_temp & (1u << ins->dst_num)) != 0u) {
                        is_tainted = 1;
                    } else if (ins->dst_type == 3u && taint_addr) {
                        is_tainted = 1; /* D3DSPR_ADDR (a0): e.g. c104 feeding mova a0.x */
                    }
                }
                if (!is_tainted)
                    continue;

                for (s = 0; s < ins->nsrc; ++s) {
                    uint8_t  rt = ins->src_type[s];
                    uint16_t rn = ins->src_num[s];
                    if (ins->src_rel[s])
                        taint_addr = 1;
                    if (rt == 0u && rn < 32u) {
                        taint_temp |= (1u << rn);
                    } else if (rt == 2u) { /* D3DSPR_CONST */
                        if (ins->src_rel[s]) {
                            /* R158: Bone palettes (<104) can span up to c159 (52 bones);
                             * cloth/high palettes (>=104) can span up to c255! */
                            UINT r, rend = (rn < 104u) ? 160u : 256u;
                            for (r = (UINT)rn; r < rend; ++r)
                                dst_mask[r >> 5] |= (1u << (r & 31u));
                        } else {
                            UINT span = (ins->op >= 0x0014u && ins->op <= 0x0018u) ? 4u : 1u;
                            UINT r, rend = (UINT)rn + span;
                            if (rend > 256u) rend = 256u;
                            for (r = (UINT)rn; r < rend; ++r)
                                dst_mask[r >> 5] |= (1u << (r & 31u));
                        }
                    }
                }
            }
            if (taint_temp == prev_temp && taint_addr == prev_addr)
                break;
        }

        for (i = 0; i < 8u; ++i)
            any_bit |= dst_mask[i];
        if (any_bit == 0u)
            memset(dst_mask, 0xFF, 8 * sizeof(uint32_t));
    }
}

static inline void msaa_get_vs_masks(void *vs, const uint32_t **out_pmask, const uint32_t **out_amask)
{
    uint32_t i;
    if (!vs) {
        *out_pmask = g_vs_mask_all_ones;
        *out_amask = g_vs_mask_all_ones;
        return;
    }
    if (vs == g_vs_mask_mru_ptr) {
        *out_pmask = g_vs_mask_mru_pmask;
        *out_amask = g_vs_mask_mru_amask;
        return;
    }
    for (i = 0; i < g_vs_mask_count; ++i) {
        if (g_vs_mask_cache[i].vs == vs) {
            g_vs_mask_mru_ptr   = vs;
            g_vs_mask_mru_pmask = g_vs_mask_cache[i].pos_mask;
            g_vs_mask_mru_amask = g_vs_mask_cache[i].alpha_mask;
            *out_pmask = g_vs_mask_mru_pmask;
            *out_amask = g_vs_mask_mru_amask;
            return;
        }
    }
    if (g_vs_mask_count < MSAA_VS_MASK_CACHE_CAP) {
        msaa_vs_mask_entry_t *e = &g_vs_mask_cache[g_vs_mask_count++];
        e->vs = vs;
        msaa_vs_analyze_masks(vs, e->pos_mask, e->alpha_mask);
        g_vs_mask_mru_ptr   = vs;
        g_vs_mask_mru_pmask = e->pos_mask;
        g_vs_mask_mru_amask = e->alpha_mask;
        *out_pmask = e->pos_mask;
        *out_amask = e->alpha_mask;
        return;
    }
    *out_pmask = g_vs_mask_all_ones;
    *out_amask = g_vs_mask_all_ones;
}

/* ---- R158: Automatic oC0.w-Only Alpha-Test Pixel Shader Stripper ----
 * Strips 58-62 instruction B89N dual-cascade PCF shadow + lighting + fog pixel shaders
 * down to ~4-8 instructions (1 diffuse texld on s0, ZERO 8192^2 shadow map fetches!)
 * producing 100% bit-identical oC0.w for hardware alpha-test during Z-Replay. */
static int msaa_ps_is_componentwise_alu(uint16_t op)
{
    switch (op) {
        case 0x0001u: /* MOV */
        case 0x0002u: /* ADD */
        case 0x0003u: /* SUB */
        case 0x0004u: /* MAD */
        case 0x0005u: /* MUL */
        case 0x0006u: /* RCP */
        case 0x0007u: /* RSQ */
        case 0x000Au: /* MIN */
        case 0x000Bu: /* MAX */
        case 0x000Cu: /* SLT */
        case 0x000Du: /* SGE */
        case 0x000Eu: /* EXP */
        case 0x000Fu: /* LOG */
        case 0x0012u: /* LRP */
        case 0x0013u: /* FRC */
        case 0x0020u: /* POW */
        case 0x0023u: /* ABS */
        case 0x004Eu: /* EXP2 */
        case 0x004Fu: /* LOG2 */
        case 0x0058u: /* CMP */
            return 1;
        default:
            return 0;
    }
}

static void msaa_ps_build_alpha_entry(void *rawdev, void *ps, msaa_ps_alpha_entry_t *ent)
{
    typedef struct {
        uint16_t op;
        uint16_t start_tok;
        uint8_t  ntoks;
        uint8_t  dst_type;
        uint8_t  dst_num;
        uint8_t  dst_wmask;
        uint8_t  need_ch;
        uint8_t  nsrc;
        uint8_t  src_type[4];
        uint8_t  src_num[4];
    } ps_ins_t;

    typedef struct {
        uint16_t start_tok;
        uint8_t  ntoks;
        uint8_t  reg_type;
        uint8_t  reg_num;
    } ps_meta_t;

    static DWORD     s_code[4096];
    static DWORD     s_out[1024];
    static ps_ins_t  s_ins[256];
    static ps_meta_t s_defs[64];
    static ps_meta_t s_dcls[32];

    void **vt;
    pfn_shader_getfunc_t fn_getfn;
    UINT sz = sizeof(s_code);
    UINT ndw, i, nins = 0, ndefs = 0, ndcls = 0, out_n = 0;
    uint32_t live_r[32];
    uint8_t  oc0_live = 0x8u; /* channel w (bit 3) */
    uint32_t def_mask = 0;
    uint32_t used_c_mask = 0;
    uint32_t used_s_mask = 0;
    uint32_t used_t_mask = 0;
    uint32_t used_v_mask = 0;
    int      oc0_written = 0;
    int      k;

    ent->orig_ps   = ps;
    ent->alpha_ps  = NULL;
    ent->ps_cmask  = 0xFFFFFFFFu;
    ent->uses_tex0 = 1u;
    ent->synth_ok  = 0u;

    if (!rawdev || !ps || !HUB_ORIG(CreatePS))
        return;
    vt = *(void ***)ps;
    if (!vt)
        return;
    fn_getfn = (pfn_shader_getfunc_t)vt[4]; /* IDirect3DPixelShader9::GetFunction */
    if (!fn_getfn || fn_getfn(ps, s_code, &sz) != 0 || sz < 8u || sz > sizeof(s_code))
        return;

    ndw = sz >> 2;
    if ((s_code[0] >> 16) != 0xFFFFu) /* must be ps_x_x */
        return;
    if (((s_code[0] >> 8) & 0xFFu) != 2u) /* synthesize ps_2_0 / ps_2_x only; ps_3_0 falls back cleanly */
        return;

    i = 1u;
    while (i < ndw) {
        DWORD tok = s_code[i];
        uint16_t op = (uint16_t)(tok & 0xFFFFu);
        UINT ilen;
        if (op == 0xFFFFu)
            break;
        if (op == 0xFFFEu) {
            i += 1u + ((tok >> 16) & 0x7FFFu);
            continue;
        }
        ilen = (tok >> 24) & 0xFu;
        if (i + 1u + ilen > ndw)
            return;

        if (op == 0x0051u && ilen >= 5u) { /* DEF */
            uint16_t rn = (uint16_t)(s_code[i + 1u] & 0x7FFu);
            if (ndefs >= 64u || rn >= 32u)
                return;
            s_defs[ndefs].start_tok = (uint16_t)i;
            s_defs[ndefs].ntoks     = (uint8_t)(1u + ilen);
            s_defs[ndefs].reg_type  = 2u;
            s_defs[ndefs].reg_num   = (uint8_t)rn;
            def_mask |= (1u << rn);
            ndefs++;
        } else if (op == 0x001Fu && ilen >= 1u) { /* DCL */
            DWORD dt = s_code[i + ilen];
            uint8_t  rt = (uint8_t)(((dt >> 28) & 0x7u) | ((dt >> 8) & 0x18u));
            uint16_t rn = (uint16_t)(dt & 0x7FFu);
            if (ndcls >= 32u || rn >= 32u)
                return;
            s_dcls[ndcls].start_tok = (uint16_t)i;
            s_dcls[ndcls].ntoks     = (uint8_t)(1u + ilen);
            s_dcls[ndcls].reg_type  = rt;
            s_dcls[ndcls].reg_num   = (uint8_t)rn;
            ndcls++;
        } else if (op == 0x0000u) {
            /* NOP */
        } else if (op == 0x0041u || /* TEXKILL */
                   (op >= 0x0019u && op <= 0x001Eu) ||
                   (op >= 0x0026u && op <= 0x002Du)) {
            /* Flow control or texkill -> fallback to original PS cleanly */
            return;
        } else if (ilen >= 1u) {
            DWORD dt = s_code[i + 1u];
            uint8_t  drt = (uint8_t)(((dt >> 28) & 0x7u) | ((dt >> 8) & 0x18u));
            uint16_t drn = (uint16_t)(dt & 0x7FFu);
            uint8_t  dwm = (uint8_t)((dt >> 16) & 0xFu);
            ps_ins_t *ins;
            UINT idx;
            if (drt == 9u || (dt & 0x2000u) != 0u || nins >= 256u || drn >= 32u)
                return; /* oDepth / relative / overflow -> fallback */
            ins = &s_ins[nins];
            ins->op        = op;
            ins->start_tok = (uint16_t)i;
            ins->ntoks     = (uint8_t)(1u + ilen);
            ins->dst_type  = drt;
            ins->dst_num   = (uint8_t)drn;
            ins->dst_wmask = dwm;
            ins->need_ch   = 0;
            ins->nsrc      = 0;
            for (idx = 2u; idx <= ilen; ++idx) {
                DWORD st = s_code[i + idx];
                uint8_t  srt = (uint8_t)(((st >> 28) & 0x7u) | ((st >> 8) & 0x18u));
                uint16_t srn = (uint16_t)(st & 0x7FFu);
                if ((st & 0x2000u) != 0u || ins->nsrc >= 4u || srn >= 32u)
                    return;
                ins->src_type[ins->nsrc] = srt;
                ins->src_num[ins->nsrc]  = (uint8_t)srn;
                ins->nsrc++;
            }
            nins++;
        }
        i += 1u + ilen;
    }

    if (nins == 0u)
        return;

    /* Exact backward per-channel liveness from oC0.w (bit 3) */
    memset(live_r, 0, sizeof(live_r));
    for (k = (int)nins - 1; k >= 0; --k) {
        ps_ins_t *ins = &s_ins[k];
        uint8_t need = 0;
        uint8_t s;

        if (ins->dst_type == 8u && ins->dst_num == 0u) {
            need = (uint8_t)(ins->dst_wmask & oc0_live);
            if (!need)
                continue;
            /* Only support final `mov oC0, src` cleanly so we can replicate .w to .xyzw */
            if (ins->op != 0x0001u || ins->nsrc != 1u)
                return;
            oc0_live &= (uint8_t)~ins->dst_wmask;
            oc0_written = 1;
        } else if (ins->dst_type == 0u) {
            need = (uint8_t)(ins->dst_wmask & live_r[ins->dst_num]);
            if (!need)
                continue;
            live_r[ins->dst_num] &= (uint8_t)~ins->dst_wmask;
        } else {
            continue;
        }

        ins->need_ch = need;
        for (s = 0; s < ins->nsrc; ++s) {
            DWORD st = s_code[ins->start_tok + 2u + s];
            uint8_t sw[4];
            uint8_t rm = 0;
            sw[0] = (uint8_t)((st >> 16) & 3u);
            sw[1] = (uint8_t)((st >> 18) & 3u);
            sw[2] = (uint8_t)((st >> 20) & 3u);
            sw[3] = (uint8_t)((st >> 22) & 3u);
            if (ins->op == 0x0042u) { /* TEXLD */
                rm = (s == 0u) ? 0x7u : 0xFu;
            } else if (ins->op == 0x0008u) { /* DP3 */
                rm = (uint8_t)((1u << sw[0]) | (1u << sw[1]) | (1u << sw[2]));
            } else if (ins->op == 0x0009u) { /* DP4 */
                rm = (uint8_t)((1u << sw[0]) | (1u << sw[1]) | (1u << sw[2]) | (1u << sw[3]));
            } else if (ins->op == 0x0059u) { /* DP2ADD */
                rm = (s < 2u) ? (uint8_t)((1u << sw[0]) | (1u << sw[1])) : (uint8_t)(1u << sw[0]);
            } else if (msaa_ps_is_componentwise_alu(ins->op)) {
                int c;
                for (c = 0; c < 4; ++c) {
                    if ((need & (1u << c)) != 0u)
                        rm |= (uint8_t)(1u << sw[c]);
                }
            } else {
                rm = 0xFu;
            }

            if (ins->src_type[s] == 0u)
                live_r[ins->src_num[s]] |= rm;
            else if (ins->src_type[s] == 2u)
                used_c_mask |= (1u << ins->src_num[s]);
            else if (ins->src_type[s] == 10u)
                used_s_mask |= (1u << ins->src_num[s]);
            else if (ins->src_type[s] == 3u)
                used_t_mask |= (1u << ins->src_num[s]);
            else if (ins->src_type[s] == 1u)
                used_v_mask |= (1u << ins->src_num[s]);
        }
    }

    if (!oc0_written || oc0_live != 0u)
        return;
    /* Only synthesize if alpha depends solely on sampler s0 (or no sampler at all) */
    if ((used_s_mask & ~1u) != 0u)
        return;

    /* Emit minimal ps_2_0 bytecode */
    s_out[out_n++] = s_code[0];
    for (i = 0; i < ndefs; ++i) {
        if ((used_c_mask & (1u << s_defs[i].reg_num)) != 0u) {
            if (out_n + s_defs[i].ntoks + 1u >= 1024u)
                return;
            memcpy(&s_out[out_n], &s_code[s_defs[i].start_tok], s_defs[i].ntoks * sizeof(DWORD));
            out_n += s_defs[i].ntoks;
        }
    }
    for (i = 0; i < ndcls; ++i) {
        int keep = 0;
        if (s_dcls[i].reg_type == 10u && ((used_s_mask >> s_dcls[i].reg_num) & 1u) != 0u)
            keep = 1;
        else if (s_dcls[i].reg_type == 3u && ((used_t_mask >> s_dcls[i].reg_num) & 1u) != 0u)
            keep = 1;
        else if (s_dcls[i].reg_type == 1u && ((used_v_mask >> s_dcls[i].reg_num) & 1u) != 0u)
            keep = 1;
        if (keep) {
            if (out_n + s_dcls[i].ntoks + 1u >= 1024u)
                return;
            memcpy(&s_out[out_n], &s_code[s_dcls[i].start_tok], s_dcls[i].ntoks * sizeof(DWORD));
            out_n += s_dcls[i].ntoks;
        }
    }
    for (i = 0; i < nins; ++i) {
        const ps_ins_t *ins = &s_ins[i];
        DWORD *dst_p;
        if (ins->need_ch == 0u)
            continue;
        if (out_n + ins->ntoks + 1u >= 1024u)
            return;
        dst_p = &s_out[out_n];
        memcpy(dst_p, &s_code[ins->start_tok], ins->ntoks * sizeof(DWORD));
        if (ins->dst_type == 8u && ins->dst_num == 0u) {
            /* `mov oC0, src` -> write full .xyzw, replicating the w-source component to all 4 lanes */
            uint32_t wch = (dst_p[2] >> 22) & 3u;
            uint32_t rep = wch | (wch << 2) | (wch << 4) | (wch << 6);
            dst_p[1] = (dst_p[1] & ~0x000F0000u) | 0x000F0000u;
            dst_p[2] = (dst_p[2] & ~0x00FF0000u) | (rep << 16);
        } else if (ins->dst_type == 0u && msaa_ps_is_componentwise_alu(ins->op) &&
                   ins->need_ch != ins->dst_wmask) {
            /* Narrow component-wise write mask to strictly live channels so ps_2_0 validator
             * never complains about uninitialized dead xyz channels! */
            dst_p[1] = (dst_p[1] & ~0x000F0000u) | ((DWORD)ins->need_ch << 16);
        }
        out_n += ins->ntoks;
    }
    s_out[out_n++] = 0x0000FFFFu; /* D3DSIO_END */

    {
        void *new_ps = NULL;
        long hr = HUB_ORIG(CreatePS)(rawdev, s_out, &new_ps);
        if (hr == 0 && new_ps != NULL) {
            ent->alpha_ps  = new_ps;
            ent->ps_cmask  = used_c_mask & ~def_mask;
            ent->uses_tex0 = (used_s_mask & 1u) ? 1u : 0u;
            ent->synth_ok  = 1u;
            SM5_LOGI("aa_msaa", "alpha-Z PS synth %p -> %p (ops=%u->%u cmask=0x%08X tex0=%u)",
                  ps, new_ps, nins, out_n, ent->ps_cmask, (unsigned)ent->uses_tex0);
        }
    }
}

static inline const msaa_ps_alpha_entry_t *msaa_get_ps_alpha_info(void *rawdev, void *ps)
{
    uint32_t i;
    if (!ps)
        return &g_ps_alpha_fallback;
    if (ps == g_ps_alpha_mru_ptr)
        return g_ps_alpha_mru_ent;
    for (i = 0; i < g_ps_alpha_count; ++i) {
        if (g_ps_alpha_cache[i].orig_ps == ps) {
            g_ps_alpha_mru_ptr = ps;
            g_ps_alpha_mru_ent = &g_ps_alpha_cache[i];
            return g_ps_alpha_mru_ent;
        }
    }
    if (g_ps_alpha_count < MSAA_PS_ALPHA_CACHE_CAP) {
        msaa_ps_alpha_entry_t *e = &g_ps_alpha_cache[g_ps_alpha_count++];
        msaa_ps_build_alpha_entry(rawdev, ps, e);
        g_ps_alpha_mru_ptr = ps;
        g_ps_alpha_mru_ent = e;
        return e;
    }
    return &g_ps_alpha_fallback;
}

typedef struct {
    void *vb;
    UINT  offset;
    UINT  stride;
} msaa_stream_t;

typedef struct {
    uint16_t start_reg;
    uint16_t count;
    uint32_t float_off;
    uint8_t  is_ps;     /* 0 = VS constant chunk, 1 = PS constant chunk */
    uint8_t  _pad[3];
} msaa_cchunk_t;

typedef struct {
    uint8_t  is_indexed;
    uint8_t  is_alpha;
    uint8_t  prim_type;
    uint8_t  cull_mode;
    uint8_t  z_func;
    uint8_t  alpha_func;
    uint8_t  alpha_ref;
    uint8_t  stream_mask;

    uint16_t vs_bool_mask; /* b0..b15 (b0 = bSkin!) */
    uint16_t _pad2;
    DWORD    depth_bias;
    DWORD    slope_bias;

    void    *vs;
    void    *vdecl;
    void    *ib;
    void    *ps;        /* only used if is_alpha */
    void    *tex0;      /* only used if is_alpha */
    msaa_stream_t streams[MSAA_MAX_STREAMS];

    INT      base_vtx;
    UINT     min_vtx;
    UINT     num_verts;
    UINT     start_idx;
    UINT     prim_count;

    uint32_t chunk_first;
    uint32_t chunk_count;
} msaa_zdraw_t;

/* Live shadow state while g_in_msaa_scene == 1 */
static DWORD        g_trk_zenable     = 1;
static DWORD        g_trk_zwrite      = 1;
static DWORD        g_trk_zfunc       = 4;
static DWORD        g_trk_cull        = 2;
static DWORD        g_trk_atest       = 0;
static DWORD        g_trk_aref        = 0;
static DWORD        g_trk_afunc       = 5;
static DWORD        g_trk_ablend      = 0;
static DWORD        g_trk_srcblend    = 5; /* D3DBLEND_SRCALPHA */
static DWORD        g_trk_destblend   = 6; /* D3DBLEND_INVSRCALPHA */
static DWORD        g_trk_depth_bias  = 0;
static DWORD        g_trk_slope_bias  = 0;
static void        *g_trk_vs          = NULL;
static void        *g_trk_ps          = NULL;
static void        *g_trk_vdecl       = NULL;
static void        *g_trk_ib          = NULL;
static void        *g_trk_tex0        = NULL;
static msaa_stream_t g_trk_streams[MSAA_MAX_STREAMS];
static uint8_t      g_trk_stream_mask = 0;

static uint16_t     g_init_vsb_mask   = 0;
static uint16_t     g_trk_vsb_mask    = 0;

static float        g_trk_vsc[256 * 4];
static float        g_init_vsc[256 * 4];
static uint32_t     g_trk_vs_dirty[8]; /* 256 bits */

static float        g_trk_psc[MSAA_PS_CONST_TRACK * 4];
static float        g_init_psc[MSAA_PS_CONST_TRACK * 4];
static uint32_t     g_trk_ps_dirty = 0; /* 16 bits */

/* Preallocated flat arenas (VirtualAlloc once on first use, 0 per-frame allocs) */
static msaa_zdraw_t  *g_z_draws  = NULL;
static msaa_cchunk_t *g_z_chunks = NULL;
static float        *g_z_floats = NULL;
static uint32_t      g_z_ndraws = 0;
static uint32_t      g_z_nchunks = 0;
static uint32_t      g_z_nfloats = 0;

static LARGE_INTEGER g_qpc_freq;


static void msaa_com_release(void **pp)
{
    if (pp && *pp) {
        void *obj = *pp;
        void **vt = *(void ***)obj;
        *pp = NULL;
        ((pfn_iunknown_release_t)vt[2])(obj);
    }
}

static int msaa_ensure_arenas(void)
{
    if (!g_z_draws) {
        g_z_draws = (msaa_zdraw_t *)VirtualAlloc(
            NULL, MSAA_MAX_Z_DRAWS * sizeof(msaa_zdraw_t),
            MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    }
    if (!g_z_chunks) {
        g_z_chunks = (msaa_cchunk_t *)VirtualAlloc(
            NULL, MSAA_MAX_Z_CHUNKS * sizeof(msaa_cchunk_t),
            MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    }
    if (!g_z_floats) {
        g_z_floats = (float *)VirtualAlloc(
            NULL, MSAA_MAX_Z_FLOATS * sizeof(float),
            MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    }
    return (g_z_draws && g_z_chunks && g_z_floats) ? 1 : 0;
}

static int msaa_need_intz_depth(void)
{
    void **hud;
    if (!g_cfg.live_depth_replay)
        return 0;
    /* Vanilla HUD overhead HP bars/nameplates ALWAYS depth-test against RT[6] (orig_ds),
     * even when soft-particles / lens-flare / DOF are all disabled. Therefore Z-Replay must
     * populate RT[6] whenever live_depth_replay != 0 and a valid 1x depth surface exists. */
    if (sm5_is_valid_ptr(g_cur_orig_ds_raw))
        return 1;
    if (!g_va.gfx.dat_rt_chain_ptr)
        return 0;
    hud = *(void ***)g_va.gfx.dat_rt_chain_ptr;
    if (sm5_is_valid_ptr(hud) && sm5_is_valid_ptr(hud[6]))
        return 1;
    return 0;
}

static void msaa_probe_caps(void *ksg_dev)
{
    void *d3d9;
    void **vt;
    pfn_check_fmt_t fn_fmt;
    pfn_check_ms_t  fn_ms;
    int target_s;
    DWORD q_col = 0, q_ds = 0;

    if (g_caps_probed || !ksg_dev)
        return;
    d3d9 = *(void **)((char *)ksg_dev + 0xF4);
    if (!d3d9)
        return;
    vt = *(void ***)d3d9;
    fn_fmt = (pfn_check_fmt_t)vt[D3D9_I9_CHECK_FMT];
    fn_ms  = (pfn_check_ms_t)vt[D3D9_I9_CHECK_MS];

    g_null_rt_supported = (fn_fmt(d3d9, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
                                  D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE,
                                  D3DFMT_FOURCC_NULL) == 0) ? 1 : 0;
    g_atoc_supported    = (fn_fmt(d3d9, 0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8,
                                  0, D3DRTYPE_SURFACE,
                                  D3DFMT_FOURCC_ATOC) == 0) ? 1 : 0;

    /* Validate requested sample count (fallback 8 -> 4 -> 2 -> 0) */
    target_s = g_cfg.req_samples;
    while (target_s >= 2) {
        q_col = 0;
        q_ds  = 0;
        if (fn_ms(d3d9, 0, D3DDEVTYPE_HAL, D3DFMT_A8R8G8B8, TRUE, (UINT)target_s, &q_col) == 0 &&
            fn_ms(d3d9, 0, D3DDEVTYPE_HAL, D3DFMT_D24S8,    TRUE, (UINT)target_s, &q_ds)  == 0) {
            break;
        }
        target_s >>= 1;
    }
    if (target_s < 2)
        target_s = 0;

    g_surf_samples = target_s;
    {
        DWORD max_q = (q_col < q_ds) ? q_col : q_ds;
        int rq = g_cfg.req_quality;
        if (rq < 0) rq = 0;
        if (max_q == 0) rq = 0;
        else if ((DWORD)rq >= max_q) rq = (int)(max_q - 1);
        g_surf_quality = rq;
    }

    g_cfg.stat_active_samples = g_surf_samples;
    g_cfg.stat_active_quality = g_surf_quality;
    g_cfg.stat_null_rt_ok     = g_null_rt_supported;
    g_cfg.stat_atoc_supported = g_atoc_supported;
    g_fp16_msaa_supported = 0;
    if (g_surf_samples >= 2) {
        DWORD q_fp16 = 0;
        if (fn_ms(d3d9, 0, D3DDEVTYPE_HAL, D3DFMT_A16B16G16R16F, TRUE, (UINT)g_surf_samples, &q_fp16) == 0 &&
            (q_fp16 == 0 || (DWORD)g_surf_quality < q_fp16)) {
            g_fp16_msaa_supported = 1;
        }
    }
    g_caps_probed = 1;

    SM5_LOGI("aa_msaa", "caps probed: samples=%dx (req=%dx) quality=%d NULL_RT=%d ATOC=%d FP16_MSAA=%d",
          g_surf_samples, g_cfg.req_samples, g_surf_quality,
          g_null_rt_supported, g_atoc_supported, g_fp16_msaa_supported);
}


static void msaa_release_surfaces_c(const char *reason)
{
    int had = (g_msaa_color_raw || g_msaa_depth_raw || g_null_rt_raw || g_aux_ds1x_raw);
    /* R158: Clear shader caches on BOTH device-reset AND rt-release (stage exit/transition)
     * so freed IDirect3DVertexShader9/PixelShader9 heap addresses can never reuse stale masks! */
    if (reason && (strcmp(reason, "device-reset") == 0 ||
                   strcmp(reason, "rt-release") == 0 ||
                   strcmp(reason, "shutdown") == 0)) {
        msaa_vs_mask_cache_clear();
        msaa_ps_alpha_cache_clear();
    }
    msaa_com_release(&g_msaa_color_raw);
    msaa_com_release(&g_msaa_depth_raw);
    msaa_com_release(&g_null_rt_raw);
    msaa_com_release(&g_aux_ds1x_raw);
    g_surf_w = 0;
    g_surf_h = 0;
    g_surf_is_fp16 = 0;
    g_surf_logged = 0;
    g_surf_owner_rawdev = NULL;
    g_cur_ksg_dev = NULL;
    g_in_msaa_scene = 0;
    g_in_msaa_flag = 0;
    g_z_recording = 0;
    g_z_replaying = 0;
    g_z_subpass_depth = 0;
    g_z_rec_active = 0;
    g_atoc_cur_on = 0;
    g_atoc_forced_ab0 = 0;
    g_bound_raw_rt0 = NULL;
    g_bound_raw_ds  = NULL;
    g_cfg.stat_rt_w = 0;
    g_cfg.stat_rt_h = 0;

    if (had) {
        g_cfg.stat_resets++;
        SM5_LOGI("aa_msaa", "released MSAA surfaces (%s, resets=%u)",
              reason ? reason : "?", g_cfg.stat_resets);
    }
}

static int msaa_ensure_surfaces(void *ksg_dev, void *rawdev, int w, int h)
{
    void **vt;
    pfn_create_rt_t fn_crt;
    pfn_create_ds_t fn_cds;
    long hr_c, hr_d, hr_a, hr_n;

    int want_fp16;

    if (!ksg_dev || !rawdev || w <= 0 || h <= 0)
        return 0;

    msaa_probe_caps(ksg_dev);
    if (g_surf_samples < 2)
        return 0;

    want_fp16 = (g_fp16_msaa_supported && (g_has_hdr_bridge && g_hdr_bridge.want_fp16 && g_hdr_bridge.want_fp16())) ? 1 : 0;

    if (g_msaa_color_raw && g_msaa_depth_raw &&
        g_surf_owner_rawdev == rawdev && g_surf_w == w && g_surf_h == h &&
        g_surf_is_fp16 == want_fp16) {
        return 1;
    }

    msaa_release_surfaces_c(g_surf_is_fp16 != want_fp16 ? "hdr-format-change" : "resize");

    vt = *(void ***)rawdev;
    fn_crt = (pfn_create_rt_t)vt[D3D9_VT_CREATE_RT];
    fn_cds = (pfn_create_ds_t)vt[D3D9_VT_CREATE_DS];

    hr_c = fn_crt(rawdev, (UINT)w, (UINT)h, want_fp16 ? D3DFMT_A16B16G16R16F : D3DFMT_A8R8G8B8,
                  (UINT)g_surf_samples, (DWORD)g_surf_quality, FALSE,
                  &g_msaa_color_raw, NULL);
    if (want_fp16 && (hr_c != 0 || !g_msaa_color_raw)) {
        SM5_LOGI("aa_msaa", "FP16 MSAA RT failed hr=%08lX -> falling back to BGRA8 MSAA", (unsigned long)hr_c);
        g_fp16_msaa_supported = 0;
        want_fp16 = 0;
        hr_c = fn_crt(rawdev, (UINT)w, (UINT)h, D3DFMT_A8R8G8B8,
                      (UINT)g_surf_samples, (DWORD)g_surf_quality, FALSE,
                      &g_msaa_color_raw, NULL);
    }
    hr_d = fn_cds(rawdev, (UINT)w, (UINT)h, D3DFMT_D24S8,
                  (UINT)g_surf_samples, (DWORD)g_surf_quality, TRUE,
                  &g_msaa_depth_raw, NULL);
    hr_a = fn_cds(rawdev, (UINT)w, (UINT)h, D3DFMT_D24S8,
                  0u, 0u, TRUE, &g_aux_ds1x_raw, NULL);

    if (hr_c != 0 || hr_d != 0 || !g_msaa_color_raw || !g_msaa_depth_raw) {
        SM5_LOGI("aa_msaa", "CreateRT/DS(%dx%d, %dx q=%d) failed hr_c=%08lX hr_d=%08lX -> disabled",
              w, h, g_surf_samples, g_surf_quality,
              (unsigned long)hr_c, (unsigned long)hr_d);
        msaa_release_surfaces_c("alloc-fail");
        return 0;
    }

    hr_n = -1;
    if (g_null_rt_supported) {
        hr_n = fn_crt(rawdev, (UINT)w, (UINT)h, D3DFMT_FOURCC_NULL,
                      0u, 0u, FALSE, &g_null_rt_raw, NULL);
    }
    g_cfg.stat_null_rt_ok = (hr_n == 0 && g_null_rt_raw != NULL) ? 1 : 0;

    g_surf_owner_rawdev = rawdev;
    g_surf_w = w;
    g_surf_h = h;
    g_surf_is_fp16 = want_fp16;
    g_cfg.stat_rt_w = w;
    g_cfg.stat_rt_h = h;

    if (!g_surf_logged) {
        g_surf_logged = 1;
        SM5_LOGI("aa_msaa", "scene MSAA active %dx%d %dx(q=%d) fmt=%s col=%p ds=%p aux1x=%p(hr=%08lX) nullRT=%p(hr=%08lX)",
              w, h, g_surf_samples, g_surf_quality,
              want_fp16 ? "A16B16G16R16F" : "A8R8G8B8",
              g_msaa_color_raw, g_msaa_depth_raw,
              g_aux_ds1x_raw, (unsigned long)hr_a,
              g_null_rt_raw, (unsigned long)hr_n);
    }
    return 1;
}

/* ---- D3D9 Vtable Hooks (Z-Recording + Hardware ATOC) ---- */

static void msaa_upload_masked_vsc(void *rawdev, const float *vsc, const uint32_t mask[8])
{
    UINT r = 0;
    while (r < 256u) {
        uint32_t word = mask[r >> 5] >> (r & 31u);
        if (word == 0u) {
            r = (r & ~31u) + 32u;
            continue;
        }
        r += (UINT)__builtin_ctz(word);
        {
            UINT run_start = r;
            UINT run_end = r + 1u;
            for (;;) {
                while (run_end < 256u && ((mask[run_end >> 5] >> (run_end & 31u)) & 1u))
                    run_end++;
                {
                    UINT peek = run_end;
                    UINT limit = run_end + 8u;
                    if (limit > 256u) limit = 256u;
                    while (peek < limit && (((mask[peek >> 5] >> (peek & 31u)) & 1u) == 0u))
                        peek++;
                    if (peek < limit) {
                        run_end = peek + 1u;
                        continue;
                    }
                }
                break;
            }
            HUB_ORIG(SetVSCF)(rawdev, run_start, vsc + run_start * 4u, run_end - run_start);
            r = run_end;
        }
    }
}

static void msaa_clear_atoc_state(void *dev)
{
    if (!dev || !HUB_ORIG(SetRS))
        return;
    if (g_atoc_cur_on) {
        g_atoc_cur_on = 0;
        HUB_ORIG(SetRS)(dev, D3DRS_ADAPTIVETESS_Y, 0u);
    }
    if (g_atoc_forced_ab0) {
        g_atoc_forced_ab0 = 0;
        HUB_ORIG(SetRS)(dev, D3DRS_ALPHABLENDENABLE, g_trk_ablend);
    }
}

/* Activate NVIDIA hardware Alpha-to-Coverage right before Z-writing alpha-tested draws.
 * SM5 sets ALPHABLENDENABLE=1 (SRCALPHA/INVSRCALPHA) on 100% of alpha-tested hair/foliage
 * draws, which silently disables NVIDIA D3D9 ATOC. Temporarily forcing ALPHABLENDENABLE=0
 * while ATOC is active converts alpha directly into smooth MSAA sub-sample coverage! */
static inline void msaa_sync_atoc_for_draw(void *dev)
{
    int want_atoc = 0;
    int want_ab0  = 0;

    if (g_cfg.live_atoc != 0 && g_atoc_supported &&
        g_trk_zenable != 0 && g_trk_zwrite != 0 &&
        g_trk_atest != 0 && g_trk_aref >= 16u &&
        (g_trk_ablend == 0 || (g_trk_srcblend == 5u && g_trk_destblend == 6u))) {
        want_atoc = 1;
        want_ab0  = (g_trk_ablend != 0) ? 1 : 0;
        g_atoc_draws_cur++;
    }

    if (want_atoc != g_atoc_cur_on) {
        g_atoc_cur_on = want_atoc;
        HUB_ORIG(SetRS)(dev, D3DRS_ADAPTIVETESS_Y, want_atoc ? D3DFMT_FOURCC_ATOC : 0u);
    }
    if (want_ab0 != g_atoc_forced_ab0) {
        g_atoc_forced_ab0 = want_ab0;
        HUB_ORIG(SetRS)(dev, D3DRS_ALPHABLENDENABLE, want_ab0 ? 0u : g_trk_ablend);
    }
}

static void msaa_upload_masked_psc(void *rawdev, const float *psc, uint32_t mask)
{
    UINT r = 0;
    while (mask != 0u && r < MSAA_PS_CONST_TRACK) {
        uint32_t shifted = mask >> r;
        if (shifted == 0u)
            break;
        r += (UINT)__builtin_ctz(shifted);
        if (r >= MSAA_PS_CONST_TRACK)
            break;
        {
            UINT run_start = r;
            UINT run_end = r + 1u;
            for (;;) {
                while (run_end < MSAA_PS_CONST_TRACK && ((mask >> run_end) & 1u))
                    run_end++;
                {
                    UINT peek = run_end;
                    UINT limit = run_end + 4u;
                    if (limit > MSAA_PS_CONST_TRACK) limit = MSAA_PS_CONST_TRACK;
                    while (peek < limit && (((mask >> peek) & 1u) == 0u))
                        peek++;
                    if (peek < limit) {
                        run_end = peek + 1u;
                        continue;
                    }
                }
                break;
            }
            HUB_ORIG(SetPSCF)(rawdev, run_start, psc + run_start * 4u, run_end - run_start);
            r = run_end;
        }
    }
}

static void msaa_record_draw(void *dev, int is_indexed, UINT pt, INT bvi, UINT mvi,
                            UINT nv, UINT si, UINT pc)
{
    msaa_zdraw_t *d;
    int is_alpha;
    const msaa_ps_alpha_entry_t *ps_info = NULL;
    uint32_t chunk_first;
    UINT r;

    if (!g_z_rec_active)
        return;
    /* Only record depth-writing draws! Automatically skips sky (if ZWrite=0), particles, decals, UI. */
    if (!g_trk_zenable || !g_trk_zwrite || pc == 0 || !g_trk_vs || !g_trk_vdecl)
        return;

    /* Alpha-test discards pixels unless ALPHAFUNC==ALWAYS(8) or (GREATEREQUAL(7) && ALPHAREF==0).
     * Fixes ALPHAREF==0 with D3DCMP_GREATER(5) (alpha > 0) previously treated as opaque! */
    is_alpha = (g_trk_atest != 0 &&
                g_trk_afunc != 8u &&
                !(g_trk_afunc == 7u && g_trk_aref == 0u)) ? 1 : 0;
    if (is_alpha && !g_z_track_alpha)
        return;

    if (g_z_ndraws >= MSAA_MAX_Z_DRAWS) {
        g_cfg.stat_z_overflows++;
        return;
    }

    chunk_first = g_z_nchunks;

    /* R133b/R158: Use cached oPos mask (opaque) or oPos+UV/alpha mask (alpha-tested)
     * + always ensure g_z_union_pos_mask covers every recorded draw's pmask! */
    {
        const uint32_t *pmask = is_alpha ? g_trk_vs_amask : g_trk_vs_pmask;
        uint32_t d0, d1, d2, d3, d4, d5, d6, d7, dhi;

        if (pmask != g_z_last_or_pmask) {
            UINT w;
            for (w = 0; w < 8u; ++w)
                g_z_union_pos_mask[w] |= pmask[w];
            g_z_last_or_pmask = pmask;
        }

        d0 = g_trk_vs_dirty[0] & pmask[0];
        d1 = g_trk_vs_dirty[1] & pmask[1];
        d2 = g_trk_vs_dirty[2] & pmask[2];
        d3 = g_trk_vs_dirty[3] & pmask[3];
        d4 = g_trk_vs_dirty[4] & pmask[4];
        d5 = g_trk_vs_dirty[5] & pmask[5];
        d6 = g_trk_vs_dirty[6] & pmask[6];
        d7 = g_trk_vs_dirty[7] & pmask[7];
        dhi = d1 | d2 | d3 | d4 | d5 | d6 | d7;

        if ((d0 | dhi) != 0u) {
            if (dhi == 0u) {
                /* Fast single-word path: covers ~95% of static stage props (c4..c14) in ~15 cycles */
                UINT lo = (UINT)__builtin_ctz(d0);
                UINT hi = 31u - (UINT)__builtin_clz(d0);
                UINT cnt = hi - lo + 1u;
                if (cnt <= 12u) {
                    UINT nfloats = cnt * 4u;
                    if (g_z_nchunks < MSAA_MAX_Z_CHUNKS &&
                        g_z_nfloats + nfloats <= MSAA_MAX_Z_FLOATS) {
                        msaa_cchunk_t *ch = &g_z_chunks[g_z_nchunks++];
                        const float *src = g_trk_vsc + lo * 4u;
                        float *dst = g_z_floats + g_z_nfloats;
                        uint32_t span_mask = (cnt == 32u) ? 0xFFFFFFFFu : (((1u << cnt) - 1u) << lo);
                        UINT k;
                        ch->start_reg = (uint16_t)lo;
                        ch->count     = (uint16_t)cnt;
                        ch->float_off = g_z_nfloats;
                        ch->is_ps     = 0;
                        for (k = 0; k < cnt; ++k, src += 4, dst += 4)
                            _mm_storeu_ps(dst, _mm_loadu_ps(src));
                        g_z_nfloats += nfloats;
                        g_trk_vs_dirty[0] &= ~span_mask;
                        g_z_union_pos_mask[0] |= span_mask;
                    } else {
                        g_cfg.stat_z_overflows++;
                    }
                    goto done_vs_chunks;
                }
            }
            {
                uint32_t eff_dirty[8] = { d0, d1, d2, d3, d4, d5, d6, d7 };
                r = 0;
                while (r < 256u) {
                    uint32_t word = eff_dirty[r >> 5] >> (r & 31u);
                    if (word == 0u) {
                        r = (r & ~31u) + 32u;
                        continue;
                    }
                    r += (UINT)__builtin_ctz(word);
                    {
                        UINT run_start = r;
                        UINT run_end = r + 1u;
                        for (;;) {
                            /* Word-accelerated run-of-ones scan (fast for 60..180-reg bone palettes) */
                            while (run_end < 256u) {
                                UINT rw = run_end >> 5;
                                UINT rb = run_end & 31u;
                                uint32_t inv = (~eff_dirty[rw]) >> rb;
                                if (inv == 0u) {
                                    run_end = (rw + 1u) << 5;
                                } else {
                                    run_end += (UINT)__builtin_ctz(inv);
                                    break;
                                }
                            }
                            if (run_end >= 256u) {
                                run_end = 256u;
                                break;
                            }
                            {
                                UINT peek = run_end;
                                UINT limit = run_end + MSAA_VSC_MERGE_GAP;
                                if (limit > 256u) limit = 256u;
                                while (peek < limit && (((eff_dirty[peek >> 5] >> (peek & 31u)) & 1u) == 0u))
                                    peek++;
                                if (peek < limit) {
                                    run_end = peek + 1u;
                                    continue;
                                }
                            }
                            break;
                        }
                        {
                            UINT cnt = run_end - run_start;
                            UINT nfloats = cnt * 4u;
                            if (g_z_nchunks < MSAA_MAX_Z_CHUNKS &&
                                g_z_nfloats + nfloats <= MSAA_MAX_Z_FLOATS) {
                                msaa_cchunk_t *ch = &g_z_chunks[g_z_nchunks++];
                                UINT w0 = run_start >> 5;
                                UINT w1 = (run_end - 1u) >> 5;
                                UINT w;
                                ch->start_reg = (uint16_t)run_start;
                                ch->count     = (uint16_t)cnt;
                                ch->float_off = g_z_nfloats;
                                ch->is_ps     = 0;
                                memcpy(g_z_floats + g_z_nfloats,
                                       g_trk_vsc + run_start * 4u,
                                       nfloats * sizeof(float));
                                g_z_nfloats += nfloats;
                                for (w = w0; w <= w1; ++w) {
                                    UINT lo = (w == w0) ? (run_start & 31u) : 0u;
                                    UINT hi = (w == w1) ? (((run_end - 1u) & 31u) + 1u) : 32u;
                                    uint32_t m = (0xFFFFFFFFu << lo) & ((hi >= 32u) ? 0xFFFFFFFFu : ((1u << hi) - 1u));
                                    g_trk_vs_dirty[w] &= ~m;
                                    g_z_union_pos_mask[w] |= m;
                                }
                            } else {
                                g_cfg.stat_z_overflows++;
                            }
                        }
                        r = run_end;
                    }
                }
            }
        }
    }
done_vs_chunks:

    /* R158: If alpha-tested draw, lookup/synthesize minimal oC0.w-only PS and flush ONLY
     * the exact dirty PS constants needed by oC0.w (c0..c31, including c26)! */
    if (is_alpha) {
        uint32_t eff_ps_dirty;
        ps_info = msaa_get_ps_alpha_info(dev, g_trk_ps);
        g_z_union_ps_mask |= ps_info->ps_cmask;
        eff_ps_dirty = g_trk_ps_dirty & ps_info->ps_cmask;
        if (eff_ps_dirty != 0u) {
            UINT pr = 0;
            while (pr < MSAA_PS_CONST_TRACK) {
                uint32_t shifted = eff_ps_dirty >> pr;
                if (shifted == 0u)
                    break;
                pr += (UINT)__builtin_ctz(shifted);
                if (pr >= MSAA_PS_CONST_TRACK)
                    break;
                {
                    UINT ps_start = pr;
                    UINT ps_end = pr + 1u;
                    for (;;) {
                        while (ps_end < MSAA_PS_CONST_TRACK && ((eff_ps_dirty >> ps_end) & 1u) != 0u)
                            ps_end++;
                        {
                            UINT peek = ps_end;
                            UINT limit = ps_end + 4u;
                            if (limit > MSAA_PS_CONST_TRACK) limit = MSAA_PS_CONST_TRACK;
                            while (peek < limit && ((eff_ps_dirty >> peek) & 1u) == 0u)
                                peek++;
                            if (peek < limit) {
                                ps_end = peek + 1u;
                                continue;
                            }
                        }
                        break;
                    }
                    {
                        UINT cnt = ps_end - ps_start;
                        UINT nfloats = cnt * 4u;
                        uint32_t span_mask = (cnt == 32u) ? 0xFFFFFFFFu : (((1u << cnt) - 1u) << ps_start);
                        if (g_z_nchunks < MSAA_MAX_Z_CHUNKS &&
                            g_z_nfloats + nfloats <= MSAA_MAX_Z_FLOATS) {
                            msaa_cchunk_t *ch = &g_z_chunks[g_z_nchunks++];
                            ch->start_reg = (uint16_t)ps_start;
                            ch->count     = (uint16_t)cnt;
                            ch->float_off = g_z_nfloats;
                            ch->is_ps     = 1;
                            memcpy(g_z_floats + g_z_nfloats,
                                   g_trk_psc + ps_start * 4u,
                                   nfloats * sizeof(float));
                            g_z_nfloats += nfloats;
                            g_trk_ps_dirty &= ~span_mask;
                            g_z_union_ps_mask |= span_mask;
                        } else {
                            g_cfg.stat_z_overflows++;
                        }
                    }
                    pr = ps_end;
                }
            }
        }
    }

    d = &g_z_draws[g_z_ndraws++];
    d->is_indexed   = (uint8_t)is_indexed;
    d->is_alpha     = (uint8_t)is_alpha;
    d->prim_type    = (uint8_t)pt;
    d->cull_mode    = (uint8_t)g_trk_cull;
    d->z_func       = (uint8_t)g_trk_zfunc;
    d->alpha_func   = (uint8_t)g_trk_afunc;
    d->alpha_ref    = (uint8_t)g_trk_aref;
    d->stream_mask  = g_trk_stream_mask;
    d->vs_bool_mask = g_trk_vsb_mask;
    d->_pad2        = 0;
    d->depth_bias   = g_trk_depth_bias;
    d->slope_bias   = g_trk_slope_bias;
    d->vs           = g_trk_vs;
    d->vdecl        = g_trk_vdecl;
    d->ib           = g_trk_ib;
    d->ps           = is_alpha ? ((ps_info && ps_info->alpha_ps) ? ps_info->alpha_ps : g_trk_ps) : NULL;
    d->tex0         = (is_alpha && (!ps_info || ps_info->uses_tex0)) ? g_trk_tex0 : NULL;
    if ((g_trk_stream_mask & 0x0Eu) == 0u) {
        d->streams[0] = g_trk_streams[0];
    } else {
        memcpy(d->streams, g_trk_streams, sizeof(d->streams));
    }
    d->base_vtx     = bvi;
    d->min_vtx      = mvi;
    d->num_verts    = nv;
    d->start_idx    = si;
    d->prim_count   = pc;
    d->chunk_first  = chunk_first;
    d->chunk_count  = g_z_nchunks - chunk_first;
}

static long __stdcall msaa_hk_SetRS(void *dev, DWORD state, DWORD val)
{
    if (g_in_msaa_scene && !g_z_replaying && g_z_subpass_depth == 0) {
        switch (state) {
            case D3DRS_ZENABLE:             if (g_trk_full_valid && g_trk_zenable    == val) return 0; g_trk_zenable    = val; break;
            case D3DRS_ZWRITEENABLE:        if (g_trk_full_valid && g_trk_zwrite     == val) return 0; g_trk_zwrite     = val; break;
            case D3DRS_ZFUNC:               if (g_trk_full_valid && g_trk_zfunc      == val) return 0; g_trk_zfunc      = val; break;
            case D3DRS_CULLMODE:            if (g_trk_full_valid && g_trk_cull       == val) return 0; g_trk_cull       = val; break;
            case D3DRS_ALPHATESTENABLE:     if (g_trk_full_valid && g_trk_atest      == val) return 0; g_trk_atest      = val; break;
            case D3DRS_ALPHAREF:            if (g_trk_full_valid && g_trk_aref       == val) return 0; g_trk_aref       = val; break;
            case D3DRS_ALPHAFUNC:           if (g_trk_full_valid && g_trk_afunc      == val) return 0; g_trk_afunc      = val; break;
            case D3DRS_ALPHABLENDENABLE:
                if (g_trk_full_valid && !g_atoc_forced_ab0 && g_trk_ablend == val) return 0;
                g_trk_ablend = val;
                g_atoc_forced_ab0 = 0; /* raw device will now hold `val` */
                break;
            case D3DRS_SRCBLEND:            if (g_trk_full_valid && g_trk_srcblend   == val) return 0; g_trk_srcblend   = val; break;
            case D3DRS_DESTBLEND:           if (g_trk_full_valid && g_trk_destblend  == val) return 0; g_trk_destblend  = val; break;
            case D3DRS_DEPTHBIAS:           if (g_trk_full_valid && g_trk_depth_bias == val) return 0; g_trk_depth_bias = val; break;
            case D3DRS_SLOPESCALEDEPTHBIAS: if (g_trk_full_valid && g_trk_slope_bias == val) return 0; g_trk_slope_bias = val; break;
            default: break;
        }
    }
    return HUB_ORIG(SetRS)(dev, state, val);
}

static long __stdcall msaa_hk_SetTex(void *dev, DWORD stage, void *tex)
{
    if (stage == 0 && g_trk_full_valid && !g_z_replaying && g_z_subpass_depth == 0) {
        if (g_trk_tex0 == tex)
            return 0;
        g_trk_tex0 = tex;
    }
    return HUB_ORIG(SetTex)(dev, stage, tex);
}

static long __stdcall msaa_hk_SetVDecl(void *dev, void *decl)
{
    if (g_trk_full_valid && !g_z_replaying && g_z_subpass_depth == 0) {
        if (g_trk_vdecl == decl)
            return 0;
        g_trk_vdecl = decl;
    }
    return HUB_ORIG(SetVDecl)(dev, decl);
}


static long __stdcall msaa_hk_SetVSCF(void *dev, UINT start, const float *data, UINT cnt)
{
    if (g_trk_full_valid && !g_z_replaying && g_z_subpass_depth == 0 &&
        data && cnt > 0 && start < 256u) {
        UINT n = cnt;
        UINT r;
        const char *s = (const char *)data;
        char *d = (char *)(g_trk_vsc + start * 4u);
        if (start + n > 256u) n = 256u - start;
        /* R133b: Fast single-word SSE2 scan (>95% of calls live in one 32-reg word) + global c0..c191 dedup */
        if ((start >> 5) == ((start + n - 1u) >> 5)) {
            uint32_t changed = 0u;
            uint32_t bit = 1u << (start & 31u);
            for (r = 0; r < n; ++r, s += 16, d += 16, bit <<= 1) {
                __m128i sv = _mm_loadu_si128((const __m128i *)s);
                __m128i dv = _mm_loadu_si128((const __m128i *)d);
                if (_mm_movemask_epi8(_mm_cmpeq_epi32(sv, dv)) != 0xFFFF) {
                    _mm_storeu_si128((__m128i *)d, sv);
                    changed |= bit;
                }
            }
            if (changed == 0u) {
                if (start + cnt <= 192u)
                    return 0;
            } else if (g_z_rec_active) {
                UINT w = start >> 5;
                g_trk_vs_dirty[w] |= changed;
                g_z_view_written_mask[w] |= changed;
            }
        } else if (n >= 16u) {
            /* Phase 4 fast-path: multi-word character bone palette uploads (16..180 regs)
             * almost never repeat verbatim; bulk memcpy + word-level bitmask OR avoids
             * 100+ per-register compares and 200+ bit-by-bit RMWs per skinned draw! */
            memcpy(d, s, (size_t)n * 16u);
            if (g_z_rec_active) {
                UINT end_r = start + n;
                UINT w0 = start >> 5;
                UINT w1 = (end_r - 1u) >> 5;
                UINT w;
                for (w = w0; w <= w1; ++w) {
                    UINT lo = (w == w0) ? (start & 31u) : 0u;
                    UINT hi = (w == w1) ? (((end_r - 1u) & 31u) + 1u) : 32u;
                    uint32_t m = (0xFFFFFFFFu << lo) & ((hi >= 32u) ? 0xFFFFFFFFu : ((1u << hi) - 1u));
                    g_trk_vs_dirty[w] |= m;
                    g_z_view_written_mask[w] |= m;
                }
            }
        } else {
            int any_changed = 0;
            for (r = 0; r < n; ++r, s += 16, d += 16) {
                __m128i sv = _mm_loadu_si128((const __m128i *)s);
                __m128i dv = _mm_loadu_si128((const __m128i *)d);
                if (_mm_movemask_epi8(_mm_cmpeq_epi32(sv, dv)) != 0xFFFF) {
                    _mm_storeu_si128((__m128i *)d, sv);
                    if (g_z_rec_active) {
                        UINT reg = start + r;
                        uint32_t bit = 1u << (reg & 31u);
                        g_trk_vs_dirty[reg >> 5] |= bit;
                        g_z_view_written_mask[reg >> 5] |= bit;
                    }
                    any_changed = 1;
                }
            }
            if (!any_changed && start + cnt <= 192u)
                return 0;
        }
    }
    return HUB_ORIG(SetVSCF)(dev, start, data, cnt);
}

static long __stdcall msaa_hk_SetVSCB(void *dev, UINT start, const BOOL *data, UINT cnt)
{
    if (g_trk_full_valid && !g_z_replaying && g_z_subpass_depth == 0 &&
        data && cnt > 0 && start < 16u) {
        UINT n = cnt;
        UINT i;
        uint16_t prev = g_trk_vsb_mask;
        if (start + n > 16u) n = 16u - start;
        for (i = 0; i < n; ++i) {
            uint16_t bit = (uint16_t)(1u << (start + i));
            if (data[i])
                g_trk_vsb_mask |= bit;
            else
                g_trk_vsb_mask &= (uint16_t)~bit;
        }
        if (g_trk_vsb_mask == prev && start + cnt <= 16u)
            return 0;
    }
    return HUB_ORIG(SetVSCB)(dev, start, data, cnt);
}

static long __stdcall msaa_hk_SetStream(void *dev, UINT sn, void *vb, UINT off, UINT stride)
{
    if (g_trk_full_valid && !g_z_replaying && g_z_subpass_depth == 0 && sn < MSAA_MAX_STREAMS) {
        if (g_trk_streams[sn].vb == vb &&
            g_trk_streams[sn].offset == off &&
            g_trk_streams[sn].stride == stride)
            return 0;
        g_trk_streams[sn].vb     = vb;
        g_trk_streams[sn].offset = off;
        g_trk_streams[sn].stride = stride;
        if (vb)
            g_trk_stream_mask |= (uint8_t)(1u << sn);
        else
            g_trk_stream_mask &= (uint8_t)~(1u << sn);
    }
    return HUB_ORIG(SetStream)(dev, sn, vb, off, stride);
}

static long __stdcall msaa_hk_SetIdx(void *dev, void *ib)
{
    if (g_trk_full_valid && !g_z_replaying && g_z_subpass_depth == 0) {
        if (g_trk_ib == ib)
            return 0;
        g_trk_ib = ib;
    }
    return HUB_ORIG(SetIdx)(dev, ib);
}


static long __stdcall msaa_hk_SetPSCF(void *dev, UINT start, const float *data, UINT cnt)
{
    if (g_trk_full_valid && !g_z_replaying && g_z_subpass_depth == 0 &&
        data && cnt > 0 && start < MSAA_PS_CONST_TRACK) {
        UINT n = cnt;
        UINT r;
        uint32_t changed = 0u;
        const char *s = (const char *)data;
        char *d = (char *)(g_trk_psc + start * 4u);
        if (start + n > MSAA_PS_CONST_TRACK) n = MSAA_PS_CONST_TRACK - start;
        for (r = 0; r < n; ++r, s += 16, d += 16) {
            __m128i sv = _mm_loadu_si128((const __m128i *)s);
            __m128i dv = _mm_loadu_si128((const __m128i *)d);
            if (_mm_movemask_epi8(_mm_cmpeq_epi32(sv, dv)) != 0xFFFF) {
                _mm_storeu_si128((__m128i *)d, sv);
                changed |= (1u << (start + r));
            }
        }
        /* Dedup only below c19 (B89N writes c19..c22 directly via inner SetPS hook) */
        if (changed == 0u && start + cnt <= 16u)
            return 0;
        if (g_z_rec_active && g_z_track_alpha && changed != 0u) {
            g_trk_ps_dirty |= changed;
            g_z_view_ps_written_mask |= changed;
        }
    }
    return HUB_ORIG(SetPSCF)(dev, start, data, cnt);
}

static long __stdcall msaa_hk_DrawPrim(void *dev, DWORD pt, UINT sv, UINT pc)
{
    if (g_in_msaa_scene && !g_z_replaying && g_z_subpass_depth == 0) {
        if (g_z_rec_active)
            msaa_record_draw(dev, 0, (UINT)pt, 0, 0, 0, sv, pc);
        if (g_atoc_supported && (g_cfg.live_atoc || g_atoc_cur_on || g_atoc_forced_ab0))
            msaa_sync_atoc_for_draw(dev);
    }
    return HUB_ORIG(DrawPrim)(dev, pt, sv, pc);
}

static long __stdcall msaa_hk_DrawIP(void *dev, DWORD pt, INT bvi, UINT mvi,
                                    UINT nv, UINT si, UINT pc)
{
    if (g_in_msaa_scene && !g_z_replaying && g_z_subpass_depth == 0) {
        if (g_z_rec_active)
            msaa_record_draw(dev, 1, (UINT)pt, bvi, mvi, nv, si, pc);
        if (g_atoc_supported && (g_cfg.live_atoc || g_atoc_cur_on || g_atoc_forced_ab0))
            msaa_sync_atoc_for_draw(dev);
    }
    return HUB_ORIG(DrawIP)(dev, pt, bvi, mvi, nv, si, pc);
}

static void msaa_trk_on_set_vs(void *rawdev, void *vs)
{
    (void)rawdev;
    if (g_trk_full_valid && !g_z_replaying && g_z_subpass_depth == 0) {
        if (vs != g_trk_vs) {
            g_trk_vs = vs;
            msaa_get_vs_masks(vs, &g_trk_vs_pmask, &g_trk_vs_amask);
        }
    }
}

static void msaa_trk_on_set_ps(void *rawdev, void *ps)
{
    (void)rawdev;
    if (g_trk_full_valid && !g_z_replaying && g_z_subpass_depth == 0)
        g_trk_ps = ps;
}

static void msaa_hub_on_vs_created(void *handle, DWORD crc, const DWORD *orig_bc,
                                   DWORD orig_len, int replaced_tag)
{
    (void)crc; (void)orig_bc; (void)orig_len; (void)replaced_tag;
    msaa_vs_mask_cache_evict(handle);
}

static void msaa_hub_on_ps_created(void *handle, DWORD crc, const DWORD *orig_bc,
                                   DWORD orig_len, int replaced_tag)
{
    (void)crc; (void)orig_bc; (void)orig_len; (void)replaced_tag;
    msaa_ps_alpha_cache_evict(handle);
}

static const d3d_hub_tracker_t g_msaa_hub_tracker = {
    "aa_msaa",
    D3D_SLOT_SET_RS | D3D_SLOT_SET_TEX | D3D_SLOT_SET_VDECL |
    D3D_SLOT_SET_VS | D3D_SLOT_SET_VSCF | D3D_SLOT_SET_VSCB |
    D3D_SLOT_SET_STREAM | D3D_SLOT_SET_INDICES |
    D3D_SLOT_SET_PS | D3D_SLOT_SET_PSCF |
    D3D_SLOT_DRAW_PRIM | D3D_SLOT_DRAW_IP,
    NULL,               /* hk_SetRT */
    msaa_hk_SetRS,      /* hk_SetRS */
    msaa_hk_SetTex,     /* hk_SetTex */
    NULL,               /* hk_SetSS */
    msaa_hk_DrawPrim,   /* hk_DrawPrim */
    msaa_hk_DrawIP,     /* hk_DrawIP */
    msaa_hk_SetVDecl,   /* hk_SetVDecl */
    msaa_trk_on_set_vs, /* on_set_vs */
    msaa_hk_SetVSCF,    /* hk_SetVSCF */
    msaa_hk_SetVSCB,    /* hk_SetVSCB */
    msaa_hk_SetStream,  /* hk_SetStream */
    msaa_hk_SetIdx,     /* hk_SetIdx */
    msaa_trk_on_set_ps, /* on_set_ps */
    msaa_hk_SetPSCF     /* hk_SetPSCF */
};




static void msaa_snapshot_rs_state(void *rawdev)
{
    void **vt = *(void ***)rawdev;
    pfn_get_rs_t fn_grs = (pfn_get_rs_t)vt[D3D9_VT_GET_RS];

    fn_grs(rawdev, D3DRS_ZENABLE,             &g_trk_zenable);
    fn_grs(rawdev, D3DRS_ZWRITEENABLE,        &g_trk_zwrite);
    fn_grs(rawdev, D3DRS_ZFUNC,               &g_trk_zfunc);
    fn_grs(rawdev, D3DRS_CULLMODE,            &g_trk_cull);
    fn_grs(rawdev, D3DRS_ALPHATESTENABLE,     &g_trk_atest);
    fn_grs(rawdev, D3DRS_ALPHAREF,            &g_trk_aref);
    fn_grs(rawdev, D3DRS_ALPHAFUNC,           &g_trk_afunc);
    fn_grs(rawdev, D3DRS_ALPHABLENDENABLE,    &g_trk_ablend);
    fn_grs(rawdev, D3DRS_SRCBLEND,            &g_trk_srcblend);
    fn_grs(rawdev, D3DRS_DESTBLEND,           &g_trk_destblend);
    fn_grs(rawdev, D3DRS_DEPTHBIAS,           &g_trk_depth_bias);
    fn_grs(rawdev, D3DRS_SLOPESCALEDEPTHBIAS, &g_trk_slope_bias);
}

static uint16_t msaa_read_vsb_mask(void *rawdev)
{
    void **vt = *(void ***)rawdev;
    pfn_get_vscb_t fn_gvscb = (pfn_get_vscb_t)vt[D3D9_VT_GET_VSCB];
    BOOL b[16];
    uint16_t mask = 0;
    int i;
    memset(b, 0, sizeof(b));
    if (fn_gvscb(rawdev, 0, b, 16) == 0) {
        for (i = 0; i < 16; ++i) {
            if (b[i])
                mask |= (uint16_t)(1u << i);
        }
    }
    return mask;
}

static void msaa_snapshot_initial_state(void *rawdev)
{
    void **vt = *(void ***)rawdev;
    pfn_get_vscf_t   fn_gvsc = (pfn_get_vscf_t)vt[D3D9_VT_GET_VSCF];
    pfn_get_pscf_t   fn_gpsc = (pfn_get_pscf_t)vt[D3D9_VT_GET_PSCF];
    pfn_get_vs_t     fn_gvs  = (pfn_get_vs_t)vt[D3D9_VT_GET_VS];
    pfn_get_ps_t     fn_gps  = (pfn_get_ps_t)vt[D3D9_VT_GET_PS];
    pfn_get_vdecl_t  fn_gvd  = (pfn_get_vdecl_t)vt[D3D9_VT_GET_VDECL];
    pfn_get_idx_t    fn_gib  = (pfn_get_idx_t)vt[D3D9_VT_GET_INDICES];
    pfn_get_stream_t fn_gst  = (pfn_get_stream_t)vt[D3D9_VT_GET_STREAM];
    pfn_get_tex_t    fn_gtex = (pfn_get_tex_t)vt[D3D9_VT_GET_TEX];
    int s;

    msaa_snapshot_rs_state(rawdev);

    /* Get* calls AddRef COM objects -> release immediately (we hold borrowed refs for this frame) */
    g_trk_vs = NULL;    if (fn_gvs(rawdev, &g_trk_vs) == 0 && g_trk_vs) { void *t = g_trk_vs; msaa_com_release(&t); }
    msaa_get_vs_masks(g_trk_vs, &g_trk_vs_pmask, &g_trk_vs_amask);
    g_trk_ps = NULL;    if (fn_gps(rawdev, &g_trk_ps) == 0 && g_trk_ps) { void *t = g_trk_ps; msaa_com_release(&t); }
    g_trk_vdecl = NULL; if (fn_gvd(rawdev, &g_trk_vdecl) == 0 && g_trk_vdecl) { void *t = g_trk_vdecl; msaa_com_release(&t); }
    g_trk_ib = NULL;    if (fn_gib(rawdev, &g_trk_ib) == 0 && g_trk_ib) { void *t = g_trk_ib; msaa_com_release(&t); }
    g_trk_tex0 = NULL;  if (fn_gtex(rawdev, 0, &g_trk_tex0) == 0 && g_trk_tex0) { void *t = g_trk_tex0; msaa_com_release(&t); }

    g_trk_stream_mask = 0;
    for (s = 0; s < MSAA_MAX_STREAMS; ++s) {
        void *vb = NULL;
        UINT off = 0, stride = 0;
        if (fn_gst(rawdev, (UINT)s, &vb, &off, &stride) == 0 && vb) {
            void *t = vb;
            msaa_com_release(&t);
            g_trk_stream_mask |= (uint8_t)(1u << s);
        }
        g_trk_streams[s].vb     = vb;
        g_trk_streams[s].offset = off;
        g_trk_streams[s].stride = stride;
    }

    g_init_vsb_mask = msaa_read_vsb_mask(rawdev);
    g_trk_vsb_mask  = g_init_vsb_mask;

    memset(g_init_vsc, 0, sizeof(g_init_vsc));
    fn_gvsc(rawdev, 0, g_init_vsc, 256);
    memcpy(g_trk_vsc, g_init_vsc, sizeof(g_init_vsc));
    memset(g_trk_vs_dirty, 0, sizeof(g_trk_vs_dirty));

    memset(g_init_psc, 0, sizeof(g_init_psc));
    fn_gpsc(rawdev, 0, g_init_psc, MSAA_PS_CONST_TRACK);
    memcpy(g_trk_psc, g_init_psc, sizeof(g_init_psc));
    g_trk_ps_dirty = 0;
}

/* Re-synchronize tracked state when returning from a non-MSAA sub-pass (e.g. water reflection) */
static void msaa_resync_after_subpass(void *rawdev)
{
    void **vt = *(void ***)rawdev;
    msaa_snapshot_rs_state(rawdev);
    if (!g_trk_full_valid)
        return;
    {
        pfn_get_vscf_t   fn_gvsc = (pfn_get_vscf_t)vt[D3D9_VT_GET_VSCF];
        pfn_get_pscf_t   fn_gpsc = (pfn_get_pscf_t)vt[D3D9_VT_GET_PSCF];
        pfn_get_vs_t     fn_gvs  = (pfn_get_vs_t)vt[D3D9_VT_GET_VS];
        pfn_get_ps_t     fn_gps  = (pfn_get_ps_t)vt[D3D9_VT_GET_PS];
        pfn_get_vdecl_t  fn_gvd  = (pfn_get_vdecl_t)vt[D3D9_VT_GET_VDECL];
        pfn_get_idx_t    fn_gib  = (pfn_get_idx_t)vt[D3D9_VT_GET_INDICES];
        pfn_get_stream_t fn_gst  = (pfn_get_stream_t)vt[D3D9_VT_GET_STREAM];
        pfn_get_tex_t    fn_gtex = (pfn_get_tex_t)vt[D3D9_VT_GET_TEX];
        float cur_vsc[256 * 4];
        float cur_psc[MSAA_PS_CONST_TRACK * 4];
        int s;
        UINT r;

        g_trk_vs = NULL;    if (fn_gvs(rawdev, &g_trk_vs) == 0 && g_trk_vs) { void *t = g_trk_vs; msaa_com_release(&t); }
        msaa_get_vs_masks(g_trk_vs, &g_trk_vs_pmask, &g_trk_vs_amask);
        g_trk_ps = NULL;    if (fn_gps(rawdev, &g_trk_ps) == 0 && g_trk_ps) { void *t = g_trk_ps; msaa_com_release(&t); }
        g_trk_vdecl = NULL; if (fn_gvd(rawdev, &g_trk_vdecl) == 0 && g_trk_vdecl) { void *t = g_trk_vdecl; msaa_com_release(&t); }
        g_trk_ib = NULL;    if (fn_gib(rawdev, &g_trk_ib) == 0 && g_trk_ib) { void *t = g_trk_ib; msaa_com_release(&t); }
        g_trk_tex0 = NULL;  if (fn_gtex(rawdev, 0, &g_trk_tex0) == 0 && g_trk_tex0) { void *t = g_trk_tex0; msaa_com_release(&t); }

        g_trk_stream_mask = 0;
        for (s = 0; s < MSAA_MAX_STREAMS; ++s) {
            void *vb = NULL;
            UINT off = 0, stride = 0;
            if (fn_gst(rawdev, (UINT)s, &vb, &off, &stride) == 0 && vb) {
                void *t = vb;
                msaa_com_release(&t);
                g_trk_stream_mask |= (uint8_t)(1u << s);
            }
            g_trk_streams[s].vb     = vb;
            g_trk_streams[s].offset = off;
            g_trk_streams[s].stride = stride;
        }

        g_trk_vsb_mask = msaa_read_vsb_mask(rawdev);

        if (fn_gvsc(rawdev, 0, cur_vsc, 256) == 0) {
            const uint32_t *src = (const uint32_t *)cur_vsc;
            uint32_t *dst = (uint32_t *)g_trk_vsc;
            for (r = 0; r < 256u; ++r, src += 4, dst += 4) {
                if (dst[0] != src[0] || dst[1] != src[1] || dst[2] != src[2] || dst[3] != src[3]) {
                    uint32_t bit = 1u << (r & 31u);
                    dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = src[3];
                    g_trk_vs_dirty[r >> 5] |= bit;
                    g_z_view_written_mask[r >> 5] |= bit;
                }
            }
        }
        if (fn_gpsc(rawdev, 0, cur_psc, MSAA_PS_CONST_TRACK) == 0) {
            const uint32_t *src = (const uint32_t *)cur_psc;
            uint32_t *dst = (uint32_t *)g_trk_psc;
            for (r = 0; r < MSAA_PS_CONST_TRACK; ++r, src += 4, dst += 4) {
                if (dst[0] != src[0] || dst[1] != src[1] || dst[2] != src[2] || dst[3] != src[3]) {
                    dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = src[3];
                    g_trk_ps_dirty |= (1u << r);
                    g_z_view_ps_written_mask |= (1u << r);
                }
            }
        }
    }
}

/* ---- Ultra-Fast Z-Only Replay into RT[6] (INTZ) + FOURCC_NULL RT ---- */
static void msaa_apply_vsb_delta(void *rawdev, uint16_t cur_mask, uint16_t want_mask)
{
    uint16_t diff = (uint16_t)(cur_mask ^ want_mask);
    UINT lo = 0, hi = 15, i;
    BOOL tmp[16];
    if (!diff || !HUB_ORIG(SetVSCB))
        return;
    while (lo < 16u && ((diff >> lo) & 1u) == 0u) lo++;
    while (hi > lo && ((diff >> hi) & 1u) == 0u) hi--;
    for (i = lo; i <= hi; ++i)
        tmp[i - lo] = ((want_mask >> i) & 1u) ? TRUE : FALSE;
    HUB_ORIG(SetVSCB)(rawdev, lo, tmp, hi - lo + 1u);
}

static void msaa_replay_z_to_intz_if_needed(void)
{
    void *ksg_dev;
    void *rawdev;
    void **vt;
    void **hud;
    void *intz_surf_raw;
    void *z_rt_raw;
    pfn_set_rt_t fn_srt;
    pfn_set_ds_t fn_sds;
    pfn_clear_t  fn_clr;
    pfn_set_vp_t fn_svp;
    pfn_get_vp_t fn_gvp;
    pfn_get_rs_t fn_grs;
    pfn_set_vs_t fn_replay_vs;
    pfn_set_ps_t fn_replay_ps;
    msaa_viewport_t saved_vp, full_vp;
    DWORD saved_cwrite = 0xFu, saved_ablend = 1u, saved_scissor = 0u;
    DWORD saved_zen = 1u, saved_zwr = 1u, saved_zfn = 4u, saved_cull = 2u;
    DWORD saved_at = 0u, saved_ar = 0u, saved_af = 5u;
    DWORD saved_dbias = 0u, saved_sbias = 0u;
    void *cur_vs = (void *)(DWORD_PTR)1;
    void *cur_ps = (void *)(DWORD_PTR)1;
    void *cur_vd = (void *)(DWORD_PTR)1;
    void *cur_ib = (void *)(DWORD_PTR)1;
    void *cur_tex0 = (void *)(DWORD_PTR)1;
    msaa_stream_t cur_st[MSAA_MAX_STREAMS];
    uint8_t cur_stream_mask = 0x0Fu;
    DWORD cur_cull = 0xFFFFFFFFu, cur_zfn = 0xFFFFFFFFu;
    DWORD cur_dbias = 0xFFFFFFFFu, cur_sbias = 0xFFFFFFFFu;
    int   cur_alpha = -1;
    DWORD cur_aref = 0xFFFFFFFFu, cur_afunc = 0xFFFFFFFFu;
    uint16_t cur_vsb_mask;
    uint32_t i, n_opaque = 0, n_alpha = 0, n_vscb_sets = 0;
    LARGE_INTEGER t0, t1;

    if (!g_in_msaa_scene || !g_z_recording || g_z_replayed_this_view)
        return;

    g_z_recording = 0;
    g_z_rec_active = 0;
    g_z_replayed_this_view = 1;

    if (g_z_ndraws == 0 || !msaa_need_intz_depth())
        return;

    if (!g_va.d3d.dat_dx9dev_ptr || !g_va.gfx.dat_rt_chain_ptr)
        return;
    ksg_dev = *(void **)g_va.d3d.dat_dx9dev_ptr;
    hud     = *(void ***)g_va.gfx.dat_rt_chain_ptr;
    if (!sm5_is_valid_ptr(ksg_dev))
        return;
    rawdev = *(void **)((char *)ksg_dev + 0xF8);
    intz_surf_raw = (sm5_is_valid_ptr(hud) && sm5_is_valid_ptr(hud[6]))
                  ? *(void **)((char *)hud[6] + 8) : g_cur_orig_ds_raw;
    if (!sm5_is_valid_ptr(rawdev) || !sm5_is_valid_ptr(intz_surf_raw))
        return;

    QueryPerformanceCounter(&t0);

    vt     = *(void ***)rawdev;
    fn_srt = (pfn_set_rt_t)vt[D3D9_VT_SET_RT];
    fn_sds = (pfn_set_ds_t)vt[D3D9_VT_SET_DS];
    fn_clr = (pfn_clear_t)vt[D3D9_VT_CLEAR];
    fn_svp = (pfn_set_vp_t)vt[D3D9_VT_SET_VIEWPORT];
    fn_gvp = (pfn_get_vp_t)vt[D3D9_VT_GET_VIEWPORT];
    fn_grs = (pfn_get_rs_t)vt[D3D9_VT_GET_RS];

    /* Unbind any active pair resolver and use true raw d3d9.dll SetVS/SetPS during Z-only replay */
    if (!HUB_ORIG(SetVS) || !HUB_ORIG(SetPS) || !HUB_ORIG(SetRS) ||
        !HUB_ORIG(SetVDecl) || !HUB_ORIG(SetIdx) || !HUB_ORIG(SetTex) ||
        !HUB_ORIG(SetStream) || !HUB_ORIG(DrawPrim) || !HUB_ORIG(DrawIP))
        return;
    d3d_hub_invalidate_hw_shaders(0);
    fn_replay_vs = HUB_ORIG(SetVS);
    fn_replay_ps = HUB_ORIG(SetPS);

    /* Flush any pending game batch before touching raw D3D9 device */
    if (*(uint32_t *)((char *)ksg_dev + 0xC0) != 0)
        ((pfn_flush_batch_t)g_va.gfx.fn_flush_prim_batch)(ksg_dev);

    /* Cleanly clear ATOC / forced-AlphaBlend=0 before snapshotting & replaying */
    msaa_clear_atoc_state(rawdev);

    g_z_replaying = 1;

    /* Save minimal D3D9 states that Z-replay modifies (R133: reuse already-tracked g_trk_* RS
     * instead of 9 redundant GetRenderState D3D9 calls per frame!) */
    fn_gvp(rawdev, &saved_vp);
    fn_grs(rawdev, D3DRS_COLORWRITEENABLE,    &saved_cwrite);
    fn_grs(rawdev, D3DRS_SCISSORTESTENABLE,   &saved_scissor);
    saved_ablend = g_trk_ablend;
    saved_zen    = g_trk_zenable;
    saved_zwr    = g_trk_zwrite;
    saved_zfn    = g_trk_zfunc;
    saved_cull   = g_trk_cull;
    saved_at     = g_trk_atest;
    saved_ar     = g_trk_aref;
    saved_af     = g_trk_afunc;
    saved_dbias  = g_trk_depth_bias;
    saved_sbias  = g_trk_slope_bias;

    /* Switch cleanly: DS=NULL -> RT0=NULL_RT(1x) -> DS=INTZ(1x) */
    z_rt_raw = g_null_rt_raw ? g_null_rt_raw : g_cur_orig_rt_raw;
    fn_sds(rawdev, NULL);
    fn_srt(rawdev, 0, z_rt_raw);
    fn_sds(rawdev, intz_surf_raw);

    full_vp.X = 0;
    full_vp.Y = 0;
    full_vp.Width  = (DWORD)g_surf_w;
    full_vp.Height = (DWORD)g_surf_h;
    full_vp.MinZ = 0.0f;
    full_vp.MaxZ = 1.0f;
    fn_svp(rawdev, &full_vp);

    HUB_ORIG(SetRS)(rawdev, D3DRS_SCISSORTESTENABLE, 0u);
    HUB_ORIG(SetRS)(rawdev, D3DRS_MULTISAMPLEANTIALIAS, 0u);
    HUB_ORIG(SetRS)(rawdev, D3DRS_COLORWRITEENABLE, 0u);
    HUB_ORIG(SetRS)(rawdev, D3DRS_ALPHABLENDENABLE, 0u);
    HUB_ORIG(SetRS)(rawdev, D3DRS_ZENABLE, 1u);
    HUB_ORIG(SetRS)(rawdev, D3DRS_ZWRITEENABLE, 1u);

    fn_clr(rawdev, 0, NULL, D3DCLEAR_ZBUFFER, 0u, 1.0f, 0u);

    /* R133: Upload ONLY VS registers that were both written during this view AND read by a
     * recorded Z-Replay shader (skips uploading unchanged/lighting/fog ranges twice per frame). */
    {
        uint32_t touch_mask[8];
        UINT w;
        for (w = 0; w < 8u; ++w)
            touch_mask[w] = g_z_view_written_mask[w] & g_z_union_pos_mask[w];
        msaa_upload_masked_vsc(rawdev, g_init_vsc, touch_mask);
    }
    if (g_z_track_alpha && (g_z_view_ps_written_mask & g_z_union_ps_mask) != 0u)
        msaa_upload_masked_psc(rawdev, g_init_psc, g_z_view_ps_written_mask & g_z_union_ps_mask);
    if (HUB_ORIG(SetVSCB)) {
        BOOL init_b[16];
        int bi;
        for (bi = 0; bi < 16; ++bi)
            init_b[bi] = ((g_init_vsb_mask >> bi) & 1u) ? TRUE : FALSE;
        HUB_ORIG(SetVSCB)(rawdev, 0, init_b, 16);
    }
    cur_vsb_mask = g_init_vsb_mask;
    cur_dbias = saved_dbias;
    cur_sbias = saved_sbias;

    memset(cur_st, 0xFF, sizeof(cur_st));

    /* Replay recorded Z-writing draws directly on raw D3D9 device */
    for (i = 0; i < g_z_ndraws; ++i) {
        const msaa_zdraw_t *d = &g_z_draws[i];
        uint32_t c;

        /* Apply delta constant chunks for this draw */
        for (c = 0; c < d->chunk_count; ++c) {
            const msaa_cchunk_t *ch = &g_z_chunks[d->chunk_first + c];
            if (ch->is_ps == 0) {
                HUB_ORIG(SetVSCF)(rawdev, ch->start_reg, g_z_floats + ch->float_off, ch->count);
            } else {
                HUB_ORIG(SetPSCF)(rawdev, ch->start_reg, g_z_floats + ch->float_off, ch->count);
            }
        }

        /* Apply VS boolean constants (b0=bSkin, b1..b15) when changed! */
        if (d->vs_bool_mask != cur_vsb_mask) {
            msaa_apply_vsb_delta(rawdev, cur_vsb_mask, d->vs_bool_mask);
            cur_vsb_mask = d->vs_bool_mask;
            n_vscb_sets++;
        }

        if (d->vs != cur_vs) {
            cur_vs = d->vs;
            fn_replay_vs(rawdev, cur_vs);
        }
        if (d->vdecl != cur_vd) {
            cur_vd = d->vdecl;
            HUB_ORIG(SetVDecl)(rawdev, cur_vd);
        }
        if ((DWORD)d->cull_mode != cur_cull) {
            cur_cull = (DWORD)d->cull_mode;
            HUB_ORIG(SetRS)(rawdev, D3DRS_CULLMODE, cur_cull);
        }
        if ((DWORD)d->z_func != cur_zfn) {
            cur_zfn = (DWORD)d->z_func;
            HUB_ORIG(SetRS)(rawdev, D3DRS_ZFUNC, cur_zfn);
        }
        if (d->depth_bias != cur_dbias) {
            cur_dbias = d->depth_bias;
            HUB_ORIG(SetRS)(rawdev, D3DRS_DEPTHBIAS, cur_dbias);
        }
        if (d->slope_bias != cur_sbias) {
            cur_sbias = d->slope_bias;
            HUB_ORIG(SetRS)(rawdev, D3DRS_SLOPESCALEDEPTHBIAS, cur_sbias);
        }

        if (!d->is_alpha) {
            /* Fast opaque Z-only path: PixelShader = NULL, AlphaTest = OFF (2x HW Z-rate!) */
            if (cur_alpha != 0) {
                cur_alpha = 0;
                HUB_ORIG(SetRS)(rawdev, D3DRS_ALPHATESTENABLE, 0u);
            }
            if (cur_ps != NULL) {
                cur_ps = NULL;
                fn_replay_ps(rawdev, NULL);
            }
            n_opaque++;
        } else {
            /* Alpha-tested foliage/trees/hair: keep PS + tex0 + alpha-test, COLORWRITE=0 */
            if (cur_alpha != 1) {
                cur_alpha = 1;
                HUB_ORIG(SetRS)(rawdev, D3DRS_ALPHATESTENABLE, 1u);
            }
            if ((DWORD)d->alpha_ref != cur_aref) {
                cur_aref = (DWORD)d->alpha_ref;
                HUB_ORIG(SetRS)(rawdev, D3DRS_ALPHAREF, cur_aref);
            }
            if ((DWORD)d->alpha_func != cur_afunc) {
                cur_afunc = (DWORD)d->alpha_func;
                HUB_ORIG(SetRS)(rawdev, D3DRS_ALPHAFUNC, cur_afunc);
            }
            if (d->ps != cur_ps) {
                cur_ps = d->ps;
                fn_replay_ps(rawdev, cur_ps);
            }
            if (d->tex0 != cur_tex0) {
                cur_tex0 = d->tex0;
                HUB_ORIG(SetTex)(rawdev, 0, cur_tex0);
            }
            n_alpha++;
        }

        /* Fast stream-0 check (SM5 almost exclusively uses stream 0) */
        if (d->streams[0].vb != cur_st[0].vb ||
            d->streams[0].offset != cur_st[0].offset ||
            d->streams[0].stride != cur_st[0].stride) {
            cur_st[0] = d->streams[0];
            HUB_ORIG(SetStream)(rawdev, 0u, cur_st[0].vb, cur_st[0].offset, cur_st[0].stride);
        }
        if (((d->stream_mask | cur_stream_mask) & 0x0Eu) != 0u) {
            int s;
            for (s = 1; s < MSAA_MAX_STREAMS; ++s) {
                if (d->streams[s].vb != cur_st[s].vb ||
                    d->streams[s].offset != cur_st[s].offset ||
                    d->streams[s].stride != cur_st[s].stride) {
                    cur_st[s] = d->streams[s];
                    HUB_ORIG(SetStream)(rawdev, (UINT)s, cur_st[s].vb, cur_st[s].offset, cur_st[s].stride);
                }
            }
            cur_stream_mask = d->stream_mask;
        }

        if (d->is_indexed) {
            if (d->ib != cur_ib) {
                cur_ib = d->ib;
                HUB_ORIG(SetIdx)(rawdev, cur_ib);
            }
            HUB_ORIG(DrawIP)(rawdev, d->prim_type, d->base_vtx, d->min_vtx,
                          d->num_verts, d->start_idx, d->prim_count);
        } else {
            HUB_ORIG(DrawPrim)(rawdev, d->prim_type, d->start_idx, d->prim_count);
        }
    }

    /* Restore MSAA Color + MSAA Depth and exact pre-replay D3D9 states */
    fn_sds(rawdev, NULL);
    fn_srt(rawdev, 0, g_bound_raw_rt0 ? g_bound_raw_rt0 : g_msaa_color_raw);
    fn_sds(rawdev, g_bound_raw_ds ? g_bound_raw_ds : g_msaa_depth_raw);
    fn_svp(rawdev, &saved_vp);

    {
        uint32_t touch_mask[8];
        UINT w;
        for (w = 0; w < 8u; ++w)
            touch_mask[w] = g_z_view_written_mask[w] & g_z_union_pos_mask[w];
        msaa_upload_masked_vsc(rawdev, g_trk_vsc, touch_mask);
    }
    if (g_z_track_alpha && (g_z_view_ps_written_mask & g_z_union_ps_mask) != 0u)
        msaa_upload_masked_psc(rawdev, g_trk_psc, g_z_view_ps_written_mask & g_z_union_ps_mask);
    if (HUB_ORIG(SetVSCB)) {
        BOOL rest_b[16];
        int bi;
        for (bi = 0; bi < 16; ++bi)
            rest_b[bi] = ((g_trk_vsb_mask >> bi) & 1u) ? TRUE : FALSE;
        HUB_ORIG(SetVSCB)(rawdev, 0, rest_b, 16);
    }
    /* Invalidate hub hw shader cache & restore through vtable so hub/shadow_cascade re-sync */
    d3d_hub_invalidate_hw_shaders(0);
    ((pfn_set_vs_t)vt[D3D9_VT_SET_VS])(rawdev, g_trk_vs);
    ((pfn_set_ps_t)vt[D3D9_VT_SET_PS])(rawdev, g_trk_ps);
    HUB_ORIG(SetVDecl)(rawdev, g_trk_vdecl);
    HUB_ORIG(SetIdx)(rawdev, g_trk_ib);
    HUB_ORIG(SetTex)(rawdev, 0, g_trk_tex0);
    {
        int s;
        for (s = 0; s < MSAA_MAX_STREAMS; ++s)
            HUB_ORIG(SetStream)(rawdev, (UINT)s, g_trk_streams[s].vb,
                             g_trk_streams[s].offset, g_trk_streams[s].stride);
    }

    HUB_ORIG(SetRS)(rawdev, D3DRS_COLORWRITEENABLE,     saved_cwrite);
    HUB_ORIG(SetRS)(rawdev, D3DRS_ALPHABLENDENABLE,     saved_ablend);
    HUB_ORIG(SetRS)(rawdev, D3DRS_SCISSORTESTENABLE,    saved_scissor);
    HUB_ORIG(SetRS)(rawdev, D3DRS_ZENABLE,              saved_zen);
    HUB_ORIG(SetRS)(rawdev, D3DRS_ZWRITEENABLE,         saved_zwr);
    HUB_ORIG(SetRS)(rawdev, D3DRS_ZFUNC,                saved_zfn);
    HUB_ORIG(SetRS)(rawdev, D3DRS_CULLMODE,             saved_cull);
    HUB_ORIG(SetRS)(rawdev, D3DRS_ALPHATESTENABLE,      saved_at);
    HUB_ORIG(SetRS)(rawdev, D3DRS_ALPHAREF,             saved_ar);
    HUB_ORIG(SetRS)(rawdev, D3DRS_ALPHAFUNC,            saved_af);
    HUB_ORIG(SetRS)(rawdev, D3DRS_DEPTHBIAS,            saved_dbias);
    HUB_ORIG(SetRS)(rawdev, D3DRS_SLOPESCALEDEPTHBIAS,  saved_sbias);
    HUB_ORIG(SetRS)(rawdev, D3DRS_MULTISAMPLEANTIALIAS, (g_z_subpass_depth == 0) ? 1u : 0u);

    g_z_replaying = 0;

    QueryPerformanceCounter(&t1);
    g_cfg.stat_z_draws_total  = g_z_ndraws;
    g_cfg.stat_z_draws_opaque = n_opaque;
    g_cfg.stat_z_draws_alpha  = n_alpha;
    g_cfg.stat_z_floats_used  = g_z_nfloats;
    g_cfg.stat_z_chunks       = g_z_nchunks;
    g_cfg.stat_z_vscb_sets    = n_vscb_sets;
    g_cfg.stat_z_replays++;
    if (g_qpc_freq.QuadPart > 0) {
        g_cfg.stat_z_us = (uint32_t)(((t1.QuadPart - t0.QuadPart) * 1000000LL) / g_qpc_freq.QuadPart);
    }
}

static void __attribute__((used, cdecl, force_align_arg_pointer)) msaa_on_before_lensflare_c(void)
{
    msaa_replay_z_to_intz_if_needed();
}

static void __attribute__((used, cdecl, force_align_arg_pointer)) msaa_on_before_widgets_c(void)
{
    msaa_replay_z_to_intz_if_needed();
}

void gfx_msaa_ensure_z_replayed(void)
{
    msaa_replay_z_to_intz_if_needed();
}

/* ---- MSAA-Safe RenderTarget / DepthStencil Transition Guard (0x6268F7) ---- */
static void __attribute__((used, cdecl, force_align_arg_pointer)) msaa_setup_rt_msaa_safe_c(void *ksg_dev)
{
    void *rawdev;
    void **vt;
    uint32_t *cur;
    uint32_t *cached;
    int want_nrt, old_nrt, i;
    void *want_rt0, *want_ds;
    void *raw_rt0, *raw_ds;
    int is_main_msaa;
    pfn_set_rt_t fn_srt;
    pfn_set_ds_t fn_sds;

    if (!g_in_msaa_scene || !ksg_dev)
        return;

    rawdev = *(void **)((char *)ksg_dev + 0xF8);
    cur    = *(uint32_t **)((char *)ksg_dev + 0x7C);
    cached = *(uint32_t **)((char *)ksg_dev + 0x80);
    if (!rawdev || !cur || !cached)
        return;

    vt     = *(void ***)rawdev;
    fn_srt = (pfn_set_rt_t)vt[D3D9_VT_SET_RT];
    fn_sds = (pfn_set_ds_t)vt[D3D9_VT_SET_DS];

    want_nrt = (int)cur[1];
    want_ds  = (void *)(DWORD_PTR)cur[2];
    want_rt0 = (want_nrt > 0) ? (void *)(DWORD_PTR)cur[3] : NULL;
    is_main_msaa = (want_rt0 == (void *)g_msaa_color_wrap) ? 1 : 0;

    raw_rt0 = want_rt0 ? *(void **)((char *)want_rt0 + 8) : NULL;
    {
        int was_subpass = g_z_subpass_depth;
        if (is_main_msaa) {
            raw_ds = want_ds ? *(void **)((char *)want_ds + 8) : NULL;
            g_z_subpass_depth = 0;
        } else {
            g_z_subpass_depth = 1;
            if (want_ds == (void *)g_msaa_depth_wrap) {
                /* Sub-pass (Water Reflection / LensFlare 16x16 / RT[0] distortion) inherited
                 * our MSAA depth while binding a non-MSAA RT -> substitute 1x D24S8 surface! */
                raw_ds = g_aux_ds1x_raw;
                g_cfg.stat_mismatch_guards++;
            } else {
                raw_ds = want_ds ? *(void **)((char *)want_ds + 8) : NULL;
            }
        }
        msaa_sync_rec_active();

        if (raw_rt0 != g_bound_raw_rt0 || raw_ds != g_bound_raw_ds ||
            cached[1] != cur[1] || cached[2] != cur[2] ||
            (want_nrt > 0 && cached[3] != cur[3])) {

            if (!is_main_msaa)
                msaa_clear_atoc_state(rawdev);

            /* Always unbind DS first so 4x<->1x transitions never trigger D3DERR_INVALIDCALL */
            fn_sds(rawdev, NULL);

            for (i = 0; i < want_nrt; ++i) {
                void *rt_w = (void *)(DWORD_PTR)cur[3 + i];
                void *rt_r = rt_w ? *(void **)((char *)rt_w + 8) : NULL;
                fn_srt(rawdev, (DWORD)i, rt_r);
                cached[3 + i] = cur[3 + i];
            }
            old_nrt = (int)cached[1];
            for (i = (want_nrt > 0 ? want_nrt : 1); i < old_nrt; ++i) {
                fn_srt(rawdev, (DWORD)i, NULL);
                cached[3 + i] = 0;
            }

            fn_sds(rawdev, raw_ds);

            cached[0] = cur[0];
            cached[1] = cur[1];
            cached[2] = cur[2];

            g_bound_raw_rt0 = raw_rt0;
            g_bound_raw_ds  = raw_ds;

            if (HUB_ORIG(SetRS))
                HUB_ORIG(SetRS)(rawdev, D3DRS_MULTISAMPLEANTIALIAS, is_main_msaa ? 1u : 0u);

            /* Returning from a non-MSAA sub-pass (e.g. water reflection): re-sync tracker */
            if (is_main_msaa && was_subpass)
                msaa_resync_after_subpass(rawdev);
        }
    }
}

/* ---- MSAA-Safe StretchRect_R70 Wrapper (0x6297D0) ---- */
static int msaa_stretchrect_msaa_c(void *ksg_dev, int idx, const RECT *src_rect,
                           void *dst_wrap, const RECT *dst_rect)
{
    uint32_t *cur;
    void *src_wrap = NULL;
    void *src_raw, *dst_raw, *rawdev;
    pfn_stretch_rect_t fn_sr;

    if (!ksg_dev || !dst_wrap)
        return -1;

    cur = *(uint32_t **)((char *)ksg_dev + 0x7C);
    if (cur && idx >= 0 && idx < (int)cur[1])
        src_wrap = (void *)(DWORD_PTR)cur[3 + idx];

    if (*(uint32_t *)((char *)ksg_dev + 0xC0) != 0)
        ((pfn_flush_batch_t)g_va.gfx.fn_flush_prim_batch)(ksg_dev);

    rawdev  = *(void **)((char *)ksg_dev + 0xF8);
    src_raw = src_wrap ? *(void **)((char *)src_wrap + 8) : NULL;
    dst_raw = *(void **)((char *)dst_wrap + 8);
    if (!rawdev || !src_raw || !dst_raw)
        return -1;

    fn_sr = (pfn_stretch_rect_t)(*(void ***)rawdev)[D3D9_VT_STRETCH_RECT];

    /* Phase 1 FP16 MSAA: hardware-resolve FP16 4x -> scene_hdr FP16 1x, then PS-blit -> dst BGRA8 */
    if (src_raw == g_msaa_color_raw && g_surf_is_fp16) {
        void *sc_tex = NULL, *sc_surf = NULL;
        int dst_w = (int)*(const uint32_t *)((const char *)dst_wrap + 0x18);
        int dst_h = (int)*(const uint32_t *)((const char *)dst_wrap + 0x1C);
        if (dst_w > 0 && dst_h > 0 &&
            (g_has_hdr_bridge && g_hdr_bridge.acquire_scene_rt) && g_hdr_bridge.acquire_scene_rt(rawdev, g_surf_w, g_surf_h, &sc_tex, &sc_surf)) {
            fn_sr(rawdev, g_msaa_color_raw, NULL, sc_surf, NULL, D3DTEXF_NONE);
            if ((g_has_hdr_bridge && g_hdr_bridge.blit_to_ldr) && g_hdr_bridge.blit_to_ldr(rawdev, sc_tex, g_surf_w, g_surf_h, src_rect,
                                    dst_raw, dst_w, dst_h, dst_rect, 1)) {
                return 0; /* S_OK */
            }
        }
    }

    /* If source is our MSAA RT and rects are non-NULL (sub-rect shimmer/refraction copy),
     * resolve full MSAA surface to g_cur_orig_rt_raw first, then copy sub-rect cleanly. */
    if (src_raw == g_msaa_color_raw && (src_rect != NULL || dst_rect != NULL) && g_cur_orig_rt_raw) {
        fn_sr(rawdev, g_msaa_color_raw, NULL, g_cur_orig_rt_raw, NULL, D3DTEXF_NONE);
        return (int)fn_sr(rawdev, g_cur_orig_rt_raw, src_rect, dst_raw, dst_rect, D3DTEXF_POINT);
    }

    return (int)fn_sr(rawdev, src_raw, src_rect, dst_raw, dst_rect,
                      (src_raw == g_msaa_color_raw) ? D3DTEXF_NONE : D3DTEXF_POINT);
}

/* ---- Main Entry/Exit Wrapper for RG_BattleFrame_DrawPlayerView_R112 ---- */
static char msaa_draw_player_view_c(int view_idx, d3d_pfn_draw_view_t fn_draw)
{
    void *ksg_dev;
    void *rawdev;
    uint32_t *cur;
    uint32_t *cached;
    void *orig_rt, *orig_ds;
    void *orig_rt_raw, *orig_ds_raw;
    int w, h;
    void **vt;
    pfn_set_rt_t       fn_srt;
    pfn_set_ds_t       fn_sds;
    pfn_clear_t        fn_clr;
    pfn_stretch_rect_t fn_sr;
    char ret;

    if (!g_cfg.live_enable)
        return fn_draw(view_idx);

    ksg_dev = *(void **)g_va.d3d.dat_dx9dev_ptr;
    if (!ksg_dev)
        return fn_draw(view_idx);

    rawdev = *(void **)((char *)ksg_dev + 0xF8);
    cur    = *(uint32_t **)((char *)ksg_dev + 0x7C);
    cached = *(uint32_t **)((char *)ksg_dev + 0x80);
    if (!rawdev || !cur || !cached || cur[1] < 1)
        return fn_draw(view_idx);

    orig_ds = (void *)(DWORD_PTR)cur[2];
    orig_rt = (void *)(DWORD_PTR)cur[3];
    if (!orig_rt || !orig_ds)
        return fn_draw(view_idx);

    orig_rt_raw = *(void **)((char *)orig_rt + 8);
    orig_ds_raw = *(void **)((char *)orig_ds + 8);
    w = (int)*(const uint32_t *)((const char *)orig_rt + 0x18);
    h = (int)*(const uint32_t *)((const char *)orig_rt + 0x1C);
    if (!orig_rt_raw || !orig_ds_raw || w <= 0 || h <= 0)
        return fn_draw(view_idx);

    if (!d3d_hub_is_active() || !d3d_hub_ensure_device(rawdev) || !HUB_ORIG(SetRS))
        return fn_draw(view_idx);
    if (!msaa_ensure_surfaces(ksg_dev, rawdev, w, h))
        return fn_draw(view_idx);

    /* Clone native 68-byte CDX9Surface wrappers so width/height/viewports match bit-for-bit */
    memcpy(g_msaa_color_wrap, orig_rt, 68);
    *(uint32_t *)(g_msaa_color_wrap + 4) = 0x10000u; /* pinned refcount */
    *(void **)(g_msaa_color_wrap + 8)    = g_msaa_color_raw;

    memcpy(g_msaa_depth_wrap, orig_ds, 68);
    *(uint32_t *)(g_msaa_depth_wrap + 4) = 0x10000u; /* pinned refcount */
    *(void **)(g_msaa_depth_wrap + 8)    = g_msaa_depth_raw;

    /* Swap top-of-stack RT record in-place */
    cur[2] = (uint32_t)(DWORD_PTR)g_msaa_depth_wrap;
    cur[3] = (uint32_t)(DWORD_PTR)g_msaa_color_wrap;
    *(void **)((char *)ksg_dev + 8) = (void *)g_msaa_color_wrap;

    vt     = *(void ***)rawdev;
    fn_srt = (pfn_set_rt_t)vt[D3D9_VT_SET_RT];
    fn_sds = (pfn_set_ds_t)vt[D3D9_VT_SET_DS];
    fn_clr = (pfn_clear_t)vt[D3D9_VT_CLEAR];
    fn_sr  = (pfn_stretch_rect_t)vt[D3D9_VT_STRETCH_RECT];

    /* Bind MSAA Color + MSAA Depth cleanly (DS=NULL first!) and clear */
    fn_sds(rawdev, NULL);
    fn_srt(rawdev, 0, g_msaa_color_raw);
    fn_sds(rawdev, g_msaa_depth_raw);
    fn_clr(rawdev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL,
           0xFF323232u, 1.0f, 0u);
    HUB_ORIG(SetRS)(rawdev, D3DRS_MULTISAMPLEANTIALIAS, 1u);

    cached[0] = cur[0];
    cached[1] = cur[1];
    cached[2] = cur[2];
    cached[3] = cur[3];
    *((unsigned char *)ksg_dev + 0x91) = 0; /* RT state is now clean */

    g_cur_ksg_dev      = ksg_dev;
    g_cur_orig_rt_raw  = orig_rt_raw;
    g_cur_orig_ds_raw  = orig_ds_raw;
    g_bound_raw_rt0    = g_msaa_color_raw;
    g_bound_raw_ds     = g_msaa_depth_raw;
    g_z_subpass_depth  = 0;
    g_atoc_cur_on      = 0;
    g_atoc_forced_ab0  = 0;
    g_atoc_draws_cur   = 0;
    g_in_msaa_scene    = 1;
    g_in_msaa_flag = 1;
    if (d3d_hub_is_active())
        d3d_hub_set_active_tracker(&g_msaa_hub_tracker);

    /* Arm Z-recording ONLY if depth consumers need INTZ this frame */
    g_z_ndraws = 0;
    g_z_nchunks = 0;
    g_z_nfloats = 0;
    g_z_replayed_this_view = 0;
    if (msaa_need_intz_depth() && msaa_ensure_arenas()) {
        g_z_track_alpha = msaa_want_depth_alpha();
        memset(g_z_view_written_mask, 0, sizeof(g_z_view_written_mask));
        memset(g_z_union_pos_mask, 0, sizeof(g_z_union_pos_mask));
        g_z_last_or_pmask = NULL;
        g_z_view_ps_written_mask = 0;
        g_z_union_ps_mask = 0;
        msaa_snapshot_initial_state(rawdev);
        g_trk_full_valid = 1;
        g_z_recording = 1;
        g_z_rec_active = 1;
    } else {
        g_trk_full_valid = 0;
        g_z_recording = 0;
        g_z_rec_active = 0;
        if (g_cfg.live_atoc && g_atoc_supported)
            msaa_snapshot_rs_state(rawdev);
        g_cfg.stat_z_draws_total  = 0;
        g_cfg.stat_z_draws_opaque = 0;
        g_cfg.stat_z_draws_alpha  = 0;
        g_cfg.stat_z_us           = 0;
        g_cfg.stat_z_chunks       = 0;
        g_cfg.stat_z_vscb_sets    = 0;
    }

    /* Execute the game's full 3D scene pass on hardware MSAA! */
    ret = fn_draw(view_idx);

    /* Safety fallback: if neither LensFlare nor Widgets triggered Z-Replay (e.g. for DOF) */
    if (g_z_recording && !g_z_replayed_this_view)
        msaa_replay_z_to_intz_if_needed();

    /* Flush any pending primitive batch before resolving */
    if (*(uint32_t *)((char *)ksg_dev + 0xC0) != 0)
        ((pfn_flush_batch_t)g_va.gfx.fn_flush_prim_batch)(ksg_dev);

    msaa_clear_atoc_state(rawdev);
    g_cfg.stat_atoc_draws = g_atoc_draws_cur;

    g_trk_full_valid   = 0;
    g_z_recording      = 0;
    g_z_rec_active     = 0;
    g_in_msaa_scene    = 0;
    g_in_msaa_flag = 0;
    if (d3d_hub_is_active())
        d3d_hub_set_active_tracker(NULL);

    /* Single hardware MSAA resolve:
     *   - Phase 1 FP16 MSAA: resolve FP16 4x -> scene_hdr FP16 1x -> unified HDR Bloom+Tonemap+CAS -> orig_rt_raw
     *   - Stock BGRA8 MSAA:  resolve directly into orig_rt_raw */
    if (g_surf_is_fp16) {
        void *sc_tex = NULL, *sc_surf = NULL;
        if ((g_has_hdr_bridge && g_hdr_bridge.acquire_scene_rt) && g_hdr_bridge.acquire_scene_rt(rawdev, w, h, &sc_tex, &sc_surf) &&
            fn_sr(rawdev, g_msaa_color_raw, NULL, sc_surf, NULL, D3DTEXF_NONE) == 0) {
            g_cfg.stat_resolves++;
            if (g_has_hdr_bridge && g_hdr_bridge.run_postfx) g_hdr_bridge.run_postfx(rawdev, sc_tex, w, h, orig_rt_raw, w, h, view_idx);
        }
    } else if (fn_sr(rawdev, g_msaa_color_raw, NULL, orig_rt_raw, NULL, D3DTEXF_NONE) == 0) {
        g_cfg.stat_resolves++;
    }

    /* Restore top-of-stack RT record & D3D9 bindings cleanly (DS=NULL first!) */
    cur[2] = (uint32_t)(DWORD_PTR)orig_ds;
    cur[3] = (uint32_t)(DWORD_PTR)orig_rt;
    *(void **)((char *)ksg_dev + 8) = orig_rt;

    fn_sds(rawdev, NULL);
    fn_srt(rawdev, 0, orig_rt_raw);
    fn_sds(rawdev, orig_ds_raw);

    cached[2] = cur[2];
    cached[3] = cur[3];
    *((unsigned char *)ksg_dev + 0x91) = 0;

    g_bound_raw_rt0   = orig_rt_raw;
    g_bound_raw_ds    = orig_ds_raw;
    g_cur_ksg_dev     = NULL;
    g_cur_orig_rt_raw = NULL;
    g_cur_orig_ds_raw = NULL;

    /* PostFx passes run on non-MSAA textures; swapchain quad will re-use swapchain MSAA if active */
    HUB_ORIG(SetRS)(rawdev, D3DRS_MULTISAMPLEANTIALIAS, g_cfg.swapchain_boot ? 1u : 0u);

    return ret;
}

/* ---- Byte-verified patch helpers with full rollback ---- */


/* ---- Naked Asm Stubs (3 active sites, 0 live XMM verified in IDA) ---- */

/* 0x4921CE (5B call): before RG_Scene_EndStateSet2_DrawLensFlare_R118 */
static void __attribute__((naked)) stub_lensflare(void)
{
    __asm__ __volatile__(
        "cmp  dword ptr [%P[inm]], 0\n\t"
        "je   1f\n\t"
        "pushfd\n\t"
        "pushad\n\t"
        "call %P[fn]\n\t"
        "popad\n\t"
        "popfd\n\t"
        "1:\n\t"
        "jmp  dword ptr [%P[orig]]\n\t"
        : : [inm]"i"(&g_in_msaa_flag),
            [fn]"i"(msaa_on_before_lensflare_c),
            [orig]"i"(&g_va_draw_lensflare)
    );
}

/* 0x40B4BB (5B call): before RG_BattleFrame_DrawEffectPasses_S186 (Soft Particles + HUD mesh) */
static void __attribute__((naked)) stub_effects(void)
{
    __asm__ __volatile__(
        "cmp  dword ptr [%P[inm]], 0\n\t"
        "je   1f\n\t"
        "pushfd\n\t"
        "pushad\n\t"
        "call %P[fn]\n\t"
        "popad\n\t"
        "popfd\n\t"
        "1:\n\t"
        "jmp  dword ptr [%P[orig]]\n\t"
        : : [inm]"i"(&g_in_msaa_flag),
            [fn]"i"(msaa_on_before_widgets_c),
            [orig]"i"(&g_va_draw_effect_passes)
    );
}

/* 0x6268F7 (5B call): inside GG_KsgDX9Device_SetupRenderTargetsAndDecl_R77
 * Entry: eax = edi = ksg_dev. Calls ApplyColorWriteState FIRST so D3DRS_COLORWRITEENABLE
 * is committed before msaa_setup_rt_msaa_safe_c snapshots state. */
static void __attribute__((naked)) stub_setup_rt(void)
{
    __asm__ __volatile__(
        "call dword ptr [%P[orig]]\n\t"
        "cmp  dword ptr [%P[inm]], 0\n\t"
        "je   1f\n\t"
        "push ecx\n\t"
        "push edx\n\t"
        "push edi\n\t"
        "call %P[fn]\n\t"
        "add  esp, 4\n\t"
        "pop  edx\n\t"
        "pop  ecx\n\t"
        "1:\n\t"
        "ret\n\t"
        : : [inm]"i"(&g_in_msaa_flag),
            [fn]"i"(msaa_setup_rt_msaa_safe_c),
            [orig]"i"(&g_va_apply_color_write)
    );
}

/* ---- D3D Hub & Scene Pipeline Callbacks ---- */
static void msaa_hub_on_pre_reset(void *ksg_dev, int b_full)
{
    (void)ksg_dev;
    (void)b_full;
    msaa_release_surfaces_c("device-reset");
}

static void msaa_hub_on_rt_release(void *rt_chain)
{
    (void)rt_chain;
    msaa_release_surfaces_c("rt-release");
}

static int msaa_pipe_should_run(int view_idx, int is_2p)
{
    (void)view_idx;
    (void)is_2p;
    return (g_msaa_active && g_cfg.live_enable) ? 1 : 0;
}

static char msaa_pipe_draw_view(int view_idx, d3d_pfn_draw_view_t fn_orig)
{
    return msaa_draw_player_view_c(view_idx, fn_orig);
}

static int msaa_pipe_stretch_rect(void *ksg_dev, int idx, const RECT *src_rect,
                                  void *dst_wrap, const RECT *dst_rect, int *out_ret)
{
    if (!g_in_msaa_flag)
        return 0;
    *out_ret = msaa_stretchrect_msaa_c(ksg_dev, idx, src_rect, dst_wrap, dst_rect);
    return 1;
}

/* ---- Expected vanilla bytes (IDA Tier A verified on TW) ---- */
static const uint8_t k_exp_jnz1[6]   = { 0x0F, 0x85, 0x29, 0x01, 0x00, 0x00 };
static const uint8_t k_exp_jnz2[6]   = { 0x0F, 0x85, 0x20, 0x01, 0x00, 0x00 };
static const uint8_t k_exp_push4[2]  = { 0x6A, 0x04 };
static const uint8_t k_exp_mov4[7]   = { 0xC7, 0x45, 0x64, 0x04, 0x00, 0x00, 0x00 };
static const uint8_t k_exp_slot2[4]  = { 0x04, 0x00, 0x00, 0x00 };

/* ---- Public Lifecycle ---- */
int gfx_msaa_install(void)
{
    int req = g_cfg.req_samples;

    if (g_msaa_active)
        return 1;

    if (g_ext_disabled) {
        SM5_LOGI("aa_msaa", "Skipped (disabled externally by '%s') -> 0 patches",
                 g_ext_dis_reason ? g_ext_dis_reason : "?");
        return 0;
    }

    if (req == 1) req = 4;
    if (req != 2 && req != 4 && req != 8) {
        if (req > 0) {
            req = (req >= 8) ? 8 : ((req >= 4) ? 4 : 2);
        } else {
            SM5_LOGI("aa_msaa", "Disabled (MsaaSamples=0) -> 0 patches");
            return 0;
        }
    }
    g_cfg.req_samples = req;

    if (!d3d_hub_is_active() || !d3d_scene_pipe_is_active()) {
        SM5_LOGW("aa_msaa", "Requires d3d_hub + d3d_scene_pipe -> skipped");
        return 0;
    }

    if (!g_va.d3d.dat_dx9dev_ptr || !g_va.gfx.dat_rt_chain_ptr ||
        !g_va.gfx.va_msaa_lensflare_call || !g_va.gfx.fn_draw_lensflare ||
        !g_va.gfx.va_msaa_effects_call   || !g_va.gfx.fn_draw_effect_passes ||
        !g_va.gfx.va_msaa_setup_rt_call  || !g_va.gfx.fn_apply_color_write ||
        !g_va.gfx.fn_flush_prim_batch) {
        SM5_LOGW("aa_msaa", "Incomplete VA profile -> skipped");
        return 0;
    }

    /* Atomic pre-check of all 3 active call sites */
    if (!sm5_hook_verify_rel32_target(g_va.gfx.va_msaa_lensflare_call, 0xE8u, g_va.gfx.fn_draw_lensflare) ||
        !sm5_hook_verify_rel32_target(g_va.gfx.va_msaa_effects_call,   0xE8u, g_va.gfx.fn_draw_effect_passes) ||
        !sm5_hook_verify_rel32_target(g_va.gfx.va_msaa_setup_rt_call,  0xE8u, g_va.gfx.fn_apply_color_write)) {
        SM5_LOGE("aa_msaa", "Pre-check failed -> 0 patches installed");
        return 0;
    }

    QueryPerformanceFrequency(&g_qpc_freq);

    g_va_draw_lensflare     = g_va.gfx.fn_draw_lensflare;
    g_va_draw_effect_passes = g_va.gfx.fn_draw_effect_passes;
    g_va_apply_color_write  = g_va.gfx.fn_apply_color_write;

    /* A) Optional Swapchain MSAA Bypass (FrontEnd/Camp 3D menus without disabling PostFx) */
    if (g_cfg.swapchain_boot && g_va.gfx.va_msaa_sw_jnz1 && g_va.gfx.va_msaa_sw_jnz2) {
        static const uint8_t k_msk_jnz6[6] = { 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
        static const uint8_t k_nop6[6]     = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
        sm5_hook_patch_masked(g_va.gfx.va_msaa_sw_jnz1, k_exp_jnz1, k_msk_jnz6, k_nop6, 6, "aa_msaa.sw_jnz1");
        sm5_hook_patch_masked(g_va.gfx.va_msaa_sw_jnz2, k_exp_jnz2, k_msk_jnz6, k_nop6, 6, "aa_msaa.sw_jnz2");
        if (req != 4 && g_va.gfx.va_msaa_sw_push4 && g_va.gfx.va_msaa_sw_mov4 && g_va.gfx.dat_msaa_type_slot) {
            uint8_t push_n[2] = { 0x6A, (uint8_t)req };
            uint8_t mov_n[7]  = { 0xC7, 0x45, 0x64, (uint8_t)req, 0x00, 0x00, 0x00 };
            uint32_t slot_n   = (uint32_t)req;
            sm5_hook_patch_masked(g_va.gfx.va_msaa_sw_push4, k_exp_push4, NULL, push_n, 2, "aa_msaa.sw_pushN");
            sm5_hook_patch_masked(g_va.gfx.va_msaa_sw_mov4,  k_exp_mov4,  NULL, mov_n,  7, "aa_msaa.sw_movN");
            sm5_hook_patch_masked(g_va.gfx.dat_msaa_type_slot, k_exp_slot2, NULL, (const uint8_t *)&slot_n, 4, "aa_msaa.sw_slot2");
        }
    }

    /* B) Patch 3 active hooks: LensFlare Z-trigger, EffectPasses Z-trigger, SetupRT MSAA guard */
    if (!sm5_hook_patch_rel_call(g_va.gfx.va_msaa_lensflare_call, (void *)stub_lensflare,
                                 g_va.gfx.fn_draw_lensflare, NULL, "aa_msaa.lensflare") ||
        !sm5_hook_patch_rel_call(g_va.gfx.va_msaa_effects_call, (void *)stub_effects,
                                 g_va.gfx.fn_draw_effect_passes, NULL, "aa_msaa.effects") ||
        !sm5_hook_patch_rel_call(g_va.gfx.va_msaa_setup_rt_call, (void *)stub_setup_rt,
                                 g_va.gfx.fn_apply_color_write, NULL, "aa_msaa.setup_rt")) {
        SM5_LOGE("aa_msaa", "Failed to patch one or more call sites");
        return 0;
    }

    /* C) Register with d3d_hub (lifecycle, shader cache eviction, state tracker) */
    {
        d3d_hub_lifecycle_t lc;
        memset(&lc, 0, sizeof(lc));
        lc.name                = "aa_msaa";
        lc.on_pre_reset        = msaa_hub_on_pre_reset;
        lc.on_rt_chain_release = msaa_hub_on_rt_release;
        d3d_hub_reg_lifecycle(&lc);
    }
    {
        d3d_hub_shader_sub_t sh;
        memset(&sh, 0, sizeof(sh));
        sh.name          = "aa_msaa";
        sh.want_slots    = D3D_SLOT_CREATE_VS | D3D_SLOT_CREATE_PS;
        sh.on_vs_created = msaa_hub_on_vs_created;
        sh.on_ps_created = msaa_hub_on_ps_created;
        d3d_hub_reg_shader(&sh);
    }
    d3d_hub_reg_tracker(&g_msaa_hub_tracker);

    /* D) Register MSAA backend with d3d_scene_pipe */
    {
        d3d_pipe_backend_t be;
        memset(&be, 0, sizeof(be));
        be.name         = "aa_msaa";
        be.should_run   = msaa_pipe_should_run;
        be.draw_view    = msaa_pipe_draw_view;
        be.stretch_rect = msaa_pipe_stretch_rect;
        d3d_scene_pipe_reg_msaa(&be);
    }

    g_msaa_active = 1;
    SM5_LOGI("aa_msaa", "ACTIVE (%dx MSAA, swapchain=%d, depth_replay=%d, depth_alpha=%d, atoc=%d, quality=%d)",
             g_cfg.req_samples, g_cfg.swapchain_boot, g_cfg.live_depth_replay,
             g_cfg.live_depth_alpha, g_cfg.live_atoc, g_cfg.req_quality);
    return 1;
}

void gfx_msaa_shutdown(int proc_term)
{
    if (!g_msaa_active)
        return;
    SM5_LOGI("aa_msaa", "stats: resolves=%u z_replays=%u mismatch_guards=%u resets=%u z_overflows=%u",
             g_cfg.stat_resolves, g_cfg.stat_z_replays, g_cfg.stat_mismatch_guards,
             g_cfg.stat_resets, g_cfg.stat_z_overflows);
    g_in_msaa_flag = 0u;
    if (!proc_term) {
        msaa_release_surfaces_c("shutdown");
        if (g_z_draws)  { VirtualFree(g_z_draws,  0, MEM_RELEASE); g_z_draws  = NULL; }
        if (g_z_chunks) { VirtualFree(g_z_chunks, 0, MEM_RELEASE); g_z_chunks = NULL; }
        if (g_z_floats) { VirtualFree(g_z_floats, 0, MEM_RELEASE); g_z_floats = NULL; }
        g_msaa_active = 0;
    }
}

int gfx_msaa_is_active(void)
{
    return g_msaa_active;
}
