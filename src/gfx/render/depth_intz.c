/* ============================================================================
 * depth_intz.c - INTZ Hardware Depth Buffer, Soft Particles, Lens Flare
 *                Occlusion & PS3/Custom Depth-of-Field Pipeline
 *
 * Key responsibilities:
 *   1. Registers FOURCC('I','N','T','Z') in KsgFormatToD3DFormat slot 19
 *      (0x70F374) and hooks RG_RenderTargetChain_CreateSurfaces_R117 to
 *      allocate a zero-copy readable INTZ depth texture in RT[5]/RT[6].
 *   2. Replaces broken LINKDATA #1569 EffectRT depth PS with a valid ps_2_0
 *      shader (oC0=0, oDepth=INTZ.r), fixing Hu Lao Gate Stage 0x01 white screen.
 *   3. Enables/disables soft-particle depth feathering and patches LensFlare2.fpo
 *      in-place for direct INTZ .r sun occlusion.
 *   4. Optional PS3-native & Custom multi-pass ping-pong Bokeh DOF pipeline:
 *      - Direct .r depth sampling (DepthDotVector={1,0,0,0}, Merge PS .r)
 *      - Bit-exact PS3 thin-lens LUT + Custom fine-grained optical LUT
 *      - 1..8 pass ping-pong bokeh engine with resolution normalization
 *      - Camera-cut aperture override & live tuning via d3d_scene_pipe_reg_pre_postfx
 *
 * XMM liveness audit (IDA read-only, SM5_clean_fix7.exe):
 *   All 8 active stub sites have 0 live XMM registers across the hook points.
 *   Inline asm calls into game functions declare xmm0..xmm7 clobbers.
 * ============================================================================ */
#include "depth_intz.h"
#include "d3d/d3d_scene_pipe.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"
#include <math.h>
#include <string.h>

#define FOURCC_INTZ      0x5A544E49u /* 'I','N','T','Z' */
#define DOF_STOCK_CUTOFF 0.035714287f /* 1/28 */

/* ---- Expected vanilla bytes (IDA Tier A verified on TW) ---- */
static const uint8_t k_exp_fmt_slot19[4] = { 0x00, 0x00, 0x00, 0x00 };
static const uint8_t k_exp_rt_create[5]  = { 0x33, 0xFF, 0x89, 0x7B, 0x14 };
static const uint8_t k_exp_sp_on[2]      = { 0x6A, 0x01 };
static const uint8_t k_exp_sp_off[3]     = { 0x8B, 0x51, 0x14 };
static const uint8_t k_exp_lf_off[2]     = { 0x74, 0x0D };
static const uint8_t k_exp_merge_ps[3]   = { 0x0F, 0x94, 0xC2 };
static const uint8_t k_exp_blur_step[6]  = { 0x8B, 0x8A, 0x3C, 0x01, 0x00, 0x00 };
static const uint8_t k_exp_camcut[6]     = { 0x3B, 0x86, 0xE4, 0x00, 0x00, 0x00 };
static const uint8_t k_exp_pt_filt1[5]   = { 0x66, 0x81, 0xE1, 0x11, 0xF0 };
static const uint8_t k_exp_pt_filt2[4]   = { 0x66, 0x83, 0xC9, 0x11 };

/* Fixed CEffectRenderTarget depth-copy PS (61 DWORDs, ps_2_0 with valid CTAB):
 *   o.color = 0; o.depth = tex2D(depth_sampler, uv).r;
 * Replaces broken LINKDATA entry 1569 (which wrote depth into oC0 causing
 * Hu Lao Gate Stage 0x01 white screen under additive ONE+ONE blend). */
static const uint32_t k_eff_rt_depth_ps[61] = {
    0xFFFF0200u, 0x0021FFFEu, 0x42415443u, 0x0000001Cu, 0x00000057u, 0xFFFF0200u, 0x00000001u, 0x0000001Cu,
    0x00000100u, 0x00000050u, 0x00000030u, 0x00000003u, 0x00020001u, 0x00000040u, 0x00000000u, 0x74706564u,
    0x61735F68u, 0x656C706Du, 0xABAB0072u, 0x000C0004u, 0x00010001u, 0x00000001u, 0x00000000u, 0x325F7370u,
    0x4D00305Fu, 0x6F726369u, 0x74666F73u, 0x29522820u, 0x534C4820u, 0x6853204Cu, 0x72656461u, 0x6D6F4320u,
    0x656C6970u, 0x30312072u, 0xAB00312Eu, 0x05000051u, 0xA00F0000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x0200001Fu, 0x80000000u, 0xB0030000u, 0x0200001Fu, 0x90000000u, 0xA00F0800u, 0x03000042u,
    0x800F0000u, 0xB0E40000u, 0xA0E40800u, 0x02000001u, 0x800F0001u, 0xA0000000u, 0x02000001u, 0x800F0800u,
    0x80E40001u, 0x02000001u, 0x900F0800u, 0x80000000u, 0x0000FFFFu
};

/* ---- Native Game Function Typedefs ---- */
typedef void *(__thiscall *pfn_create_tex_t)(void *dev, int w, int h, int count, int format_slot, int flags);
typedef int (__thiscall *pfn_lock_tex_t)(void *tex, void **out_bits, int level, int flags_idx);
typedef long (__stdcall *pfn_d3d_unlock_t)(void *d3d_tex, unsigned int level);
typedef unsigned char (__thiscall *pfn_pass_makeblur_t)(void *dof_base, void *p_device);

/* ---- Configuration Parameters ---- */
typedef struct depth_cfg_s {
    /* Decoupled feature toggles */
    int   soft_particles;      /* 1=ON (default), 0=OFF */
    int   lens_flare_occ;      /* 1=ON (default), 0=OFF */
    int   dof_mode;            /* 0=OFF (default), 1=PS3 Auto, 2=Always-On (1P) */

    /* PS3 DOF settings (when custom_enable == 0) */
    float ps3_aperture;        /* default 3.0 */
    int   ps3_res_scale;       /* default 1 */
    float ps3_blur_scale;      /* default 1.0 */
    int   ps3_blur_passes;     /* 1..2, default 2 */
    float ps3_cutoff;          /* default 0.035714287 */

    /* Custom Optical DOF settings (when custom_enable == 1) */
    int   custom_enable;       /* default 0 */
    float f_number;            /* 0.25..64, default 2.8 (aperture = 8.4 / f_number) */
    float focus_width;         /* 0..10, default 0.35 */
    float focus_bias;          /* -5000..50000, default 0.0 */
    float focus_dist_override; /* 0=auto, >0=locked world dist */
    float near_blur;           /* 0..8, default 0.5 */
    float far_blur;            /* 0..8, default 1.0 */
    float falloff_curve;       /* 0.1..6, default 1.4 */
    float bokeh_size;          /* 0.05..10, default 1.2 */
    float blur_smoothness;     /* 0..1, default 0.65 */
    float step_scale;          /* 0.05..6, default 1.0 */
    int   blur_passes;         /* 1..8, default 3 */
    float downscale_step;      /* 0.25..4, default 1.0 */
    float custom_cutoff;       /* 0..0.5, default 0.02 */
    int   custom_res_norm;     /* default 1 */
    int   point_filter;        /* default 0 */
} depth_cfg_t;

static depth_cfg_t g_cfg;

/* ---- Runtime State ---- */
static int   g_depth_active       = 0;
static int   g_dof_installed      = 0;
static int   g_intz_consumers     = 0;
static gfx_depth_render_dim_cb_t g_render_dim_cb = NULL;

static float g_eff_cutoff     __attribute__((used)) = DOF_STOCK_CUTOFF;
static float g_cur_step_mul   = 1.0f;
static int   g_prev_dof_mode  = 0;
static int   g_camcut_prev    = 0;
static float g_last_ps3_ap    = -1.0f;

/* Runtime VAs cached for naked asm stubs (zero hardcoded VAs) */
static uintptr_t g_va_rt_fallback    __attribute__((used)) = 0u;
static uintptr_t g_va_rt_done        __attribute__((used)) = 0u;
static uintptr_t g_va_ps_ctor        __attribute__((used)) = 0u;
static uintptr_t g_va_set_params     __attribute__((used)) = 0u;
static uintptr_t g_va_blur_step_ret  __attribute__((used)) = 0u;
static uintptr_t g_va_camcut_ret     __attribute__((used)) = 0u;

/* Diagnostics */
static int      g_intz_logged     = 0;
static int      g_lf2_logged      = 0;
static int      g_eff_ps_logged   = 0;
static uint32_t g_stat_intz_ok    = 0u;
static uint32_t g_stat_intz_fail  = 0u;
static uint32_t g_stat_lut_builds = 0u;

static inline float clampf_d(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline int clampi_d(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float custom_aperture(void)
{
    float fn = clampf_d(g_cfg.f_number, 0.25f, 64.0f);
    return 8.4f / fn;
}

static void update_eff_cutoff(void)
{
    float c = g_cfg.custom_enable
                  ? clampf_d(g_cfg.custom_cutoff, 0.0f, 0.5f)
                  : clampf_d(g_cfg.ps3_cutoff, 0.0f, 0.5f);
    g_eff_cutoff = c;
}

static void on_cutoff_changed(const sm5_param_t *p)
{
    (void)p;
    update_eff_cutoff();
}

static const char *const k_dof_mode_names[] = { "off", "ps3_auto", "always_on" };

static const char *const k_ps3_blur_names[] = { "1 Pass", "2 Passes" };
static const int         k_ps3_blur_vals[]  = { 1, 2 };

static const sm5_param_t k_depth_params[] = {
    { "Depth", "SoftParticles",      "SM5GFX_SOFTPARTICLE",      "Soft Particles",
      "Depth-feathered soft particles using INTZ hardware depth",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.soft_particles, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Depth", "LensFlareOcclusion", "SM5GFX_LENSFLARE",         "Sun Lens Flare Occlusion",
      "Hardware INTZ depth occlusion for sun lens flare",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.lens_flare_occ, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Depth", "DofMode",            "SM5GFX_DOF",               "Depth of Field Mode",
      "0=off, 1=PS3 auto (cutscenes/events), 2=always-on (1P)",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_EXPERIMENTAL, &g_cfg.dof_mode, 0,
      0.0, 0.0, 2.0, 1.0, NULL, k_dof_mode_names, 3, NULL, NULL, NULL },

    /* PS3 DOF parameters */
    { "Depth", "DofPs3Aperture",     "SM5GFX_DOF_APERTURE",      "PS3 DOF Aperture",
      "PS3 thin-lens aperture in always-on mode (default 3.0)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.ps3_aperture, 0,
      3.0, 0.1, 20.0, 0.1, NULL, NULL, 0, "Depth.DofMode", NULL, NULL },
    { "Depth", "DofPs3ResScale",     "SM5GFX_DOF_RES_SCALE",     "PS3 DOF Resolution Scale",
      "Normalize PS3 DOF blur radius relative to 720p",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.ps3_res_scale, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Depth.DofMode", NULL, NULL },
    { "Depth", "DofPs3BlurScale",    "SM5GFX_DOF_BLUR_SCALE",    "PS3 DOF Blur Scale",
      "PS3 blur kernel radius multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.ps3_blur_scale, 0,
      1.0, 0.25, 4.0, 0.05, NULL, NULL, 0, "Depth.DofMode", NULL, NULL },
    { "Depth", "DofPs3BlurPasses",   "SM5GFX_DOF_BLUR_PASSES",   "PS3 DOF Blur Passes",
      "Number of PS3 blur passes (1 or 2)",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.ps3_blur_passes, 0,
      2.0, 1.0, 2.0, 1.0, NULL, k_ps3_blur_names, 2, "Depth.DofMode", NULL, NULL, k_ps3_blur_vals },
    { "Depth", "DofPs3Cutoff",       "SM5GFX_DOF_CUTOFF",        "PS3 DOF Cutoff",
      "CoC cutoff threshold for PS3 DOF",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.ps3_cutoff, 0,
      0.035714287, 0.0, 0.5, 0.005, NULL, NULL, 0, "Depth.DofMode", NULL, on_cutoff_changed },

    /* Custom Optical Bokeh DOF parameters */
    { "Depth", "DofCustom",          "SM5GFX_DOF_CUSTOM",        "Custom Optical DOF",
      "Enable fine-grained optical lens & multi-pass bokeh engine",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_EXPERIMENTAL, &g_cfg.custom_enable, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Depth.DofMode", NULL, on_cutoff_changed },
    { "Depth", "DofFNumber",         "SM5GFX_DOF_FNUMBER",       "Custom DOF F-Number",
      "Lens f-stop (lower = shallower depth of field, default 2.8)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg.f_number, 0,
      2.8, 0.25, 64.0, 0.1, NULL, NULL, 0, "Depth.DofCustom", NULL, NULL },
    { "Depth", "DofFocusWidth",      "SM5GFX_DOF_FOCUS_WIDTH",   "Custom DOF Focus Width",
      "In-focus sharp zone relative half-width",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg.focus_width, 0,
      0.35, 0.0, 10.0, 0.05, NULL, NULL, 0, "Depth.DofCustom", NULL, NULL },
    { "Depth", "DofFocusBias",       "SM5GFX_DOF_FOCUS_BIAS",    "Custom DOF Focus Bias",
      "Offset added to auto-focus distance (world units)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.focus_bias, 0,
      0.0, -5000.0, 50000.0, 50.0, NULL, NULL, 0, "Depth.DofCustom", NULL, NULL },
    { "Depth", "DofFocusDist",       "SM5GFX_DOF_FOCUS_DIST",    "Custom DOF Locked Distance",
      "0=auto-focus on camera target, >0=fixed focus distance",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.focus_dist_override, 0,
      0.0, 0.0, 150000.0, 50.0, NULL, NULL, 0, "Depth.DofCustom", NULL, NULL },
    { "Depth", "DofNearBlur",        "SM5GFX_DOF_NEAR_BLUR",     "Custom DOF Near Blur",
      "Foreground blur strength multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg.near_blur, 0,
      0.5, 0.0, 8.0, 0.05, NULL, NULL, 0, "Depth.DofCustom", NULL, NULL },
    { "Depth", "DofFarBlur",         "SM5GFX_DOF_FAR_BLUR",      "Custom DOF Far Blur",
      "Background blur strength multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg.far_blur, 0,
      1.0, 0.0, 8.0, 0.05, NULL, NULL, 0, "Depth.DofCustom", NULL, NULL },
    { "Depth", "DofFalloffCurve",    "SM5GFX_DOF_FALLOFF",       "Custom DOF Falloff Gamma",
      "CoC transition curve exponent (default 1.4)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.falloff_curve, 0,
      1.4, 0.1, 6.0, 0.05, NULL, NULL, 0, "Depth.DofCustom", NULL, NULL },
    { "Depth", "DofBokehSize",       "SM5GFX_DOF_BOKEH_SIZE",    "Custom DOF Bokeh Size",
      "Overall bokeh disc radius multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg.bokeh_size, 0,
      1.2, 0.05, 10.0, 0.05, NULL, NULL, 0, "Depth.DofCustom", NULL, NULL },
    { "Depth", "DofBlurSmoothness",  "SM5GFX_DOF_SMOOTHNESS",    "Custom DOF Blur Smoothness",
      "Multi-pass step progression (0=uniform, 1=progressive Gaussian)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.blur_smoothness, 0,
      0.65, 0.0, 1.0, 0.05, NULL, NULL, 0, "Depth.DofCustom", NULL, NULL },
    { "Depth", "DofStepScale",       "SM5GFX_DOF_STEP",          "Custom DOF Step Scale",
      "Additional blur tap stride multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.step_scale, 0,
      1.0, 0.05, 6.0, 0.05, NULL, NULL, 0, "Depth.DofCustom", NULL, NULL },
    { "Depth", "DofBlurPasses",      "SM5GFX_DOF_PASSES",        "Custom DOF Blur Passes",
      "Ping-pong bokeh pass count (1..8, default 3)",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg.blur_passes, 0,
      3.0, 1.0, 8.0, 1.0, NULL, NULL, 0, "Depth.DofCustom", NULL, NULL },
    { "Depth", "DofDownscaleStep",   "SM5GFX_DOF_DOWNSCALE_STEP","Custom DOF Downscale Step",
      "16-tap downscale kernel stride multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.downscale_step, 0,
      1.0, 0.25, 4.0, 0.05, NULL, NULL, 0, "Depth.DofCustom", NULL, NULL },
    { "Depth", "DofCustomCutoff",    "SM5GFX_DOF_CUSTOM_CUTOFF", "Custom DOF Cutoff",
      "CoC cutoff threshold for custom bokeh engine",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.custom_cutoff, 0,
      0.02, 0.0, 0.5, 0.005, NULL, NULL, 0, "Depth.DofCustom", NULL, on_cutoff_changed },
    { "Depth", "DofCustomResNorm",   "SM5GFX_DOF_CUSTOM_RES_NORM","Custom DOF Resolution Norm",
      "Normalize custom bokeh radius relative to 720p",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.custom_res_norm, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Depth.DofCustom", NULL, NULL },
    { "Depth", "DofPointFilter",     "SM5GFX_DOF_POINT_FILTER",  "DOF Depth Point Filter",
      "Force point sampling on DOF depth lookup",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_ADVANCED, &g_cfg.point_filter, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Depth.DofMode", NULL, NULL },
};

void gfx_depth_register_params(void)
{
    sm5_param_register_list(k_depth_params, SM5_ARRAY_LEN(k_depth_params));
}

void gfx_depth_request_intz(const char *consumer)
{
    g_intz_consumers++;
    SM5_LOGI("depth_intz", "INTZ requested by consumer '%s' (total=%d)",
             consumer ? consumer : "unknown", g_intz_consumers);
}

void gfx_depth_set_render_dim_cb(gfx_depth_render_dim_cb_t cb)
{
    g_render_dim_cb = cb;
}

static int depth_is_needed(void)
{
    return (g_cfg.soft_particles != 0) ||
           (g_cfg.lens_flare_occ != 0) ||
           (g_cfg.dof_mode > 0) ||
           (g_cfg.custom_enable != 0) ||
           (g_intz_consumers > 0);
}

/* ---- C Runtime Callbacks ---- */

/* 0x4233C6: Create zero-copy hardware INTZ depth texture in RT[5]/RT[6] */
static void *__attribute__((used, cdecl, force_align_arg_pointer))
depth_create_intz_c(void **rt_chain, int height_mode)
{
    void *dev;
    void *rt0;
    int w, h;
    uint32_t cust_w = 0u, cust_h = 0u;
    void *p_tex;
    void *p_surf;
    pfn_create_tex_t fn_create;

    if (!sm5_is_valid_ptr(rt_chain) || !g_va.d3d.dat_dx9dev_ptr || !g_va.d3d.fn_create_wrapped_tex) {
        g_stat_intz_fail++;
        return NULL;
    }

    dev = *(void * const *)g_va.d3d.dat_dx9dev_ptr;
    rt0 = rt_chain[0];
    if (!sm5_is_valid_ptr(dev) || !sm5_is_valid_ptr(rt0)) {
        g_stat_intz_fail++;
        return NULL;
    }

    w = (int)*(const uint16_t *)((const uint8_t *)rt0 + 0x20u);
    h = (int)*(const uint16_t *)((const uint8_t *)rt0 + 0x22u);
    if (g_render_dim_cb && g_render_dim_cb(&cust_w, &cust_h) && cust_w >= 64u && cust_h >= 64u) {
        w = (int)cust_w;
        h = (int)cust_h;
    }
    if (w <= 0 || h <= 0) {
        g_stat_intz_fail++;
        return NULL;
    }

    fn_create = (pfn_create_tex_t)g_va.d3d.fn_create_wrapped_tex;
    p_tex = fn_create(dev, w, h, 1, 19, 0);
    if (!sm5_is_valid_ptr(p_tex)) {
        g_stat_intz_fail++;
        SM5_LOGW("depth_intz", "INTZ CreateWrappedTexture(%dx%d, mode=%d) failed -> D24S8 fallback",
                 w, h, height_mode);
        return NULL;
    }

    p_surf = *(void * const *)((const uint8_t *)p_tex + 0x30u);
    if (!sm5_is_valid_ptr(p_surf)) {
        g_stat_intz_fail++;
        SM5_LOGW("depth_intz", "INTZ p_tex=%p has NULL level-0 surface -> D24S8 fallback", p_tex);
        return NULL;
    }

    rt_chain[5] = p_tex;
    rt_chain[6] = p_surf;
    g_stat_intz_ok++;

    if (!g_intz_logged) {
        g_intz_logged = 1;
        SM5_LOGI("depth_intz", "INTZ depth active %dx%d (mode=%d) RT[5]=%p RT[6]=%p rawTex=%p rawSurf=%p",
                 w, h, height_mode, p_tex, p_surf,
                 *(void * const *)((const uint8_t *)p_tex + 8u),
                 *(void * const *)((const uint8_t *)p_surf + 8u));
    }
    return p_surf;
}

/* 0x5483B1: Patch LensFlare2.fpo (ps_3_0) in-place for direct INTZ .r depth occlusion */
static void __attribute__((used, cdecl, force_align_arg_pointer))
depth_patch_lensflare2_c(void *p_shader_buf)
{
    uint32_t *w = (uint32_t *)p_shader_buf;
    if (!sm5_is_valid_ptr(w))
        return;

    /* Verify exact LensFlare2.fpo (ps_3_0, 0x320 bytes) tokens before patching:
     *   +0x000: 0xFFFF0300 (ps_3_0)
     *   +0x198: def c5, 1.5258789e-5, 0.0038909912, 0.99609375, 0.0
     *   +0x278: dp3 r1.w, r3.yzww, c5 */
    if (w[0] == 0xFFFF0300u &&
        w[0x198 / 4] == 0x05000051u &&
        w[0x19C / 4] == 0xA00F0005u &&
        w[0x1A0 / 4] == 0x37800000u &&
        w[0x1A4 / 4] == 0x3B7F0000u &&
        w[0x1A8 / 4] == 0x3F7F0000u &&
        w[0x1AC / 4] == 0x00000000u &&
        w[0x278 / 4] == 0x03000008u &&
        w[0x27C / 4] == 0x80080001u &&
        w[0x280 / 4] == 0x80F90003u &&
        w[0x284 / 4] == 0xA0E40005u) {
        w[0x1A0 / 4] = 0x3F800000u;
        w[0x1A4 / 4] = 0x00000000u;
        w[0x1A8 / 4] = 0x00000000u;
        w[0x1AC / 4] = 0x00000000u;
        w[0x280 / 4] = 0x80000003u;
        if (!g_lf2_logged) {
            g_lf2_logged = 1;
            SM5_LOGI("depth_intz", "LensFlare2.fpo patched (Z24 dp3 -> direct INTZ .r occlusion)");
        }
    } else if (!g_lf2_logged) {
        g_lf2_logged = 1;
        SM5_LOGW("depth_intz", "LensFlare2.fpo signature mismatch (w0=%08X w198=%08X w278=%08X)",
                 w[0], w[0x198 / 4], w[0x278 / 4]);
    }
}

/* 0x589008: Replace broken LINKDATA #1569 EffectRT depth-copy PS */
static const void *__attribute__((used, cdecl, force_align_arg_pointer))
depth_select_eff_rt_ps_c(const void *p_shader_buf)
{
    const uint32_t *w = (const uint32_t *)p_shader_buf;
    if (!sm5_is_valid_ptr(w))
        return p_shader_buf;

    /* Verify stock LINKDATA entry 1569 (204B ps_2_0: texld r0,t0,s0; mov oC0,r0; end) */
    if (w[0] == 0xFFFF0200u &&
        w[43] == 0x03000042u &&
        w[47] == 0x02000001u &&
        w[48] == 0x800F0800u &&
        w[49] == 0x80E40000u &&
        w[50] == 0x0000FFFFu) {
        if (!g_eff_ps_logged) {
            g_eff_ps_logged = 1;
            SM5_LOGI("depth_intz", "EffectRT depth PS (entry 1569) replaced (oC0=0 + oDepth=INTZ.r)");
        }
        return (const void *)k_eff_rt_depth_ps;
    }

    if (!g_eff_ps_logged) {
        g_eff_ps_logged = 1;
        SM5_LOGW("depth_intz", "EffectRT depth PS signature mismatch (w0=%08X w47=%08X w48=%08X)",
                 w[0], w[47], w[48]);
    }
    return p_shader_buf;
}

/* Frame-boundary DOF sync registered on d3d_scene_pipe_reg_pre_postfx() */
static void depth_on_pre_postfx(void *p_cmd_line, int n_view_index)
{
    int mode;
    uint8_t *p_enable;
    float *p_near, *p_far, *p_ap;

    if (!g_dof_installed || !sm5_is_valid_ptr(p_cmd_line) || n_view_index < 0 || n_view_index > 1)
        return;

    update_eff_cutoff();

    mode = clampi_d(g_cfg.dof_mode, 0, 2);
    p_enable = (uint8_t *)p_cmd_line + (size_t)n_view_index * 72u + 0x64u;
    p_near   = (float *)((uint8_t *)p_cmd_line + (size_t)n_view_index * 12u + 0x34u);
    p_far    = (float *)((uint8_t *)p_cmd_line + (size_t)n_view_index * 12u + 0x38u);
    p_ap     = (float *)((uint8_t *)p_cmd_line + (size_t)n_view_index * 12u + 0x3Cu);

    if (mode == 0) {
        *p_enable = 0u;
    } else if (mode == 1) {
        if (g_prev_dof_mode == 2 && n_view_index == 0)
            *p_enable = 0u;
    } else {
        /* Mode 2: Always-on battle DOF (1P only; DOFBase mip_array has count=1) */
        if (n_view_index == 0) {
            const uint8_t *rt = g_va.fps.dat_stage_rt_ptr
                                    ? *(const uint8_t * const *)g_va.fps.dat_stage_rt_ptr
                                    : NULL;
            void **rt_chain = g_va.gfx.dat_rt_chain_ptr
                                  ? *(void ***)(g_va.gfx.dat_rt_chain_ptr)
                                  : NULL;
            int is_2p    = (sm5_is_valid_ptr(rt) && ((*rt) & 1u) != 0u);
            int has_intz = (sm5_is_valid_ptr(rt_chain) && sm5_is_valid_ptr(rt_chain[5]));

            if (!is_2p && has_intz) {
                float target_ap;
                *p_enable = 1u;
                if (*p_near <= 0.0f)
                    *p_near = 64.0f;
                if (*p_far <= *p_near + 1.0f)
                    *p_far = 150000.0f;

                if (g_cfg.custom_enable) {
                    target_ap = custom_aperture();
                    *p_ap = target_ap;
                } else {
                    target_ap = clampf_d(g_cfg.ps3_aperture, 0.1f, 20.0f);
                    if (g_last_ps3_ap >= 0.0f && target_ap != g_last_ps3_ap)
                        *p_ap = target_ap;
                    else if (*p_ap < target_ap)
                        *p_ap = target_ap;
                    g_last_ps3_ap = target_ap;
                }
            } else {
                *p_enable = 0u;
            }
        }
    }

    if (n_view_index == 0)
        g_prev_dof_mode = mode;
}

/* 0x67FEB3: Build 256x1 CoC LUT (PS3 bit-exact or Custom optical thin-lens) */
static int __attribute__((used, cdecl, force_align_arg_pointer))
dof_build_lut_c(void *dof_base, const void *p_view_params, int n_view_index)
{
    uint32_t dof_mode_type;
    int tex_idx;
    void **mip_array;
    void *lut_tex;
    void *bits = NULL;
    pfn_lock_tex_t fn_lock;

    if (!sm5_is_valid_ptr(dof_base) || !sm5_is_valid_ptr(p_view_params) || !g_va.gfx.fn_tex_lock_rect)
        return 0;

    dof_mode_type = *(const uint32_t *)((const uint8_t *)dof_base + 0x34u);
    if (dof_mode_type >= 2u)
        return 1;

    tex_idx = 1 - *(int *)((uint8_t *)dof_base + 0x5Cu);
    *(int *)((uint8_t *)dof_base + 0x5Cu) = tex_idx;

    mip_array = *(void ***)(void *)((uint8_t *)dof_base + 0x60u);
    if (!sm5_is_valid_ptr(mip_array))
        return 0;
    lut_tex = mip_array[4 * n_view_index + tex_idx];
    if (!sm5_is_valid_ptr(lut_tex))
        return 0;

    fn_lock = (pfn_lock_tex_t)g_va.gfx.fn_tex_lock_rect;
    fn_lock(lut_tex, &bits, 0, 1);

    if (sm5_is_valid_ptr(bits)) {
        const float *vp = (const float *)p_view_params;
        double dx = (double)vp[4] - (double)vp[0];
        double dy = (double)vp[5] - (double)vp[1];
        double dz = (double)vp[6] - (double)vp[2];
        double d_focus = sqrt(dx * dx + dy * dy + dz * dz);
        double z_near  = (double)*(const float *)((const uint8_t *)p_view_params + 0x130u);
        double z_far   = (double)*(const float *)((const uint8_t *)p_view_params + 0x134u);
        double fov     = (double)*(const float *)((const uint8_t *)p_view_params + 0x138u);
        double raw_ap  = (double)*(const float *)((const uint8_t *)p_view_params + 0x14Cu);
        void *p_scene  = *(void * const *)((const uint8_t *)dof_base + 0x3Cu);
        int rt_h       = sm5_is_valid_ptr(p_scene)
                             ? (int)*(const uint16_t *)((const uint8_t *)p_scene + 0x22u)
                             : 720;
        double tan_half;
        uint32_t *out  = (uint32_t *)bits;
        int i;

        if (rt_h <= 0)                  rt_h = 720;
        if (!(d_focus >= 1.0))          d_focus = 1.0;
        if (!(z_near >= 0.1))           z_near = 64.0;
        if (!(z_far > z_near + 1.0))    z_far = 150000.0;
        if (!(fov >= 0.05) || fov > 3.0) fov = 0.78539816;
        tan_half = tan(fov * 0.5);
        if (!(tan_half >= 1e-4))        tan_half = 1e-4;

        if (!g_cfg.custom_enable) {
            /* Original PS3 thin-lens LUT formula */
            const double eps    = 9.999999747378752e-6;
            const double inv255 = 1.0 / 255.0;
            double H  = g_cfg.ps3_res_scale ? 720.0 : (double)rt_h;
            double ap = (raw_ap >= 0.0) ? raw_ap : 0.0;
            double k  = (ap / (2.0 * tan_half)) / d_focus;

            for (i = 0; i < 256; ++i) {
                double t      = (double)i * inv255;
                double denom  = z_far - (z_far - z_near) * t + eps;
                double z_view = (z_near * z_far) / denom + eps;
                double coc    = fabs(1.0 - d_focus / z_view) * k * H;
                int v = (int)(256.0 / (coc + eps));
                if (v > 255) v = 255;
                if (v < 0)   v = 0;
                out[i] = 0xFF000000u | ((uint32_t)v << 16) | ((uint32_t)v << 8) | (uint32_t)v;
            }
        } else {
            /* Custom fine-grained optical DOF LUT */
            const double eps    = 1e-6;
            const double inv255 = 1.0 / 255.0;
            double base_ap = (double)custom_aperture();
            double ap      = base_ap;
            double width   = (double)clampf_d(g_cfg.focus_width, 0.0f, 10.0f);
            double bias    = (double)clampf_d(g_cfg.focus_bias, -5000.0f, 50000.0f);
            double lock_d  = (double)clampf_d(g_cfg.focus_dist_override, 0.0f, 150000.0f);
            double near_m  = (double)clampf_d(g_cfg.near_blur, 0.0f, 8.0f);
            double far_m   = (double)clampf_d(g_cfg.far_blur, 0.0f, 8.0f);
            double gamma   = (double)clampf_d(g_cfg.falloff_curve, 0.1f, 6.0f);
            double H       = g_cfg.custom_res_norm ? 720.0 : (double)rt_h;
            double z_center, z_in_near, z_in_far, k;

            if (g_cfg.dof_mode == 1) {
                double fade = raw_ap / 3.0;
                if (!(fade >= 0.0)) fade = 0.0;
                if (fade > 2.5)     fade = 2.5;
                ap = base_ap * fade;
            }

            z_center = (lock_d > 0.0) ? lock_d : (d_focus + bias);
            if (z_center < z_near * 1.05)
                z_center = z_near * 1.05;

            z_in_near = z_center / (1.0 + width);
            z_in_far  = z_center * (1.0 + width);
            k = (ap / (2.0 * tan_half * z_center)) * H;

            for (i = 0; i < 256; ++i) {
                double t      = (double)i * inv255;
                double denom  = z_far - (z_far - z_near) * t + eps;
                double z_view = (z_near * z_far) / denom;
                double delta  = 0.0;
                double sharpness;
                int v;

                if (z_view > z_in_far) {
                    delta = (1.0 - z_in_far / z_view) * far_m;
                } else if (z_view < z_in_near) {
                    delta = (z_in_near / (z_view + eps) - 1.0) * near_m;
                }

                if (delta <= 0.0 || k <= 0.0) {
                    sharpness = 1.0;
                } else {
                    double coc = delta * k;
                    sharpness = 1.0 / (1.0 + pow(coc, gamma));
                }

                v = (int)(sharpness * 255.0 + 0.5);
                if (v > 255) v = 255;
                if (v < 0)   v = 0;
                out[i] = 0xFF000000u | ((uint32_t)v << 16) | ((uint32_t)v << 8) | (uint32_t)v;
            }
        }
        g_stat_lut_builds++;
    }

    /* UnlockRect(0) via raw IDirect3DTexture9 vtable[20] */
    {
        void *d3d_tex = *(void * const *)((const uint8_t *)lut_tex + 8u);
        if (sm5_is_valid_ptr(d3d_tex)) {
            void **vtbl = *(void ***)d3d_tex;
            if (sm5_is_valid_ptr(vtbl))
                ((pfn_d3d_unlock_t)vtbl[20])(d3d_tex, 0u);
        }
    }
    return 1;
}

static void __attribute__((used, cdecl, force_align_arg_pointer))
dof_scale_downscale_step_c(void *p_vs_16point)
{
    if (!sm5_is_valid_ptr(p_vs_16point) || !g_cfg.custom_enable)
        return;
    {
        float mul = clampf_d(g_cfg.downscale_step, 0.25f, 4.0f);
        if (mul != 1.0f) {
            float *a_texel = (float *)((uint8_t *)p_vs_16point + 0x28u);
            a_texel[0] *= mul;
            a_texel[1] *= mul;
        }
    }
}

static void __attribute__((used, cdecl, force_align_arg_pointer))
dof_scale_blur_step_c(float *a_texel, void *dof_base)
{
    (void)dof_base;
    if (!sm5_is_valid_ptr(a_texel))
        return;
    a_texel[0] *= g_cur_step_mul;
    a_texel[1] *= g_cur_step_mul;
}

static int __attribute__((used, cdecl, force_align_arg_pointer))
dof_run_blur_passes_c(void *dof_base, void *p_device)
{
    pfn_pass_makeblur_t fn_blur = (pfn_pass_makeblur_t)g_va.gfx.fn_dof_pass_make_blur;
    void *p_scene;
    void **p_rt0_slot;
    void **p_rt1_slot;
    int h = 720;
    unsigned char ok;

    if (!sm5_is_valid_ptr(dof_base) || !fn_blur)
        return 0;

    update_eff_cutoff();

    p_scene = *(void * const *)((const uint8_t *)dof_base + 0x3Cu);
    if (sm5_is_valid_ptr(p_scene)) {
        h = (int)*(const uint16_t *)((const uint8_t *)p_scene + 0x22u);
        if (h <= 0)
            h = 720;
    }

    p_rt0_slot = (void **)((uint8_t *)dof_base + 0x44u);
    p_rt1_slot = (void **)((uint8_t *)dof_base + 0x48u);

    if (!g_cfg.custom_enable) {
        float eff_scale = clampf_d(g_cfg.ps3_blur_scale, 0.25f, 4.0f);
        int ps3_passes  = clampi_d(g_cfg.ps3_blur_passes, 1, 2);

        if (g_cfg.ps3_res_scale)
            eff_scale *= ((float)h / 720.0f);
        eff_scale = clampf_d(eff_scale, 0.25f, 8.0f);

        if (ps3_passes >= 2 && eff_scale > 1.5f &&
            sm5_is_valid_ptr(*p_rt0_slot) && sm5_is_valid_ptr(*p_rt1_slot)) {
            uint16_t *f0 = (uint16_t *)((uint8_t *)(*p_rt0_slot) + 0x12u);
            uint16_t *f1 = (uint16_t *)((uint8_t *)(*p_rt1_slot) + 0x12u);
            void *tmp;

            *f0 = (uint16_t)((*f0 & 0xF000u) | 0x0011u);
            *f1 = (uint16_t)((*f1 & 0xF000u) | 0x0011u);

            g_cur_step_mul = eff_scale * 0.40f;
            ok = fn_blur(dof_base, p_device);
            if (!ok) {
                g_cur_step_mul = 1.0f;
                return 0;
            }

            tmp         = *p_rt0_slot;
            *p_rt0_slot = *p_rt1_slot;
            *p_rt1_slot = tmp;

            g_cur_step_mul = eff_scale * 0.75f;
            ok = fn_blur(dof_base, p_device);
            g_cur_step_mul = 1.0f;
            return (int)ok;
        }

        g_cur_step_mul = eff_scale;
        ok = fn_blur(dof_base, p_device);
        g_cur_step_mul = 1.0f;
        return (int)ok;
    }

    /* Custom multi-pass ping-pong bokeh engine (1..8 passes) */
    {
        float bokeh_sz = clampf_d(g_cfg.bokeh_size, 0.05f, 10.0f);
        float step_mul = clampf_d(g_cfg.step_scale, 0.05f, 6.0f);
        float smooth   = clampf_d(g_cfg.blur_smoothness, 0.0f, 1.0f);
        int   passes   = clampi_d(g_cfg.blur_passes, 1, 8);
        float res_fac  = g_cfg.custom_res_norm ? ((float)h / 720.0f) : 1.0f;
        float total_r  = clampf_d(bokeh_sz * step_mul * res_fac, 0.05f, 16.0f);
        float steps[8];
        int k;

        if (!sm5_is_valid_ptr(*p_rt0_slot) || !sm5_is_valid_ptr(*p_rt1_slot))
            passes = 1;

        if (passes == 1) {
            steps[0] = clampf_d(total_r, 0.05f, 12.0f);
        } else {
            float w_raw[8];
            float sum_sq = 0.0f;
            float min_ratio = 1.0f - 0.75f * smooth;
            float inv_norm;

            for (k = 0; k < passes; ++k) {
                float t = (float)k / (float)(passes - 1);
                float curve = (smooth > 0.001f) ? (float)pow((double)t, 1.0 + 0.5 * (double)smooth) : t;
                w_raw[k] = min_ratio + (1.0f - min_ratio) * curve;
                sum_sq += w_raw[k] * w_raw[k];
            }
            inv_norm = (sum_sq > 1e-6f) ? (1.0f / (float)sqrt((double)sum_sq)) : 1.0f;
            for (k = 0; k < passes; ++k)
                steps[k] = clampf_d(w_raw[k] * inv_norm * total_r, 0.05f, 12.0f);
        }

        if (passes >= 2) {
            uint16_t *f0 = (uint16_t *)((uint8_t *)(*p_rt0_slot) + 0x12u);
            uint16_t *f1 = (uint16_t *)((uint8_t *)(*p_rt1_slot) + 0x12u);
            *f0 = (uint16_t)((*f0 & 0xF000u) | 0x0011u);
            *f1 = (uint16_t)((*f1 & 0xF000u) | 0x0011u);
        }

        ok = 1;
        for (k = 0; k < passes; ++k) {
            g_cur_step_mul = steps[k];
            ok = fn_blur(dof_base, p_device);
            if (!ok) {
                g_cur_step_mul = 1.0f;
                return 0;
            }
            if (k + 1 < passes) {
                void *tmp   = *p_rt0_slot;
                *p_rt0_slot = *p_rt1_slot;
                *p_rt1_slot = tmp;
            }
        }
        g_cur_step_mul = 1.0f;
        return (int)ok;
    }
}

static int __attribute__((used, cdecl, force_align_arg_pointer))
dof_camcut_override_c(int n_mode, float *params, void *p_camcut)
{
    int dof_mode = clampi_d(g_cfg.dof_mode, 0, 2);

    if (dof_mode == 2) {
        float ap = g_cfg.custom_enable
                       ? custom_aperture()
                       : clampf_d(g_cfg.ps3_aperture, 0.1f, 20.0f);
        if (sm5_is_valid_ptr(params)) {
            if (g_cfg.custom_enable) {
                params[0] = ap;
                params[1] = ap;
                params[2] = ap;
            } else {
                params[0] = ap;
                if (params[1] < ap) params[1] = ap;
                if (params[2] < ap) params[2] = ap;
            }
        }
        if (sm5_is_valid_ptr(p_camcut) && n_mode >= 0 && n_mode <= 2 && sm5_is_valid_ptr(params)) {
            int   *p_prev_mode = (int   *)((uint8_t *)p_camcut + 0xE4u);
            float *p_cur_ap    = (float *)((uint8_t *)p_camcut + 0xD0u);
            float *p_start_ap  = (float *)((uint8_t *)p_camcut + 0xD4u);
            float *p_target_ap = (float *)((uint8_t *)p_camcut + 0xD8u);
            float desired      = params[n_mode];

            if (*p_prev_mode == n_mode && *p_target_ap != desired) {
                if (*p_cur_ap > 0.0f && desired > 0.0f) {
                    *p_cur_ap    = desired;
                    *p_start_ap  = desired;
                    *p_target_ap = desired;
                } else {
                    *p_prev_mode = -1;
                }
            }
        }
    } else if (dof_mode == 1) {
        if (g_camcut_prev == 2 && sm5_is_valid_ptr(p_camcut)) {
            int *p_prev_mode = (int *)((uint8_t *)p_camcut + 0xE4u);
            *p_prev_mode = -1;
        }
    }

    g_camcut_prev = dof_mode;
    return n_mode;
}

/* ---- Naked Asm Stubs (0 live XMM verified in IDA) ---- */

/* 0x4233C6 (5B): RG_RenderTargetChain_CreateSurfaces_R117 (ebx = rt_chain, [esp+0x34] = mode) */
static void __attribute__((naked)) stub_rt_create_intz(void)
{
    __asm__ __volatile__(
        "push dword ptr [esp+0x34]\n\t"
        "push ebx\n\t"
        "call %P[fn]\n\t"
        "add  esp, 8\n\t"
        "test eax, eax\n\t"
        "jnz  1f\n\t"
        "xor  edi, edi\n\t"
        "mov  dword ptr [ebx+0x14], edi\n\t"
        "jmp  dword ptr [%P[fb]]\n\t"
        "1:\n\t"
        "jmp  dword ptr [%P[done]]\n\t"
        : : [fn]"i"(depth_create_intz_c),
            [fb]"i"(&g_va_rt_fallback),
            [done]"i"(&g_va_rt_done)
    );
}

/* 0x5483B1 (5B call): LensFlare2.fpo CreatePixelShader wrapper */
static void __attribute__((naked)) stub_lf_ps_ctor(void)
{
    __asm__ __volatile__(
        "push ecx\n\t"
        "push edx\n\t"
        "push dword ptr [esp+12]\n\t"
        "call %P[fn]\n\t"
        "add  esp, 4\n\t"
        "pop  edx\n\t"
        "pop  ecx\n\t"
        "jmp  dword ptr [%P[orig]]\n\t"
        : : [fn]"i"(depth_patch_lensflare2_c),
            [orig]"i"(&g_va_ps_ctor)
    );
}

/* 0x589008 (5B call): EffectRT depth-copy PS (LINKDATA entry 1569) wrapper */
static void __attribute__((naked)) stub_eff_rt_ps_ctor(void)
{
    __asm__ __volatile__(
        "push ecx\n\t"
        "push edx\n\t"
        "push dword ptr [esp+12]\n\t"
        "call %P[fn]\n\t"
        "add  esp, 4\n\t"
        "mov  dword ptr [esp+12], eax\n\t"
        "pop  edx\n\t"
        "pop  ecx\n\t"
        "jmp  dword ptr [%P[orig]]\n\t"
        : : [fn]"i"(depth_select_eff_rt_ps_c),
            [orig]"i"(&g_va_ps_ctor)
    );
}

/* 0x67FEB3 (5B jmp): replaces jmp RG_PostFx_BuildCameraTextureLut_R124 (__thiscall ret 8) */
static void __attribute__((naked)) stub_build_lut(void)
{
    __asm__ __volatile__(
        "push dword ptr [esp+8]\n\t"
        "push dword ptr [esp+8]\n\t"
        "push ecx\n\t"
        "call %P[fn]\n\t"
        "add  esp, 12\n\t"
        "ret  8\n\t"
        : : [fn]"i"(dof_build_lut_c)
    );
}

/* 0x681A7E (5B call): PassDownScale4x4 -> call Shader_SetParams (ecx = p_vs_16point) */
static void __attribute__((naked)) stub_downscale_step(void)
{
    __asm__ __volatile__(
        "push ecx\n\t"
        "push edx\n\t"
        "push ecx\n\t"
        "call %P[fn]\n\t"
        "add  esp, 4\n\t"
        "pop  edx\n\t"
        "pop  ecx\n\t"
        "jmp  dword ptr [%P[orig]]\n\t"
        : : [fn]"i"(dof_scale_downscale_step_c),
            [orig]"i"(&g_va_set_params)
    );
}

/* 0x681B35 (6B): PassMakeBlur (ebp = &a_texel[0], esi = DOFBase*, edx = live ptr) */
static void __attribute__((naked)) stub_blur_step(void)
{
    __asm__ __volatile__(
        "pushfd\n\t"
        "pushad\n\t"
        "push esi\n\t"
        "push ebp\n\t"
        "call %P[fn]\n\t"
        "add  esp, 8\n\t"
        "popad\n\t"
        "popfd\n\t"
        "mov  ecx, dword ptr [edx+0x13C]\n\t"
        "jmp  dword ptr [%P[ret]]\n\t"
        : : [fn]"i"(dof_scale_blur_step_c),
            [ret]"i"(&g_va_blur_step_ret)
    );
}

/* 0x6821FF (5B call): RenderChain -> call PassMakeBlur (__thiscall ret 4) */
static void __attribute__((naked)) stub_rc_blur(void)
{
    __asm__ __volatile__(
        "push dword ptr [esp+4]\n\t"
        "push ecx\n\t"
        "call %P[fn]\n\t"
        "add  esp, 8\n\t"
        "ret  4\n\t"
        : : [fn]"i"(dof_run_blur_passes_c)
    );
}

/* 0x41AFA8 (6B): RG_CamCut_DispatchPrep_R114 (eax=nMode, esi=pCamCut, esp=&params[0..2]) */
static void __attribute__((naked)) stub_camcut(void)
{
    __asm__ __volatile__(
        "push ecx\n\t"
        "push edx\n\t"
        "lea  edx, [esp+8]\n\t"
        "push esi\n\t"
        "push edx\n\t"
        "push eax\n\t"
        "call %P[fn]\n\t"
        "add  esp, 12\n\t"
        "pop  edx\n\t"
        "pop  ecx\n\t"
        "cmp  eax, dword ptr [esi+0xE4]\n\t"
        "jmp  dword ptr [%P[ret]]\n\t"
        : : [fn]"i"(dof_camcut_override_c),
            [ret]"i"(&g_va_camcut_ret)
    );
}

/* ---- Install / Shutdown ---- */
static int install_dof_hooks(void)
{
    static const float k_dot_r[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
    static const uint8_t k_mov_dl_1[3] = { 0xB2, 0x01, 0x90 };
    uint32_t cutoff_addr = (uint32_t)(uintptr_t)&g_eff_cutoff;
    int i;

    if (!g_va.gfx.va_dof_merge_ps_r || !g_va.gfx.dat_dof_dot_vec0 ||
        !g_va.gfx.dat_dof_dot_vec1  || !g_va.gfx.va_dof_build_lut_jmp ||
        !g_va.gfx.fn_postfx_build_cam_lut || !g_va.gfx.va_dof_downscale_call ||
        !g_va.gfx.fn_postfx_set_params || !g_va.gfx.va_dof_blur_step ||
        !g_va.gfx.va_dof_rc_blur_call || !g_va.gfx.fn_dof_pass_make_blur ||
        !g_va.gfx.va_dof_camcut_cmp) {
        SM5_LOGW("depth_intz", "Incomplete DOF VA profile -> DOF hooks skipped");
        return 0;
    }

    update_eff_cutoff();
    g_prev_dof_mode    = clampi_d(g_cfg.dof_mode, 0, 2);
    g_camcut_prev      = g_prev_dof_mode;
    g_va_set_params    = g_va.gfx.fn_postfx_set_params;
    g_va_blur_step_ret = g_va.gfx.va_dof_blur_step + 6u;
    g_va_camcut_ret    = g_va.gfx.va_dof_camcut_cmp + 6u;

    /* 1. Force direct .r Merge PS */
    if (!sm5_hook_patch_masked(g_va.gfx.va_dof_merge_ps_r, k_exp_merge_ps, NULL, k_mov_dl_1, 3,
                               "depth_intz.dof_merge_r"))
        return 0;

    /* 2. DepthDotVector[0/1] -> {1, 0, 0, 0} (verified against original vectors) */
    {
        static const uint8_t k_exp_dot0[16] = {
            0x00,0x00,0x00,0x00, 0x01,0x00,0x7F,0x37,
            0x01,0x00,0x7F,0x3B, 0x01,0x00,0x7F,0x3F
        };
        static const uint8_t k_exp_dot1[16] = {
            0x01,0x00,0x7F,0x37, 0x01,0x00,0x7F,0x3B,
            0x01,0x00,0x7F,0x3F, 0x00,0x00,0x00,0x00
        };
        if (!sm5_hook_patch_masked(g_va.gfx.dat_dof_dot_vec0, k_exp_dot0, NULL,
                                   (const uint8_t *)k_dot_r, sizeof(k_dot_r), "depth_intz.dot_vec0") ||
            !sm5_hook_patch_masked(g_va.gfx.dat_dof_dot_vec1, k_exp_dot1, NULL,
                                   (const uint8_t *)k_dot_r, sizeof(k_dot_r), "depth_intz.dot_vec1"))
            return 0;
    }

    /* 3. Redirect 4x fld ds:RVG_fDofCutoff_R114 -> &g_eff_cutoff */
    for (i = 0; i < 4; i++) {
        uintptr_t va = g_va.gfx.va_dof_fld_cutoff[i];
        uint8_t exp_fld[6] = { 0xD9, 0x05, 0, 0, 0, 0 };
        uint8_t new_fld[6] = { 0xD9, 0x05, 0, 0, 0, 0 };
        uint32_t orig_va = (uint32_t)g_va.gfx.dat_dof_cutoff;
        if (!va || !orig_va)
            continue;
        memcpy(exp_fld + 2, &orig_va, 4);
        memcpy(new_fld + 2, &cutoff_addr, 4);
        sm5_hook_patch_masked(va, exp_fld, NULL, new_fld, 6, "depth_intz.fld_cutoff");
    }

    /* 4. Custom/PS3 CoC LUT tail-call hook */
    if (sm5_hook_verify_rel32_target(g_va.gfx.va_dof_build_lut_jmp, 0xE9u,
                                     g_va.gfx.fn_postfx_build_cam_lut)) {
        uint8_t jmp5[5] = { 0xE9, 0, 0, 0, 0 };
        int32_t rel = (int32_t)((uintptr_t)(void *)stub_build_lut - (g_va.gfx.va_dof_build_lut_jmp + 5u));
        memcpy(jmp5 + 1, &rel, 4);
        sm5_hook_write_bytes(g_va.gfx.va_dof_build_lut_jmp, jmp5, 5,
                             "depth_intz.build_lut", SM5_HOOK_FLAG_NONE);
    }

    /* 5. Downscale / BlurStep / RenderChain hooks */
    sm5_hook_patch_rel_call(g_va.gfx.va_dof_downscale_call, (void *)stub_downscale_step,
                            g_va.gfx.fn_postfx_set_params, NULL, "depth_intz.downscale");
    {
        uint8_t jmp6[6] = { 0xE9, 0, 0, 0, 0, 0x90 };
        int32_t rel = (int32_t)((uintptr_t)(void *)stub_blur_step - (g_va.gfx.va_dof_blur_step + 5u));
        memcpy(jmp6 + 1, &rel, 4);
        sm5_hook_patch_masked(g_va.gfx.va_dof_blur_step, k_exp_blur_step, NULL, jmp6, 6,
                              "depth_intz.blur_step");
    }
    sm5_hook_patch_rel_call(g_va.gfx.va_dof_rc_blur_call, (void *)stub_rc_blur,
                            g_va.gfx.fn_dof_pass_make_blur, NULL, "depth_intz.rc_blur");

    /* 6. Camera-cut override */
    {
        uint8_t jmp6[6] = { 0xE9, 0, 0, 0, 0, 0x90 };
        int32_t rel = (int32_t)((uintptr_t)(void *)stub_camcut - (g_va.gfx.va_dof_camcut_cmp + 5u));
        memcpy(jmp6 + 1, &rel, 4);
        sm5_hook_patch_masked(g_va.gfx.va_dof_camcut_cmp, k_exp_camcut, NULL, jmp6, 6,
                              "depth_intz.camcut");
    }

    /* 7. Optional point filter on DOF depth lookup */
    if (g_cfg.point_filter && g_va.gfx.va_dof_pt_filt1 && g_va.gfx.va_dof_pt_filt2) {
        static const uint8_t k_pt1[5] = { 0x66, 0x81, 0xE1, 0x00, 0xF0 };
        static const uint8_t k_pt2[4] = { 0x90, 0x90, 0x90, 0x90 };
        sm5_hook_patch_masked(g_va.gfx.va_dof_pt_filt1, k_exp_pt_filt1, NULL, k_pt1, 5, "depth_intz.pt1");
        sm5_hook_patch_masked(g_va.gfx.va_dof_pt_filt2, k_exp_pt_filt2, NULL, k_pt2, 4, "depth_intz.pt2");
    }

    /* 8. Register frame-boundary sync on d3d_scene_pipe (replaces legacy 0x40BC94/0x40BF4E patches) */
    if (d3d_scene_pipe_is_active()) {
        d3d_scene_pipe_reg_pre_postfx(depth_on_pre_postfx);
    } else {
        SM5_LOGW("depth_intz", "d3d_scene_pipe inactive -> pre_postfx DOF sync not armed");
    }

    g_dof_installed = 1;
    return 1;
}

int gfx_depth_install(void)
{
    uint32_t intz_fourcc = FOURCC_INTZ;

    if (g_depth_active)
        return 1;

    if (!depth_is_needed()) {
        SM5_LOGI("depth_intz", "Disabled (softparticle=0, lensflare=0, dof=0, consumers=0) -> 0 patches");
        return 0;
    }

    if (!g_va.gfx.dat_ksg_fmt_to_d3d || !g_va.gfx.va_depth_rt_create ||
        !g_va.gfx.va_depth_rt_done   || !g_va.gfx.va_depth_eff_rt_ps ||
        !g_va.gfx.fn_ps_ctor) {
        SM5_LOGW("depth_intz", "Incomplete VA profile -> skipped");
        return 0;
    }

    /* Pre-check critical INTZ hook sites before writing */
    if (!sm5_hook_verify_masked(g_va.gfx.dat_ksg_fmt_to_d3d, k_exp_fmt_slot19, NULL, 4) ||
        !sm5_hook_verify_masked(g_va.gfx.va_depth_rt_create, k_exp_rt_create, NULL, 5) ||
        !sm5_hook_verify_rel32_target(g_va.gfx.va_depth_eff_rt_ps, 0xE8u, g_va.gfx.fn_ps_ctor)) {
        SM5_LOGE("depth_intz", "Pre-check failed -> 0 patches installed");
        return 0;
    }

    g_va_rt_fallback = g_va.gfx.va_depth_rt_create + 5u;
    g_va_rt_done     = g_va.gfx.va_depth_rt_done;
    g_va_ps_ctor     = g_va.gfx.fn_ps_ctor;

    /* 1. Register FOURCC('I','N','T','Z') in KsgFormatToD3DFormat[19] (0x70F374) */
    if (!sm5_hook_patch_masked(g_va.gfx.dat_ksg_fmt_to_d3d, k_exp_fmt_slot19, NULL,
                               (const uint8_t *)&intz_fourcc, 4, "depth_intz.fmt_slot19"))
        return 0;

    /* 2. Hook RG_RenderTargetChain_CreateSurfaces_R117 to allocate INTZ texture */
    {
        uint8_t jmp5[5] = { 0xE9, 0, 0, 0, 0 };
        int32_t rel = (int32_t)((uintptr_t)(void *)stub_rt_create_intz - (g_va.gfx.va_depth_rt_create + 5u));
        memcpy(jmp5 + 1, &rel, 4);
        if (!sm5_hook_patch_masked(g_va.gfx.va_depth_rt_create, k_exp_rt_create, NULL, jmp5, 5,
                                   "depth_intz.rt_create"))
            return 0;
    }

    /* 3. Replace broken EffectRT depth PS (fixes Hu Lao Gate Stage 0x01 white screen) */
    sm5_hook_patch_rel_call(g_va.gfx.va_depth_eff_rt_ps, (void *)stub_eff_rt_ps_ctor,
                            g_va.gfx.fn_ps_ctor, NULL, "depth_intz.eff_rt_ps");

    /* 4. Soft Particles ON / OFF */
    if (g_cfg.soft_particles) {
        if (g_va.gfx.va_depth_sp_on) {
            static const uint8_t k_push3[2] = { 0x6A, 0x03 };
            sm5_hook_patch_masked(g_va.gfx.va_depth_sp_on, k_exp_sp_on, NULL, k_push3, 2,
                                  "depth_intz.softparticle_on");
        }
    } else {
        if (g_va.gfx.va_depth_sp_off) {
            static const uint8_t k_xor_edx[3] = { 0x31, 0xD2, 0x90 };
            sm5_hook_patch_masked(g_va.gfx.va_depth_sp_off, k_exp_sp_off, NULL, k_xor_edx, 3,
                                  "depth_intz.softparticle_off");
        }
    }

    /* 5. Lens Flare Depth Occlusion ON / OFF */
    if (g_cfg.lens_flare_occ) {
        if (g_va.gfx.va_depth_lf_ps_ctor) {
            sm5_hook_patch_rel_call(g_va.gfx.va_depth_lf_ps_ctor, (void *)stub_lf_ps_ctor,
                                    g_va.gfx.fn_ps_ctor, NULL, "depth_intz.lensflare_ps");
        }
    } else {
        if (g_va.gfx.va_depth_lf_skip_occ) {
            static const uint8_t k_jmp_0d[2] = { 0xEB, 0x0D };
            sm5_hook_patch_masked(g_va.gfx.va_depth_lf_skip_occ, k_exp_lf_off, NULL, k_jmp_0d, 2,
                                  "depth_intz.lensflare_off");
        }
    }

    /* 6. Always install DOF pipeline hooks when INTZ is active so DofMode can be
     *    toggled live (0/1/2) from the in-game overlay menu without restart! */
    install_dof_hooks();

    g_depth_active = 1;
    SM5_LOGI("depth_intz",
             "ACTIVE (softparticle=%d, lensflare=%d, dof_mode=%d, custom=%d, ext_consumers=%d)",
             g_cfg.soft_particles, g_cfg.lens_flare_occ,
             g_cfg.dof_mode, g_cfg.custom_enable, g_intz_consumers);
    return 1;
}

void gfx_depth_shutdown(void)
{
    if (!g_depth_active)
        return;
    SM5_LOGI("depth_intz", "stats: intz_ok=%u intz_fail=%u lut_builds=%u",
             g_stat_intz_ok, g_stat_intz_fail, g_stat_lut_builds);
    g_depth_active  = 0;
    g_dof_installed = 0;
}

int gfx_depth_is_active(void)
{
    return g_depth_active;
}

int gfx_depth_is_dof_enabled(void)
{
    return (g_dof_installed && g_cfg.dof_mode > 0) ? 1 : 0;
}
