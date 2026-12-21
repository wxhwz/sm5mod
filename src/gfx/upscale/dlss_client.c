/* ============================================================================
 * dlss_client.c - 32-bit D3D9Ex Temporal Pipeline & 64-bit NGX DLSS/DLAA Client
 *
 * Architecture:
 *   1) Registered as the DLSS backend in d3d_scene_pipe (wraps DrawPlayerView
 *      and StretchRect_R70) and lifecycle/present subscriber in d3d_hub
 *      (pre-ResetEx, RT chain release, and 0x687CB5 Present boundary — 0 direct
 *      patch on 0x687CB5, eliminating legacy conflict with HD texture engine).
 *   2) Reverse-ownership zero-bridge interop (0 d3d11.dll/dxgi.dll in 32-bit):
 *      spawns silent 64-bit worker `<mod_dir>\sm5dlss_host64.exe --pid <pid>`
 *      on matching GPU adapter LUID; host creates dual-slot shared WDDM KMT
 *      textures opened directly by 32-bit D3D9Ex.
 *   3) Zero-copy RT0 swap, scoped Halton(2,3) projection jitter, Shot-Cut
 *      Guard, M1 selective dynamic velocity pass (velocity_m1.c), bit-exact
 *      24-bit INTZ depth export, SR low-res INTZ + RT[6] depth upsample,
 *      SYNC=8 + Early-Flush async relay, and FP16 HDR PostFX integration.
 *   4) Only 2 direct code hooks (both verified 0 live XMM via read-only IDA):
 *        - va_dlss_flare_quad_call (TW: 0x548C5F -> 0x628740): SR lens-flare
 *          quad rect scaling (no-sse pure-integer C callback)
 *        - va_dlss_endscene_call   (TW: 0x40C285 -> 0x6283E0): Battle EndScene
 *          async host64 kick & optional GPU PostFX timestamp
 * ============================================================================ */
#include "gfx/upscale/dlss_client.h"
#include "gfx/upscale/dlss_ipc.h"
#include "gfx/upscale/velocity_m1.h"
#include "gfx/render/depth_intz.h"
#include "gfx/render/aa_msaa.h"
#include "gfx/render/postfx_hdr.h"
#include "gfx/render/pbr_material.h"
#include "gfx/shadow/shadow_cascade.h"
#include "d3d/d3d_hub.h"
#include "d3d/d3d_scene_pipe.h"
#include "d3d/d3d_rt_scale.h"
#include "addr/sm5_va.h"
#include "addr/sm5_offsets.h"
#include "core/sm5_hook.h"
#include "core/sm5_log.h"
#include "core/sm5_param.h"
#include "compiled/dlss_depth_shaders.h"

#include <d3d9.h>
#include <emmintrin.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- Constants & Enums ---- */
#define DLSS_MODE_DLAA        0
#define DLSS_MODE_QUALITY     1
#define DLSS_MODE_BALANCED    2
#define DLSS_MODE_PERFORMANCE 3
#define DLSS_MODE_CUSTOM      4

#define DLSS_BACKEND_PASSTHROUGH 0
#define DLSS_BACKEND_NVNGX       1

/* Reset reason bitmask */
#define DLSS_RST_FIRST         (1u << 0)
#define DLSS_RST_LIFECYCLE     (1u << 1)
#define DLSS_RST_SHOTCUT_POS   (1u << 2)
#define DLSS_RST_SHOTCUT_ROT   (1u << 3)
#define DLSS_RST_SHOTCUT_FOV   (1u << 4)
#define DLSS_RST_MANUAL        (1u << 5)
#define DLSS_RST_REENABLE      (1u << 6)
#define DLSS_RST_PRESET_CHANGE (1u << 7)
#define DLSS_RST_MODE_CHANGE   (1u << 8)

/* IID_IDirect3D9Ex = {02177241-69FC-400C-8FF1-93A44DF6861D} */
static const GUID k_IID_IDirect3D9Ex = {
    0x02177241u, 0x69FCu, 0x400Cu,
    { 0x8Fu, 0xF1u, 0x93u, 0xA4u, 0x4Du, 0xF6u, 0x86u, 0x1Du }
};

/* IID_IDirect3DDevice9Ex = {B18B10CE-2649-405A-870F-95F777D4313A} */
static const GUID k_IID_IDirect3DDevice9Ex = {
    0xB18B10CEu, 0x2649u, 0x405Au,
    { 0x87u, 0x0Fu, 0x95u, 0xF7u, 0x77u, 0xD4u, 0x31u, 0x3Au }
};

static const char *const k_mode_names[] = {
    "dlaa", "quality", "balanced", "performance", "custom"
};
static const char *const k_backend_names[] = {
    "passthrough", "nvngx"
};
static const char *const k_preset_names[] = {
    "auto", "E", "F", "J", "K"
};
static const int k_preset_ngx_ids[5] = { 0, 5, 6, 10, 11 };

static const char *const k_mv_mode_names[] = {
    "m0_camera", "m0_m1_dynamic", "zero_debug"
};
static const char *const k_debug_view_names[] = {
    "normal", "depth24", "mv_heatmap", "depth_f32", "m1_mask"
};

/* ---- Configuration & Telemetry ---- */
typedef struct dlss_cfg_s {
    int32_t boot_enable;
    int32_t live_enable;
    int32_t mode;                  /* DLSS_MODE_* */
    int32_t backend;               /* DLSS_BACKEND_* */
    int32_t preset_idx;            /* 0=auto, 1=E, 2=F, 3=J, 4=K */
    int32_t mv_mode;               /* 0=M0, 1=M0+M1, 2=zero debug */
    int32_t sync_mode;             /* 0..9 (default 8 = zero-collision relay) */
    float   custom_scale;          /* 0.333..1.00 */

    int32_t jitter_enable;
    int32_t jitter_mode;           /* 0=Halton, 1=+0.5x, 2=-0.5x, 3=+0.5y, 4=-0.5y, 5=manual */
    int32_t jitter_sign;           /* +1 or -1 */
    int32_t ngx_jitter_sign;       /* +1 or -1 */
    int32_t jitter_phases;         /* 0=auto, or 2..128 */
    float   manual_jx;
    float   manual_jy;
    int32_t mv_sign;               /* +1 or -1 */

    int32_t depth_export_enable;
    int32_t sr_depth_upsample;
    int32_t sr_mipbias_auto;
    float   sr_mipbias_override;

    int32_t m1_skip_static;
    int32_t m1_stage_dyn;
    int32_t m1_nozwrite;
    float   m1_depth_bias;
    float   m1_max_dist;

    int32_t early_flush;
    int32_t max_frame_latency;
    int32_t d3d9_gpu_prio;

    float   shotcut_dist_thresh;
    float   shotcut_dot_thresh;
    float   shotcut_fov_thresh;

    int32_t debug_view;
    int32_t force_reset;
    int32_t profile_gpu;
    int32_t verbose_log;

    /* Live read-only telemetry (exposed via SM5MOD_PARAM_TBL) */
    int32_t  stat_active;
    int32_t  stat_d3d9ex;
    uint32_t stat_luid_lo;
    int32_t  stat_luid_hi;
    int32_t  stat_rt_w;
    int32_t  stat_rt_h;
    int32_t  stat_render_w;
    int32_t  stat_render_h;
    uint32_t stat_frame_idx;
    int32_t  stat_jitter_phase;
    float    stat_cur_jx;
    float    stat_cur_jy;
    int32_t  stat_reset_flag;
    uint32_t stat_reset_reason;
    uint32_t stat_reset_count;
    int32_t  stat_depth_ok;
    uint32_t stat_depth_us;
    uint32_t stat_depth_up_us;
    uint32_t stat_draw_us;
    uint32_t stat_total_us;
    uint32_t stat_frame_us;
    uint32_t stat_fps_x10;
    uint32_t stat_2p_bypasses;
    uint32_t stat_resets_lifecycle;
    int32_t  stat_last_hr;
    int32_t  stat_host_alive;
    uint32_t stat_host_pid;
    int32_t  stat_ngx_available;
    uint32_t stat_ngx_eval_res;
    uint32_t stat_d3d9_sync_us;
    uint32_t stat_ipc_us;
    uint32_t stat_host_total_us;
    uint32_t stat_host_cs_gpu_us;
    uint32_t stat_host_ngx_gpu_us;
    int32_t  stat_m1_ok;
    uint32_t stat_m1_us;
    uint32_t stat_m1_recorded;
    uint32_t stat_m1_replayed;
    uint32_t stat_m1_skipped;
    uint32_t stat_m1_dist_skip;
    uint32_t stat_m1_skin;
    uint32_t stat_m1_rigid;
    uint32_t stat_m1_cloth;
    uint32_t stat_m1_stage_dyn;
    uint32_t stat_m1_overflows;
    float    stat_active_mipbias;
    uint32_t stat_sr_stretch_cnt;
    uint32_t stat_sr_flare_cnt;
    uint32_t stat_gpu_pre_us;
    uint32_t stat_gpu_post_us;
    uint32_t stat_gpu_postfx_us;
    uint32_t stat_gpu_idle_us;
    uint32_t stat_gpu_shadow_us;
    uint32_t stat_gpu_clear_us;
    uint32_t stat_gpu_3d_us;
    uint32_t stat_gpu_m1_us;
    uint32_t stat_gpu_dep_us;
    uint32_t stat_gpu_up_us;
    uint32_t stat_gpu_blit_us;
} dlss_cfg_t;

static dlss_cfg_t g_cfg;

static void on_force_reset_action(const sm5_param_t *p)
{
    (void)p;
    g_cfg.force_reset = 1;
}

static const char *const k_jitter_mode_names[] = { "Halton(2,3)", "+0.5x", "-0.5x", "+0.5y", "-0.5y", "Manual" };
static const int         k_jitter_mode_vals[]  = { 0, 1, 2, 3, 4, 5 };
static const char *const k_sign_names[]        = { "-1", "+1" };
static const int         k_sign_vals[]         = { -1, 1 };
static const char *const k_mv_sign_names[]     = { "-1", "+1 (Prev-Cur)" };

static const sm5_param_t k_dlss_params[] = {
    { "Upscale", "Enable", "SM5GFX_DLSS", "DLSS / DLAA Enable",
      "Enable 64-bit NVIDIA NGX DLSS/DLAA temporal upscaler (mutually exclusive with MSAA; requires restart)",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_EXPERIMENTAL, &g_cfg.boot_enable, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0, NULL, "AntiAliasing.MsaaSamples", NULL },
    { "Upscale", "LiveEnable", NULL, "DLSS Live Toggle",
      "Instant A/B bypass toggle while running with Upscale.Enable=1",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg.live_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "Mode", "SM5GFX_DLSS_MODE", "Quality Mode",
      "dlaa (100%), quality (66.7%), balanced (58%), performance (50%), custom (water refl RT re-clamps on stage reload)",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg.mode, 0,
      0.0, 0.0, 4.0, 1.0, NULL, k_mode_names, 5, "Upscale.Enable", NULL, NULL },
    { "Upscale", "CustomScale", "SM5GFX_DLSS_SCALE", "Custom Render Scale",
      "Internal render resolution scale when Mode=custom (0.333..1.00)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg.custom_scale, 0,
      1.0, 0.333, 1.0, 0.05, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "Backend", "SM5GFX_DLSS_BACKEND", "Upscaler Backend",
      "nvngx (64-bit NVIDIA NGX DLSS/DLAA) or passthrough (1x raw bypass)",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.backend, 0,
      1.0, 0.0, 1.0, 1.0, NULL, k_backend_names, 2, "Upscale.Enable", NULL, NULL },
    { "Upscale", "Preset", "SM5GFX_DLSS_PRESET", "DLSS Render Preset",
      "NGX render preset (auto, E, F, J, K; hot-swappable live)",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg.preset_idx, 0,
      1.0, 0.0, 4.0, 1.0, NULL, k_preset_names, 5, "Upscale.Enable", NULL, NULL },
    { "Upscale", "SyncMode", "SM5GFX_DLSS_SYNC", "Async Relay Sync Mode",
      "8=zero-collision async relay (recommended), 1=0-frame-lag strict sync, 2..9=async modes",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.sync_mode, 0,
      8.0, 0.0, 9.0, 1.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "MaxFrameLatency", "SM5GFX_DLSS_MAXLAT", "D3D9Ex Max Frame Latency",
      "IDirect3DDevice9Ex::SetMaximumFrameLatency (0=unchanged, 1..16, default 2)",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.max_frame_latency, 0,
      2.0, 0.0, 16.0, 1.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "D3D9GpuPriority", "SM5GFX_DLSS_D3D9_PRIO", "D3D9Ex GPU Priority",
      "32-bit D3D9Ex GPU priority (-7..+7; 0 lets 64-bit host +7 finish NGX first)",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.d3d9_gpu_prio, 0,
      0.0, -7.0, 7.0, 1.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "EarlyFlush", "SM5GFX_DLSS_EARLY_FLUSH", "Early GPU Kick Flush",
      "Zero-wait GPU flush overlap before 3D scene and M1 velocity replay",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.early_flush, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "JitterEnable", "SM5GFX_DLSS_JITTER", "Sub-Pixel Jitter",
      "Enable scoped Halton(2,3) camera projection jitter",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.jitter_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "JitterMode", "SM5GFX_DLSS_JITTER_MODE", "Jitter Pattern",
      "0=Halton(2,3), 1=+0.5x, 2=-0.5x, 3=+0.5y, 4=-0.5y, 5=manual",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.jitter_mode, 0,
      0.0, 0.0, 5.0, 1.0, NULL, k_jitter_mode_names, 6, "Upscale.Enable", NULL, NULL, k_jitter_mode_vals },
    { "Upscale", "JitterSign", "SM5GFX_DLSS_JITTER_SIGN", "Projection Jitter Sign",
      "Projection shift sign (+1 or -1)",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.jitter_sign, 0,
      1.0, -1.0, 1.0, 2.0, NULL, k_sign_names, 2, "Upscale.Enable", NULL, NULL, k_sign_vals },
    { "Upscale", "NgxJitterSign", "SM5GFX_DLSS_NGX_JITTER_SIGN", "NGX Jitter Sign",
      "NGX Jitter.Offset sign relative to projection shift (+1 or -1)",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.ngx_jitter_sign, 0,
      1.0, -1.0, 1.0, 2.0, NULL, k_sign_names, 2, "Upscale.Enable", NULL, NULL, k_sign_vals },
    { "Upscale", "JitterPhases", "SM5GFX_DLSS_PHASES", "Jitter Phase Count",
      "0=auto max(16, ceil(8*(Wout/Wren)^2)), or explicit 2..128",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.jitter_phases, 0,
      0.0, 0.0, 128.0, 8.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "ManualJitterX", NULL, "Manual Jitter X (px)",
      "Manual sub-pixel X offset when JitterMode=5",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.manual_jx, 0,
      0.0, -1.0, 1.0, 0.05, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "ManualJitterY", NULL, "Manual Jitter Y (px)",
      "Manual sub-pixel Y offset when JitterMode=5",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.manual_jy, 0,
      0.0, -1.0, 1.0, 0.05, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "MvMode", "SM5GFX_DLSS_MV", "Motion Vector Mode",
      "m0_camera (static/camera only), m0_m1_dynamic (camera + skinned/rigid/cloth), zero_debug",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.mv_mode, 0,
      1.0, 0.0, 2.0, 1.0, NULL, k_mv_mode_names, 3, "Upscale.Enable", NULL, NULL },
    { "Upscale", "MvSign", "SM5GFX_DLSS_MV_SIGN", "Motion Vector Sign",
      "+1 (Prev - Cur, default) or -1",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.mv_sign, 0,
      1.0, -1.0, 1.0, 2.0, NULL, k_mv_sign_names, 2, "Upscale.Enable", NULL, NULL, k_sign_vals },
    { "Upscale", "M1MaxDist", "SM5GFX_DLSS_M1_DIST", "M1 Dynamic MV Distance",
      "Max world distance for dynamic M1 replay (0=unlimited; far units use 64-bit M0)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg.m1_max_dist, 0,
      4000.0, 0.0, 50000.0, 250.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "M1SkipStatic", NULL, "M1 Skip Stationary Poses",
      "Skip M1 replay when bone/cloth constants match previous frame",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.m1_skip_static, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "M1StageDyn", NULL, "M1 Dynamic Stage Objects",
      "Include moving stage objects (ships, gates, catapults) in M1 velocity pass",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.m1_stage_dyn, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "M1NoZWrite", NULL, "M1 Include No-ZWrite Draws",
      "Include dynamic draws with ZWRITEENABLE=0 in M1 velocity pass",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.m1_nozwrite, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "M1DepthBias", NULL, "M1 Early-Z Depth Bias",
      "D3DRS_DEPTHBIAS for LESSEQUAL Early-Z matching (default -1.5e-6)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.m1_depth_bias, 0,
      -1.5e-6, -1.0e-4, 0.0, 1.0e-7, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "DepthExport", "SM5GFX_DLSS_DEPTH", "24-bit INTZ Depth Export",
      "Export lossless 24-bit INTZ depth to 64-bit NGX host",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.depth_export_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "DepthUpsample", "SM5GFX_DLSS_DEPTH_UP", "SR Depth Upsample to RT6",
      "Upsample low-res INTZ depth to native RT[6] for crisp DOF and HUD occlusion",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.sr_depth_upsample, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "MipBiasAuto", NULL, "Auto Negative MipLODBias",
      "Automatically set MipLODBias = log2(rw/dw) - 1.0 when super-resolution is active",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg.sr_mipbias_auto, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "MipBiasOverride", NULL, "Manual MipLODBias",
      "Manual negative MipLODBias when MipBiasAuto=0 (-4.0..0.0)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg.sr_mipbias_override, 0,
      -1.0, -4.0, 0.0, 0.1, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "ShotcutDist", NULL, "Shot-Cut Distance Threshold",
      "Camera teleport distance triggering temporal reset (world units)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.shotcut_dist_thresh, 0,
      500.0, 0.0, 20000.0, 50.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "ShotcutDot", NULL, "Shot-Cut Angle Cosine",
      "Min forward-vector dot product before triggering temporal reset (default 0.70)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.shotcut_dot_thresh, 0,
      0.70, -1.0, 1.0, 0.05, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "ShotcutFov", NULL, "Shot-Cut FOV Threshold",
      "Max FOV jump (radians) before triggering temporal reset (default 0.15)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.shotcut_fov_thresh, 0,
      0.15, 0.0, 3.14, 0.01, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "DebugView", "SM5GFX_DLSS_DEBUG_VIEW", "Diagnostic View",
      "normal, depth24, mv_heatmap, depth_f32, m1_mask",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.debug_view, 0,
      0.0, 0.0, 4.0, 1.0, NULL, k_debug_view_names, 5, "Upscale.Enable", NULL, NULL },
    { "Upscale", "ProfileGpu", "SM5GFX_DLSS_PROFILE", "GPU Timestamp Profiler",
      "Collect D3D9 + D3D11 host64 GPU timestamps (off by default)",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.profile_gpu, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "VerboseLog", "SM5GFX_DLSS_LOG", "Periodic Telemetry Log",
      "Log 120-frame DLSS/M1/host64 timing telemetry",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg.verbose_log, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Upscale.Enable", NULL, NULL },
    { "Upscale", "ForceReset", NULL, "Reset Temporal History",
      "Trigger a one-shot DLSS temporal history reset",
      SM5_PARAM_ACTION, SM5_APPLY_LIVE, SM5_PF_NO_SAVE, &g_cfg.force_reset, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Upscale.Enable", NULL, on_force_reset_action },

    /* Read-only live telemetry */
    { "Upscale", "StatActive", NULL, "DLSS Active", "1 if DLSS ran on last frame",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_READONLY | SM5_PF_NO_SAVE, &g_cfg.stat_active, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Upscale", "StatRenderW", NULL, "Internal Render Width", "Current 3D render width",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_READONLY | SM5_PF_NO_SAVE, &g_cfg.stat_render_w, 0,
      0.0, 0.0, 16384.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Upscale", "StatRenderH", NULL, "Internal Render Height", "Current 3D render height",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_READONLY | SM5_PF_NO_SAVE, &g_cfg.stat_render_h, 0,
      0.0, 0.0, 16384.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Upscale", "StatHostAlive", NULL, "Host64 Alive", "1 if sm5dlss_host64.exe is attached",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_READONLY | SM5_PF_NO_SAVE, &g_cfg.stat_host_alive, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Upscale", "StatNgxAvail", NULL, "NGX Available", "1 if NGX SuperSampling is available",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_READONLY | SM5_PF_NO_SAVE, &g_cfg.stat_ngx_available, 0,
      0.0, 0.0, 1.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Upscale", "StatFpsX10", NULL, "Battle FPS x10", "Smoothed battle FPS * 10",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_READONLY | SM5_PF_NO_SAVE, &g_cfg.stat_fps_x10, 0,
      0.0, 0.0, 10000.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Upscale", "StatM1Replayed", NULL, "M1 Replayed Draws", "Moving dynamic draws replayed",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_READONLY | SM5_PF_NO_SAVE, &g_cfg.stat_m1_replayed, 0,
      0.0, 0.0, 4096.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Upscale", "StatHostUs", NULL, "Host64 Wall Time (us)", "64-bit host wall time per frame",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_READONLY | SM5_PF_NO_SAVE, &g_cfg.stat_host_total_us, 0,
      0.0, 0.0, 1000000.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
};

void gfx_dlss_register_params(void)
{
    sm5_param_register_list(k_dlss_params, SM5_ARRAY_LEN(k_dlss_params));
}

/* ---- Internal Runtime State ---- */
typedef void (__thiscall *pfn_dlss_flush_batch_t)(void *ksg_dev);

typedef struct dlss_fs_vtx_s {
    float x, y;
    float u, v;
} dlss_fs_vtx_t;

typedef struct dlss_pipe_meta_s {
    uint32_t frame_index;
    uint32_t frame_flags;
    float    jitter_x;
    float    jitter_y;
    int      have_cam;
    int      sr_active;
    int      depth_ok;
    float    cur_view[16];
    float    cur_proj[16];
    float    cur_vp[16];
    float    prev_view[16];
    float    prev_proj[16];
    float    prev_vp[16];
} dlss_pipe_meta_t;

static int g_dlss_active = 0;

/* Runtime GPU resources (all D3DPOOL_DEFAULT, released before ResetEx / RT release) */
static IDirect3DDevice9            *g_res_owner_dev = NULL;
static int                          g_res_dw        = 0;
static int                          g_res_dh        = 0;
static int                          g_res_rw        = 0;
static int                          g_res_rh        = 0;
static int                          g_res_is_shared = 0;
static int                          g_pipe_preset   = 5;
static int                          g_pipe_mode     = DLSS_MODE_DLAA;
static uint32_t                     g_pipe_pq       = SM5_DLSS_PQ_DLAA;

static IDirect3DTexture9           *g_color_tex[SM5_DLSS_RING_SLOTS]      = { NULL, NULL };
static IDirect3DSurface9           *g_color_surf[SM5_DLSS_RING_SLOTS]     = { NULL, NULL };
static IDirect3DTexture9           *g_depth_tex[SM5_DLSS_RING_SLOTS]      = { NULL, NULL };
static IDirect3DSurface9           *g_depth_surf[SM5_DLSS_RING_SLOTS]     = { NULL, NULL };
static IDirect3DTexture9           *g_out_tex[SM5_DLSS_RING_SLOTS]        = { NULL, NULL };
static IDirect3DSurface9           *g_out_surf[SM5_DLSS_RING_SLOTS]       = { NULL, NULL };
static IDirect3DTexture9           *g_mv_dyn_tex[SM5_DLSS_RING_SLOTS]     = { NULL, NULL };
static IDirect3DSurface9           *g_mv_dyn_surf[SM5_DLSS_RING_SLOTS]    = { NULL, NULL };
static IDirect3DTexture9           *g_ds_lowres_tex[SM5_DLSS_RING_SLOTS]  = { NULL, NULL };
static IDirect3DSurface9           *g_ds_lowres_surf[SM5_DLSS_RING_SLOTS] = { NULL, NULL };
static IDirect3DQuery9             *g_event_query[SM5_DLSS_RING_SLOTS]    = { NULL, NULL };
static IDirect3DQuery9             *g_flush_query     = NULL;
static IDirect3DQuery9             *g_endscene_query  = NULL;
static int                          g_endscene_q_issued = 0;

/* Optional D3D9 GPU timestamp profiler (active only when ProfileGpu=1) */
static IDirect3DQuery9             *g_ts_freq_q      = NULL;
static IDirect3DQuery9             *g_ts_disj_q[2]   = { NULL, NULL };
/* 0:pre3D, 1:post3D, 2:postM1, 3:postDep, 4:preUp, 5:postUp, 6:postBlit, 7:shadowBeg, 8:shadowEnd, 9:preEndScene */
static IDirect3DQuery9             *g_ts_q[2][10]    = { { NULL }, { NULL } };
static int                          g_ts_bank        = 0;
static int                          g_ts_valid[2]    = { 0, 0 };
static int                          g_ts_open[2]     = { 0, 0 };
static int                          g_ts_sh_valid[2] = { 0, 0 };
static int                          g_ts_es_valid[2] = { 0, 0 };
static uint64_t                     g_ts_prev_blit   = 0ull;
static int                          g_applied_gpu_prio = 999;
static int                          g_applied_max_lat  = 0;

/* Dual-slot async pipeline state */
static int               g_pipe_primed         = 0;
static int               g_pipe_has_out0       = 0;
static int               g_pipe_out0_sr        = 0;
static int               g_pipe_prev_slot      = 0;
static int               g_pipe_inflight       = 0;
static int               g_pipe_inflight_slot  = 0;
static int               g_pipe_collected      = 0;
static int               g_pipe_collect_ok     = 0;
static int               g_pipe_collect_slot   = 0;
static uint32_t          g_pipe_collect_ipc_us = 0u;
static dlss_pipe_meta_t  g_pipe_prev_meta;

static IDirect3DVertexShader9      *g_depth_vs    = NULL;
static IDirect3DPixelShader9       *g_depth_ps    = NULL;
static IDirect3DPixelShader9       *g_depth_up_ps = NULL;
static IDirect3DVertexDeclaration9 *g_depth_vdecl = NULL;

/* Cloned 68-byte CDX9Surface wrappers for cur[3] (color) and cur[2] (low-res DS) */
static unsigned char g_color_wrap[68];
static unsigned char g_ds_wrap[68];

/* Scoped SR/HDR active-in-DrawPlayerView state */
static volatile uint32_t g_sr_in_view  __attribute__((used)) = 0u;
static volatile uint32_t g_hdr_in_view = 0u;
static int               g_color_is_fp16 = 0;
static int               g_sr_cur_rw     = 0;
static int               g_sr_cur_rh     = 0;
static int               g_sr_cur_dw     = 0;
static int               g_sr_cur_dh     = 0;
static LARGE_INTEGER     g_prev_frame_qpc;
static int               g_has_frame_qpc = 0;
static float             g_ema_frame_us  = 0.0f;

/* 64-bit NGX Host IPC state */
static HANDLE              g_ipc_map       = NULL;
static HANDLE              g_ipc_evt_req   = NULL;
static HANDLE              g_ipc_evt_done  = NULL;
static HANDLE              g_host_proc     = NULL;
static sm5_dlss_ipc_shm_t *g_ipc_shm       = NULL;
static int                 g_host_inited   = 0;
static int                 g_host_failed   = 0;
static int                 g_prev_backend  = -1;
static int                 g_prev_ngx_jsign = 0;
static int                 g_prev_mv_sign   = 0;

/* Probe & log-once guards */
static int g_d3d9ex_probed = 0;
static int g_res_logged    = 0;
static int g_2p_logged     = 0;
static int g_nointz_logged = 0;

/* Temporal history state */
static int           g_has_prev_cam  = 0;
static int           g_need_reset    = 1;
static uint32_t      g_reset_pending = DLSS_RST_FIRST;
static int           g_jitter_phase  = 0;
static float         g_prev_eye[3]   = { 0.0f, 0.0f, 0.0f };
static float         g_prev_fwd[3]   = { 0.0f, 0.0f, -1.0f };
static float         g_prev_fov      = 0.0f;
static float         g_prev_view[16];
static float         g_prev_proj[16];
static float         g_prev_unjit_vp[16];
static LARGE_INTEGER g_qpc_freq;

/* Runtime targets for the 2 direct asm stubs */
static uintptr_t g_fn_emit_quad __attribute__((used)) = 0u;
static uintptr_t g_fn_endscene  __attribute__((used)) = 0u;

/* ---- C Callbacks for the 2 Direct Asm Stubs ---- */

/* 0x548C5F (RG_CLensFlare_Draw_R116): pure integer scaling compiled with no-sse
 * so 0 XMM registers can ever be clobbered inside CLensFlare_Draw. */
static void __attribute__((used, noinline, target("no-sse,fpmath=387"), force_align_arg_pointer))
dlss_scale_flare_rect_c(int *pos_rect)
{
    if (!pos_rect || g_sr_cur_dw <= 0 || g_sr_cur_dh <= 0)
        return;
    pos_rect[0] = (int)(((int64_t)pos_rect[0] * g_sr_cur_rw) / g_sr_cur_dw);
    pos_rect[1] = (int)(((int64_t)pos_rect[1] * g_sr_cur_rh) / g_sr_cur_dh);
    pos_rect[2] = (int)(((int64_t)pos_rect[2] * g_sr_cur_rw) / g_sr_cur_dw);
    pos_rect[3] = (int)(((int64_t)pos_rect[3] * g_sr_cur_rh) / g_sr_cur_dh);
    g_cfg.stat_sr_flare_cnt++;
}

static void dlss_pre_endscene_c(void);
static void dlss_post_endscene_c(void);

/* 0x548C5F (5B call): GG_KsgDX9Device_EmitQuadFromRect_R206 in RG_CLensFlare_Draw_R116
 * Fast path when !g_sr_in_view: 2 instructions. Calls no-sse helper -> 0 XMM clobber. */
static void __attribute__((naked)) stub_dlss_flare_quad(void)
{
    __asm__ __volatile__(
        "cmp  dword ptr [%P[sr_in]], 0\n\t"
        "je   1f\n\t"
        "push eax\n\t"
        "push ecx\n\t"
        "push edx\n\t"
        "push dword ptr [esp+16]\n\t"
        "call %P[fn_scale]\n\t"
        "add  esp, 4\n\t"
        "pop  edx\n\t"
        "pop  ecx\n\t"
        "pop  eax\n\t"
        "1:\n\t"
        "jmp  dword ptr [%P[orig]]\n\t"
        : : [sr_in]"i"(&g_sr_in_view),
            [fn_scale]"i"(dlss_scale_flare_rect_c),
            [orig]"i"(&g_fn_emit_quad)
    );
}

/* 0x40C285 (5B call): GG_KsgDX9Device_EndScene_R77 in RG_BattleFrame_Render_R117 (EAX=ksg_dev, retn 0)
 * IDA read-only verified: 0 XMM instructions after 0x40C285 and 0 callers touching XMM. */
static void __attribute__((naked)) stub_dlss_endscene(void)
{
    __asm__ __volatile__(
        "pushfd\n\t"
        "pushad\n\t"
        "call %P[pre]\n\t"
        "popad\n\t"
        "popfd\n\t"
        "call dword ptr [%P[orig]]\n\t"
        "pushfd\n\t"
        "pushad\n\t"
        "call %P[post]\n\t"
        "popad\n\t"
        "popfd\n\t"
        "ret\n\t"
        : : [pre]"i"(dlss_pre_endscene_c),
            [orig]"i"(&g_fn_endscene),
            [post]"i"(dlss_post_endscene_c)
    );
}

/* ---- Utility Helpers ---- */

static inline void dlss_safe_release(void **pp)
{
    if (pp && *pp) {
        IUnknown *u = (IUnknown *)(*pp);
        *pp = NULL;
        u->lpVtbl->Release(u);
    }
}

static inline int dlss_preset_to_ngx(int idx)
{
    if (idx < 0 || idx >= 5)
        return 5; /* Preset E */
    return k_preset_ngx_ids[idx];
}

static inline void dlss_mat4_mul_sse2(float out[16], const float a[16], const float b[16])
{
    __m128 b0 = _mm_loadu_ps(b + 0);
    __m128 b1 = _mm_loadu_ps(b + 4);
    __m128 b2 = _mm_loadu_ps(b + 8);
    __m128 b3 = _mm_loadu_ps(b + 12);
    int r;
    for (r = 0; r < 4; ++r) {
        const float *ar = a + r * 4;
        __m128 res = _mm_mul_ps(_mm_set1_ps(ar[0]), b0);
        res = _mm_add_ps(res, _mm_mul_ps(_mm_set1_ps(ar[1]), b1));
        res = _mm_add_ps(res, _mm_mul_ps(_mm_set1_ps(ar[2]), b2));
        res = _mm_add_ps(res, _mm_mul_ps(_mm_set1_ps(ar[3]), b3));
        _mm_storeu_ps(out + r * 4, res);
    }
}

static float dlss_halton(int index_1based, int base)
{
    float f = 1.0f;
    float r = 0.0f;
    int i = index_1based;
    while (i > 0) {
        f /= (float)base;
        r += f * (float)(i % base);
        i /= base;
    }
    return r;
}

static int dlss_effective_phases(int render_w, int display_w)
{
    int p = g_cfg.jitter_phases;
    if (p >= 2 && p <= 128)
        return p;
    if (render_w <= 0 || display_w <= 0 || render_w >= display_w)
        return 16;
    {
        float ratio = (float)display_w / (float)render_w;
        int n = (int)ceilf(8.0f * ratio * ratio);
        if (n < 16) n = 16;
        if (n > 64) n = 64;
        return n;
    }
}

static unsigned char *dlss_get_camera(int view_idx)
{
    unsigned char *ctx;
    if (!g_va.fps.dat_view_ctx_ptr || view_idx < 0 || view_idx > 1)
        return NULL;
    ctx = *(unsigned char * const *)g_va.fps.dat_view_ctx_ptr;
    if (!sm5_is_valid_ptr(ctx))
        return NULL;
    return ctx + SM5_OFF_CAM_SLOT_BASE + (size_t)view_idx * SM5_OFF_CAM_STRIDE;
}

/* ---- 64-bit Host IPC Management ---- */

static int dlss_host_is_alive(void)
{
    if (!g_host_proc)
        return 0;
    return (WaitForSingleObject(g_host_proc, 0) == WAIT_TIMEOUT) ? 1 : 0;
}

static DWORD dlss_wait_host_done(DWORD timeout_ms)
{
    HANDLE handles[2];
    DWORD n = 0u;
    if (!g_ipc_evt_done)
        return WAIT_FAILED;
    handles[n++] = g_ipc_evt_done;
    if (g_host_proc)
        handles[n++] = g_host_proc;
    return WaitForMultipleObjects(n, handles, FALSE, timeout_ms);
}

static void dlss_pipe_drain_inflight(void)
{
    if (g_pipe_inflight) {
        if (g_ipc_evt_done && dlss_host_is_alive())
            dlss_wait_host_done(2000u);
        g_pipe_inflight = 0;
    }
}

static int dlss_host_call(uint32_t cmd, DWORD timeout_ms)
{
    DWORD w;
    dlss_pipe_drain_inflight();
    if (!g_ipc_shm || !g_ipc_evt_req || !g_ipc_evt_done || !dlss_host_is_alive())
        return 0;
    g_ipc_shm->cmd = cmd;
    MemoryBarrier();
    SetEvent(g_ipc_evt_req);
    w = dlss_wait_host_done(timeout_ms);
    if (w != WAIT_OBJECT_0) {
        SM5_LOGW("dlss", "host64 IPC timeout/fail cmd=%u wait=%lu", (unsigned)cmd, (unsigned long)w);
        return 0;
    }
    return 1;
}

static void dlss_host_teardown(int send_shutdown)
{
    if (send_shutdown && dlss_host_is_alive())
        dlss_host_call(SM5_DLSS_CMD_SHUTDOWN, 500u);
    if (g_host_proc) {
        if (WaitForSingleObject(g_host_proc, 200u) == WAIT_TIMEOUT)
            TerminateProcess(g_host_proc, 1u);
        CloseHandle(g_host_proc);
        g_host_proc = NULL;
    }
    if (g_ipc_shm)      { UnmapViewOfFile(g_ipc_shm); g_ipc_shm = NULL; }
    if (g_ipc_evt_done) { CloseHandle(g_ipc_evt_done); g_ipc_evt_done = NULL; }
    if (g_ipc_evt_req)  { CloseHandle(g_ipc_evt_req);  g_ipc_evt_req = NULL; }
    if (g_ipc_map)      { CloseHandle(g_ipc_map);      g_ipc_map = NULL; }
    g_host_inited            = 0;
    g_cfg.stat_host_alive    = 0;
    g_cfg.stat_host_pid      = 0u;
    g_cfg.stat_ngx_available = 0;
}

static int dlss_host_ensure_started(void)
{
    DWORD pid;
    char shm_name[128], req_name[128], done_name[128];
    char host_exe[MAX_PATH], cmd_line[MAX_PATH + 64];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;

    if (g_host_inited && dlss_host_is_alive())
        return 1;
    if (g_host_failed)
        return 0;
    if (!g_cfg.stat_d3d9ex) {
        g_host_failed = 1;
        SM5_LOGW("dlss", "host64 skipped (IDirect3D9Ex inactive); staying on passthrough");
        return 0;
    }

    dlss_host_teardown(0);

    _snprintf(host_exe, sizeof(host_exe), "%s\\sm5dlss_host64.exe", g_sm5_mod_dir);
    host_exe[sizeof(host_exe) - 1] = '\0';

    if (GetFileAttributesA(host_exe) == INVALID_FILE_ATTRIBUTES) {
        g_host_failed = 1;
        SM5_LOGW("dlss", "%s not found; falling back to passthrough", host_exe);
        return 0;
    }

    pid = GetCurrentProcessId();
    _snprintf(shm_name,  sizeof(shm_name),  "Local\\SM5_DLSS_SHM_%lu",  (unsigned long)pid);
    _snprintf(req_name,  sizeof(req_name),  "Local\\SM5_DLSS_REQ_%lu",  (unsigned long)pid);
    _snprintf(done_name, sizeof(done_name), "Local\\SM5_DLSS_DONE_%lu", (unsigned long)pid);
    shm_name[sizeof(shm_name) - 1]   = '\0';
    req_name[sizeof(req_name) - 1]   = '\0';
    done_name[sizeof(done_name) - 1] = '\0';

    g_ipc_map      = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                        0, sizeof(sm5_dlss_ipc_shm_t), shm_name);
    g_ipc_evt_req  = CreateEventA(NULL, FALSE, FALSE, req_name);
    g_ipc_evt_done = CreateEventA(NULL, FALSE, FALSE, done_name);
    if (!g_ipc_map || !g_ipc_evt_req || !g_ipc_evt_done) {
        SM5_LOGE("dlss", "CreateFileMapping/CreateEvent failed (%lu)", (unsigned long)GetLastError());
        dlss_host_teardown(0);
        g_host_failed = 1;
        return 0;
    }

    g_ipc_shm = (sm5_dlss_ipc_shm_t *)MapViewOfFile(g_ipc_map, FILE_MAP_ALL_ACCESS,
                                                    0, 0, sizeof(sm5_dlss_ipc_shm_t));
    if (!g_ipc_shm) {
        SM5_LOGE("dlss", "MapViewOfFile failed (%lu)", (unsigned long)GetLastError());
        dlss_host_teardown(0);
        g_host_failed = 1;
        return 0;
    }

    memset(g_ipc_shm, 0, sizeof(*g_ipc_shm));
    g_ipc_shm->magic      = SM5_DLSS_IPC_MAGIC;
    g_ipc_shm->version    = SM5_DLSS_IPC_VERSION;
    g_ipc_shm->parent_pid = (uint32_t)pid;
    g_ipc_shm->luid_low   = g_cfg.stat_luid_lo;
    g_ipc_shm->luid_high  = g_cfg.stat_luid_hi;

    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));
    _snprintf(cmd_line, sizeof(cmd_line), "\"%s\" --pid %lu", host_exe, (unsigned long)pid);
    cmd_line[sizeof(cmd_line) - 1] = '\0';

    if (!CreateProcessA(host_exe, cmd_line, NULL, NULL, FALSE,
                        CREATE_NO_WINDOW, NULL, g_sm5_mod_dir, &si, &pi)) {
        SM5_LOGE("dlss", "CreateProcess(%s) failed (%lu)", host_exe, (unsigned long)GetLastError());
        dlss_host_teardown(0);
        g_host_failed = 1;
        return 0;
    }
    CloseHandle(pi.hThread);
    g_host_proc         = pi.hProcess;
    g_cfg.stat_host_pid = (uint32_t)pi.dwProcessId;

    /* Initialize D3D11 device + NGX core on matching adapter LUID (up to 10s for first-time NGX load) */
    if (!dlss_host_call(SM5_DLSS_CMD_INIT_DEVICE, 10000u) ||
        g_ipc_shm->status != 0 || !g_ipc_shm->ngx_available) {
        SM5_LOGW("dlss", "host64 INIT_DEVICE failed (status=%d ngx_avail=%u init=0x%08X msg='%s'); passthrough fallback",
                 g_ipc_shm ? g_ipc_shm->status : -99,
                 g_ipc_shm ? g_ipc_shm->ngx_available : 0u,
                 g_ipc_shm ? g_ipc_shm->ngx_init_result : 0u,
                 g_ipc_shm ? g_ipc_shm->last_msg : "?");
        dlss_host_teardown(1);
        g_host_failed = 1;
        return 0;
    }

    g_host_inited            = 1;
    g_cfg.stat_host_alive    = 1;
    g_cfg.stat_ngx_available = (int32_t)g_ipc_shm->ngx_available;
    SM5_LOGI("dlss", "host64 ready pid=%lu adapter='%s' NGX=0x%08X avail=%u",
             (unsigned long)g_cfg.stat_host_pid,
             g_ipc_shm->adapter_name,
             (unsigned)g_ipc_shm->ngx_init_result,
             (unsigned)g_ipc_shm->ngx_available);
    return 1;
}

/* ---- Runtime D3D9Ex + Adapter LUID Probe ---- */

static void dlss_probe_d3d9ex(void *ksg_dev)
{
    IUnknown *d3d9;
    IDirect3D9Ex *d3d9ex = NULL;
    LUID luid;

    if (g_d3d9ex_probed || !sm5_is_valid_ptr(ksg_dev))
        return;
    g_d3d9ex_probed = 1;

    d3d9 = *(IUnknown * const *)((const char *)ksg_dev + SM5_OFF_DX9DEV_D3D9);
    if (!sm5_is_valid_ptr(d3d9))
        return;

    if (SUCCEEDED(d3d9->lpVtbl->QueryInterface(d3d9, &k_IID_IDirect3D9Ex, (void **)&d3d9ex)) &&
        d3d9ex != NULL) {
        g_cfg.stat_d3d9ex = 1;
        memset(&luid, 0, sizeof(luid));
        if (SUCCEEDED(d3d9ex->lpVtbl->GetAdapterLUID(d3d9ex, 0, &luid))) {
            g_cfg.stat_luid_lo = (uint32_t)luid.LowPart;
            g_cfg.stat_luid_hi = (int32_t)luid.HighPart;
        }
        d3d9ex->lpVtbl->Release(d3d9ex);
        SM5_LOGI("dlss", "D3D9Ex active, adapter LUID=%08lX:%08lX",
                 (unsigned long)g_cfg.stat_luid_hi, (unsigned long)g_cfg.stat_luid_lo);
    } else {
        g_cfg.stat_d3d9ex = 0;
        SM5_LOGW("dlss", "IDirect3D9Ex not detected; NGX disabled, using passthrough");
    }
}

/* ---- Super Resolution Dimension Calculation ---- */

static void dlss_compute_target_res(int dw, int dh, int *out_rw, int *out_rh, uint32_t *out_pq)
{
    int mode = g_cfg.mode;
    int rw = dw, rh = dh;
    uint32_t pq = SM5_DLSS_PQ_DLAA;

    if (mode == DLSS_MODE_QUALITY) {
        rw = ((dw * 2 + 1) / 3) & ~1;
        rh = ((dh * 2 + 1) / 3) & ~1;
        pq = SM5_DLSS_PQ_MAX_QUALITY;
    } else if (mode == DLSS_MODE_BALANCED) {
        rw = ((int)((float)dw * 0.58f + 0.5f)) & ~1;
        rh = ((int)((float)dh * 0.58f + 0.5f)) & ~1;
        pq = SM5_DLSS_PQ_BALANCED;
    } else if (mode == DLSS_MODE_PERFORMANCE) {
        rw = (dw / 2) & ~1;
        rh = (dh / 2) & ~1;
        pq = SM5_DLSS_PQ_MAX_PERF;
    } else if (mode == DLSS_MODE_CUSTOM) {
        float sc = g_cfg.custom_scale;
        if (sc < 0.333f) sc = 0.333f;
        if (sc > 1.000f) sc = 1.000f;
        if (sc >= 0.995f) {
            rw = dw; rh = dh; pq = SM5_DLSS_PQ_DLAA;
        } else {
            rw = ((int)((float)dw * sc + 0.5f)) & ~1;
            rh = ((int)((float)dh * sc + 0.5f)) & ~1;
            if (sc >= 0.62f)      pq = SM5_DLSS_PQ_MAX_QUALITY;
            else if (sc >= 0.54f) pq = SM5_DLSS_PQ_BALANCED;
            else if (sc >= 0.42f) pq = SM5_DLSS_PQ_MAX_PERF;
            else                  pq = SM5_DLSS_PQ_ULTRA_PERF;
        }
    }

    if (rw < 64) rw = 64;
    if (rh < 64) rh = 64;
    if (rw > dw) rw = dw;
    if (rh > dh) rh = dh;
    if (rw == dw && rh == dh)
        pq = SM5_DLSS_PQ_DLAA;

    *out_rw = rw;
    *out_rh = rh;
    *out_pq = pq;
}

int gfx_dlss_get_expected_render_dim(int disp_w, int disp_h, int *out_rw, int *out_rh)
{
    int rw = disp_w, rh = disp_h;
    uint32_t pq = 0u;

    if (!g_dlss_active || !g_cfg.live_enable || disp_w <= 0 || disp_h <= 0)
        return 0;
    dlss_compute_target_res(disp_w, disp_h, &rw, &rh, &pq);
    if (out_rw) *out_rw = rw;
    if (out_rh) *out_rh = rh;
    return 1;
}

/* ---- Scene-Pipe StretchRect Adaptation (SR heat-shimmer & FP16 -> LDR blit) ---- */

static int dlss_stretch_rect_c(void *ksg_dev, int n_rt_index, const RECT *p_src_rect,
                               void *p_dst_wrap, const RECT *p_dst_rect)
{
    uint32_t *rt_stack;
    void *src_wrap = NULL;
    IDirect3DDevice9 *rawdev;
    IDirect3DSurface9 *src_surf = NULL;
    IDirect3DSurface9 *dst_surf = NULL;
    RECT sr, dr;
    const RECT *use_sr = p_src_rect;
    const RECT *use_dr = p_dst_rect;
    D3DTEXTUREFILTERTYPE flt = D3DTEXF_POINT;

    if (!sm5_is_valid_ptr(ksg_dev) || !sm5_is_valid_ptr(p_dst_wrap))
        return (int)E_INVALIDARG;

    rt_stack = *(uint32_t * const *)((const char *)ksg_dev + SM5_OFF_DX9DEV_RT_STACK);
    if (sm5_is_valid_ptr(rt_stack) && n_rt_index >= 0 && n_rt_index < (int)rt_stack[1])
        src_wrap = (void *)(uintptr_t)rt_stack[n_rt_index + 3];

    if (*(const uint32_t *)((const char *)ksg_dev + SM5_OFF_DX9DEV_DRAW_PENDING) != 0u &&
        g_va.gfx.fn_flush_prim_batch)
        ((pfn_dlss_flush_batch_t)g_va.gfx.fn_flush_prim_batch)(ksg_dev);

    rawdev   = *(IDirect3DDevice9 * const *)((const char *)ksg_dev + SM5_OFF_DX9DEV_ID3DDEV);
    src_surf = sm5_is_valid_ptr(src_wrap)
               ? *(IDirect3DSurface9 * const *)((const char *)src_wrap + SM5_OFF_SURFWRAP_RAW)
               : NULL;
    dst_surf = *(IDirect3DSurface9 * const *)((const char *)p_dst_wrap + SM5_OFF_SURFWRAP_RAW);
    if (!sm5_is_valid_ptr(rawdev) || !sm5_is_valid_ptr(src_surf) || !sm5_is_valid_ptr(dst_surf))
        return (int)E_INVALIDARG;

    if ((src_surf == g_color_surf[0] || src_surf == g_color_surf[1]) &&
        g_sr_cur_rw > 0 && g_sr_cur_dw > g_sr_cur_rw) {
        int dst_w = *(const int *)((const char *)p_dst_wrap + SM5_OFF_SURFWRAP_W);
        int dst_h = *(const int *)((const char *)p_dst_wrap + SM5_OFF_SURFWRAP_H);

        if (p_src_rect) {
            sr = *p_src_rect;
            if (sr.right > g_sr_cur_rw || sr.bottom > g_sr_cur_rh) {
                sr.left   = (LONG)(((int64_t)sr.left   * g_sr_cur_rw) / g_sr_cur_dw);
                sr.top    = (LONG)(((int64_t)sr.top    * g_sr_cur_rh) / g_sr_cur_dh);
                sr.right  = (LONG)(((int64_t)sr.right  * g_sr_cur_rw) / g_sr_cur_dw);
                sr.bottom = (LONG)(((int64_t)sr.bottom * g_sr_cur_rh) / g_sr_cur_dh);
            }
            if (sr.left < 0) sr.left = 0;
            if (sr.top  < 0) sr.top  = 0;
            if (sr.right  > g_sr_cur_rw) sr.right  = g_sr_cur_rw;
            if (sr.bottom > g_sr_cur_rh) sr.bottom = g_sr_cur_rh;
            if (sr.right  <= sr.left) sr.right  = sr.left + 1;
            if (sr.bottom <= sr.top)  sr.bottom = sr.top  + 1;
            use_sr = &sr;
        }
        if (p_dst_rect && dst_w == g_sr_cur_dw && dst_h == g_sr_cur_dh) {
            dr = *p_dst_rect;
            if (dr.left == 0 && dr.top == 0 && dr.right == g_sr_cur_rw && dr.bottom == g_sr_cur_rh) {
                dr.right  = dst_w;
                dr.bottom = dst_h;
            }
            if (dr.left < 0) dr.left = 0;
            if (dr.top  < 0) dr.top  = 0;
            if (dr.right  > dst_w) dr.right  = dst_w;
            if (dr.bottom > dst_h) dr.bottom = dst_h;
            use_dr = &dr;
        }
        flt = D3DTEXF_LINEAR;
        g_cfg.stat_sr_stretch_cnt++;
    }

    if (g_color_is_fp16 && (src_surf == g_color_surf[0] || src_surf == g_color_surf[1])) {
        IDirect3DTexture9 *src_tex = (src_surf == g_color_surf[1]) ? g_color_tex[1] : g_color_tex[0];
        int dst_w = *(const int *)((const char *)p_dst_wrap + SM5_OFF_SURFWRAP_W);
        int dst_h = *(const int *)((const char *)p_dst_wrap + SM5_OFF_SURFWRAP_H);
        if (src_tex && dst_w > 0 && dst_h > 0 &&
            gfx_hdr_blit_to_ldr(rawdev, src_tex, g_res_rw, g_res_rh, use_sr,
                                dst_surf, dst_w, dst_h, use_dr,
                                (flt == D3DTEXF_LINEAR || g_res_rw != dst_w) ? 1 : 0)) {
            return 0; /* S_OK */
        }
    }

    return (int)rawdev->lpVtbl->StretchRect(rawdev, src_surf, use_sr, dst_surf, use_dr, flt);
}

/* ---- Async Dual-Slot Relay State Machine ---- */

static void dlss_pipe_reset_state(void)
{
    dlss_pipe_drain_inflight();
    g_pipe_primed         = 0;
    g_pipe_has_out0       = 0;
    g_pipe_out0_sr        = 0;
    g_pipe_prev_slot      = 0;
    g_pipe_inflight_slot  = 0;
    g_pipe_collected      = 0;
    g_pipe_collect_ok     = 0;
    g_pipe_collect_slot   = 0;
    g_pipe_collect_ipc_us = 0u;
    g_endscene_q_issued   = 0;
}

static void dlss_pipe_collect_early(void)
{
    LARGE_INTEGER t0, t1;
    DWORD w_res;

    if (!g_pipe_inflight || g_pipe_collected)
        return;

    QueryPerformanceCounter(&t0);
    w_res = (g_ipc_evt_done && dlss_host_is_alive())
                ? dlss_wait_host_done(2000u)
                : WAIT_FAILED;
    g_pipe_inflight = 0;
    QueryPerformanceCounter(&t1);

    g_pipe_collected      = 1;
    g_pipe_collect_slot   = g_pipe_inflight_slot;
    g_pipe_collect_ok     = (w_res == WAIT_OBJECT_0 && g_ipc_shm && g_ipc_shm->status == 0) ? 1 : 0;
    g_pipe_collect_ipc_us = (g_qpc_freq.QuadPart > 0)
        ? (uint32_t)(((t1.QuadPart - t0.QuadPart) * 1000000LL) / g_qpc_freq.QuadPart)
        : 0u;
}

static int dlss_kick_async_host64(int wait_endscene)
{
    LARGE_INTEGER ts0, ts1;
    IDirect3DQuery9 *wait_q;
    int prev_slot;

    if (!g_pipe_primed || g_pipe_inflight || g_pipe_collected)
        return (g_pipe_inflight || g_pipe_collected) ? 1 : 0;
    if (!g_ipc_shm || !g_ipc_evt_req || !g_ipc_evt_done || !dlss_host_is_alive()) {
        dlss_host_teardown(0);
        g_host_failed = 1;
        dlss_pipe_reset_state();
        return 0;
    }

    prev_slot = g_pipe_prev_slot;
    wait_q = (wait_endscene && g_endscene_query && g_endscene_q_issued)
                 ? g_endscene_query
                 : g_event_query[prev_slot];
    g_endscene_q_issued = 0;

    QueryPerformanceCounter(&ts0);
    if (wait_q) {
        if (wait_q->lpVtbl->GetData(wait_q, NULL, 0u, D3DGETDATA_FLUSH) == S_FALSE) {
            while (wait_q->lpVtbl->GetData(wait_q, NULL, 0u, 0u) == S_FALSE)
                YieldProcessor();
        }
    }
    QueryPerformanceCounter(&ts1);
    if (g_qpc_freq.QuadPart > 0) {
        g_cfg.stat_d3d9_sync_us =
            (uint32_t)(((ts1.QuadPart - ts0.QuadPart) * 1000000LL) / g_qpc_freq.QuadPart);
    }

    g_ipc_shm->frame_index = g_pipe_prev_meta.frame_index;
    g_ipc_shm->sync_mode   = 1u; /* host64 MUST EventQuery-flush T_out[prev] before SetEvent(done) */
    g_ipc_shm->frame_flags = g_pipe_prev_meta.frame_flags;
    g_ipc_shm->slot        = (uint32_t)prev_slot;
    g_ipc_shm->jitter_x    = g_pipe_prev_meta.jitter_x;
    g_ipc_shm->jitter_y    = g_pipe_prev_meta.jitter_y;
    g_ipc_shm->mv_scale_x  = 1.0f;
    g_ipc_shm->mv_scale_y  = 1.0f;
    if (g_pipe_prev_meta.have_cam) {
        memcpy(g_ipc_shm->cur_view,  g_pipe_prev_meta.cur_view,  64);
        memcpy(g_ipc_shm->cur_proj,  g_pipe_prev_meta.cur_proj,  64);
        memcpy(g_ipc_shm->cur_vp,    g_pipe_prev_meta.cur_vp,    64);
        memcpy(g_ipc_shm->prev_view, g_pipe_prev_meta.prev_view, 64);
        memcpy(g_ipc_shm->prev_proj, g_pipe_prev_meta.prev_proj, 64);
        memcpy(g_ipc_shm->prev_vp,   g_pipe_prev_meta.prev_vp,   64);
    }
    g_ipc_shm->cmd = SM5_DLSS_CMD_RUN_FRAME;
    MemoryBarrier();
    SetEvent(g_ipc_evt_req);
    g_pipe_inflight      = 1;
    g_pipe_inflight_slot = prev_slot;
    return 1;
}

static void __attribute__((used, noinline, force_align_arg_pointer))
dlss_pre_endscene_c(void)
{
    int tb, sm;
    if (!g_dlss_active || !g_cfg.live_enable)
        return;
    sm = g_cfg.sync_mode;
    if ((sm == 6 || sm == 7 || sm == 8) &&
        g_pipe_primed && !g_pipe_inflight && !g_pipe_collected && g_endscene_query) {
        g_endscene_query->lpVtbl->Issue(g_endscene_query, D3DISSUE_END);
        g_endscene_q_issued = 1;
    }
    if (!g_cfg.profile_gpu)
        return;
    tb = g_ts_bank;
    if (g_ts_open[tb] && g_ts_q[tb][9]) {
        g_ts_q[tb][9]->lpVtbl->Issue(g_ts_q[tb][9], D3DISSUE_END);
        g_ts_es_valid[tb] = 1;
    }
}

static void __attribute__((used, noinline, force_align_arg_pointer))
dlss_post_endscene_c(void)
{
    int sm;
    if (!g_dlss_active || !g_cfg.live_enable)
        return;
    sm = g_cfg.sync_mode;
    if ((sm == 3 || sm == 5 || sm == 9) && g_pipe_primed && !g_pipe_inflight && !g_pipe_collected)
        dlss_kick_async_host64(0);
    else if ((sm == 6 || sm == 7 || sm == 8) && g_pipe_primed && !g_pipe_inflight && !g_pipe_collected)
        dlss_kick_async_host64(1);
}

/* d3d_hub PresentFrame boundary callbacks (eliminates direct 0x687CB5 hook) */
static void dlss_hub_on_pre_present(void *ksg_dev)
{
    int sm;
    (void)ksg_dev;
    if (!g_dlss_active || !g_cfg.live_enable)
        return;
    sm = g_cfg.sync_mode;
    if ((sm == 8 || sm == 9) && g_pipe_inflight && !g_pipe_collected)
        dlss_pipe_collect_early();
}

static void dlss_hub_on_post_present(void *ksg_dev)
{
    (void)ksg_dev;
    if (!g_dlss_active || !g_cfg.live_enable)
        return;
    if (g_cfg.sync_mode == 4 && g_pipe_primed && !g_pipe_inflight && !g_pipe_collected)
        dlss_kick_async_host64(0);
}

/* Optional shadow-pass observer callbacks registered with shadow_cascade */
static void dlss_on_shadow_begin(void)
{
    int tb, sm;
    if (!g_dlss_active || !g_cfg.live_enable)
        return;
    sm = g_cfg.sync_mode;
    if ((sm == 5 || sm == 6 || sm == 8 || sm == 9) && g_pipe_inflight && !g_pipe_collected)
        dlss_pipe_collect_early();
    if (!g_cfg.profile_gpu)
        return;
    tb = g_ts_bank;
    if (!g_ts_disj_q[tb] || !g_ts_q[tb][7])
        return;
    if (!g_ts_open[tb]) {
        g_ts_disj_q[tb]->lpVtbl->Issue(g_ts_disj_q[tb], D3DISSUE_BEGIN);
        if (g_ts_freq_q)
            g_ts_freq_q->lpVtbl->Issue(g_ts_freq_q, D3DISSUE_END);
        g_ts_open[tb] = 1;
    }
    g_ts_q[tb][7]->lpVtbl->Issue(g_ts_q[tb][7], D3DISSUE_END);
    g_ts_sh_valid[tb] = 1;
}

static void dlss_on_shadow_end(void)
{
    int tb;
    if (!g_dlss_active || !g_cfg.live_enable || !g_cfg.profile_gpu)
        return;
    tb = g_ts_bank;
    if (g_ts_sh_valid[tb] == 1 && g_ts_q[tb][8]) {
        g_ts_q[tb][8]->lpVtbl->Issue(g_ts_q[tb][8], D3DISSUE_END);
        g_ts_sh_valid[tb] = 2;
    }
}

static void dlss_apply_d3d9_gpu_prio(IDirect3DDevice9 *dev)
{
    int want = g_cfg.d3d9_gpu_prio;
    if (!dev || !g_cfg.stat_d3d9ex)
        return;
    if (want < -7) want = -7;
    if (want >  7) want =  7;
    if (want == g_applied_gpu_prio)
        return;
    {
        IDirect3DDevice9Ex *devex = NULL;
        if (SUCCEEDED(dev->lpVtbl->QueryInterface(dev, &k_IID_IDirect3DDevice9Ex, (void **)&devex)) && devex) {
            HRESULT hr = devex->lpVtbl->SetGPUThreadPriority(devex, want);
            SM5_LOGI("dlss", "IDirect3DDevice9Ex::SetGPUThreadPriority(%+d) => 0x%08lX",
                     want, (unsigned long)hr);
            devex->lpVtbl->Release(devex);
        }
        g_applied_gpu_prio = want;
    }
}

static void dlss_apply_max_frame_latency(IDirect3DDevice9 *dev)
{
    int want = g_cfg.max_frame_latency;
    if (!dev || !g_cfg.stat_d3d9ex || want <= 0)
        return;
    if (want > 16) want = 16;
    if (want == g_applied_max_lat)
        return;
    {
        IDirect3DDevice9Ex *devex = NULL;
        if (SUCCEEDED(dev->lpVtbl->QueryInterface(dev, &k_IID_IDirect3DDevice9Ex, (void **)&devex)) && devex) {
            HRESULT hr = devex->lpVtbl->SetMaximumFrameLatency(devex, (UINT)want);
            SM5_LOGI("dlss", "IDirect3DDevice9Ex::SetMaximumFrameLatency(%d) => 0x%08lX",
                     want, (unsigned long)hr);
            devex->lpVtbl->Release(devex);
        }
        g_applied_max_lat = want;
    }
}

/* ---- Resource Lifecycle Management ---- */

static void dlss_release_resources(const char *reason, int full_release)
{
    int s;
    int had_any = (g_color_surf[0] || g_color_tex[0] || g_depth_surf[0] || g_depth_tex[0] ||
                   g_out_surf[0] || g_out_tex[0] || g_mv_dyn_surf[0] || g_mv_dyn_tex[0] ||
                   g_ds_lowres_surf[0] || g_ds_lowres_tex[0] ||
                   (full_release && (g_depth_vs || g_depth_ps || g_depth_up_ps ||
                                     g_depth_vdecl || g_event_query[0]))) ? 1 : 0;
    int was_shared = g_res_is_shared;

    g_sr_in_view    = 0u;
    g_hdr_in_view   = 0u;
    g_color_is_fp16 = 0;
    dlss_pipe_reset_state();
    gfx_vel_m1_release_device(full_release);

    /* Always release 32-bit D3D9Ex shared handles BEFORE asking host64 to release D3D11 textures */
    for (s = 0; s < (int)SM5_DLSS_RING_SLOTS; ++s) {
        dlss_safe_release((void **)&g_ds_lowres_surf[s]);
        dlss_safe_release((void **)&g_ds_lowres_tex[s]);
        dlss_safe_release((void **)&g_mv_dyn_surf[s]);
        dlss_safe_release((void **)&g_mv_dyn_tex[s]);
        dlss_safe_release((void **)&g_out_surf[s]);
        dlss_safe_release((void **)&g_out_tex[s]);
        dlss_safe_release((void **)&g_color_surf[s]);
        dlss_safe_release((void **)&g_color_tex[s]);
        dlss_safe_release((void **)&g_depth_surf[s]);
        dlss_safe_release((void **)&g_depth_tex[s]);
    }

    if (was_shared && g_host_inited && dlss_host_is_alive())
        dlss_host_call(SM5_DLSS_CMD_RELEASE_PIPELINE, 2000u);

    if (full_release) {
        int b, k;
        for (s = 0; s < (int)SM5_DLSS_RING_SLOTS; ++s)
            dlss_safe_release((void **)&g_event_query[s]);
        dlss_safe_release((void **)&g_flush_query);
        dlss_safe_release((void **)&g_endscene_query);
        g_endscene_q_issued = 0;
        dlss_safe_release((void **)&g_ts_freq_q);
        for (b = 0; b < 2; ++b) {
            dlss_safe_release((void **)&g_ts_disj_q[b]);
            for (k = 0; k < 10; ++k)
                dlss_safe_release((void **)&g_ts_q[b][k]);
            g_ts_valid[b]    = 0;
            g_ts_open[b]     = 0;
            g_ts_sh_valid[b] = 0;
            g_ts_es_valid[b] = 0;
        }
        g_ts_prev_blit     = 0ull;
        g_applied_gpu_prio = 999;
        g_applied_max_lat  = 0;
        dlss_safe_release((void **)&g_depth_vs);
        dlss_safe_release((void **)&g_depth_ps);
        dlss_safe_release((void **)&g_depth_up_ps);
        dlss_safe_release((void **)&g_depth_vdecl);
        g_res_owner_dev = NULL;
        g_d3d9ex_probed = 0;
    }

    g_res_dw        = 0;
    g_res_dh        = 0;
    g_res_rw        = 0;
    g_res_rh        = 0;
    g_res_is_shared = 0;
    g_res_logged    = 0;
    g_need_reset    = 1;
    g_reset_pending |= DLSS_RST_LIFECYCLE;
    g_has_prev_cam  = 0;
    g_cfg.stat_active   = 0;
    g_cfg.stat_rt_w     = 0;
    g_cfg.stat_rt_h     = 0;
    g_cfg.stat_render_w = 0;
    g_cfg.stat_render_h = 0;
    g_cfg.stat_resets_lifecycle++;

    if (had_any) {
        SM5_LOGI("dlss", "Released resources (%s, full=%d, shared=%d, count=%u)",
                 reason ? reason : "?", full_release, was_shared, g_cfg.stat_resets_lifecycle);
    }
}

static int dlss_ensure_resources(void *ksg_dev, IDirect3DDevice9 *dev, int dw, int dh)
{
    HRESULT hr;
    int want_ngx    = (g_cfg.backend == DLSS_BACKEND_NVNGX && !g_host_failed) ? 1 : 0;
    int want_hdr    = gfx_hdr_want_fp16();
    int want_preset = dlss_preset_to_ngx(g_cfg.preset_idx);
    int want_mode   = g_cfg.mode;
    int rw = dw, rh = dh;
    uint32_t want_pq = SM5_DLSS_PQ_DLAA;
    D3DFORMAT col_fmt = want_hdr ? D3DFMT_A16B16G16R16F : D3DFMT_A8R8G8B8;
    const d3d_hub_orig_t *o;

    dlss_compute_target_res(dw, dh, &rw, &rh, &want_pq);

    if (g_res_owner_dev != dev) {
        dlss_release_resources("dev-changed", 1);
        g_res_owner_dev = dev;
    } else if (g_res_dw != dw || g_res_dh != dh) {
        dlss_release_resources("display-size-changed", 0);
    } else if (g_color_tex[0] && g_color_is_fp16 != want_hdr) {
        dlss_release_resources("hdr-format-changed", 0);
        g_reset_pending |= DLSS_RST_MODE_CHANGE;
    } else if (g_res_rw != rw || g_res_rh != rh || g_pipe_pq != want_pq || g_pipe_mode != want_mode) {
        dlss_release_resources("mode-scale-changed", 0);
        g_reset_pending |= DLSS_RST_MODE_CHANGE;
    } else if (g_res_is_shared && want_ngx && want_preset != g_pipe_preset) {
        dlss_release_resources("preset-changed", 0);
        g_reset_pending |= DLSS_RST_PRESET_CHANGE;
    } else if (!g_res_is_shared && want_ngx && g_cfg.stat_d3d9ex) {
        dlss_release_resources("upgrade-to-ngx", 0);
    }

    dlss_probe_d3d9ex(ksg_dev);
    if (!g_cfg.stat_d3d9ex)
        want_ngx = 0;

    d3d_hub_ensure_device(dev);
    o = d3d_hub_orig();

    /* 1. Depth-pack / depth-upsample shaders, vertex declaration & queries (once per device) */
    if (!g_depth_vdecl) {
        static const D3DVERTEXELEMENT9 decl_elems[3] = {
            { 0, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
            { 0, 8, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
            D3DDECL_END()
        };
        hr = dev->lpVtbl->CreateVertexDeclaration(dev, decl_elems, &g_depth_vdecl);
        if (FAILED(hr)) {
            g_cfg.stat_last_hr = (int32_t)hr;
            SM5_LOGE("dlss", "CreateVertexDeclaration failed hr=0x%08lX", (unsigned long)hr);
            return 0;
        }
    }
    if (!g_depth_vs) {
        hr = (o && o->CreateVS)
             ? o->CreateVS(dev, (const DWORD *)g_dlss_depth_vs_bc, (void **)&g_depth_vs)
             : dev->lpVtbl->CreateVertexShader(dev, (const DWORD *)g_dlss_depth_vs_bc, &g_depth_vs);
        if (FAILED(hr)) {
            g_cfg.stat_last_hr = (int32_t)hr;
            SM5_LOGE("dlss", "CreateVertexShader(depth) failed hr=0x%08lX", (unsigned long)hr);
            return 0;
        }
    }
    if (!g_depth_ps) {
        hr = (o && o->CreatePS)
             ? o->CreatePS(dev, (const DWORD *)g_dlss_depth_pack_ps_bc, (void **)&g_depth_ps)
             : dev->lpVtbl->CreatePixelShader(dev, (const DWORD *)g_dlss_depth_pack_ps_bc, &g_depth_ps);
        if (FAILED(hr)) {
            g_cfg.stat_last_hr = (int32_t)hr;
            SM5_LOGE("dlss", "CreatePixelShader(depth_pack) failed hr=0x%08lX", (unsigned long)hr);
            return 0;
        }
    }
    if (!g_depth_up_ps) {
        hr = (o && o->CreatePS)
             ? o->CreatePS(dev, (const DWORD *)g_dlss_depth_up_ps_bc, (void **)&g_depth_up_ps)
             : dev->lpVtbl->CreatePixelShader(dev, (const DWORD *)g_dlss_depth_up_ps_bc, &g_depth_up_ps);
        if (FAILED(hr)) {
            g_depth_up_ps = NULL;
            SM5_LOGW("dlss", "CreatePixelShader(depth_up) failed hr=0x%08lX", (unsigned long)hr);
        }
    }
    {
        int s;
        for (s = 0; s < (int)SM5_DLSS_RING_SLOTS; ++s) {
            if (!g_event_query[s]) {
                hr = dev->lpVtbl->CreateQuery(dev, D3DQUERYTYPE_EVENT, &g_event_query[s]);
                if (FAILED(hr)) {
                    g_event_query[s] = NULL;
                    SM5_LOGW("dlss", "CreateQuery(EVENT[%d]) failed hr=0x%08lX", s, (unsigned long)hr);
                }
            }
        }
    }
    if (!g_flush_query && FAILED(dev->lpVtbl->CreateQuery(dev, D3DQUERYTYPE_EVENT, &g_flush_query)))
        g_flush_query = NULL;
    if (!g_endscene_query && FAILED(dev->lpVtbl->CreateQuery(dev, D3DQUERYTYPE_EVENT, &g_endscene_query)))
        g_endscene_query = NULL;

    /* Allocate GPU timestamp queries lazily only when ProfileGpu=1 */
    if (g_cfg.profile_gpu && !g_ts_freq_q) {
        int b, k;
        if (SUCCEEDED(dev->lpVtbl->CreateQuery(dev, D3DQUERYTYPE_TIMESTAMPFREQ, &g_ts_freq_q))) {
            for (b = 0; b < 2; ++b) {
                dev->lpVtbl->CreateQuery(dev, D3DQUERYTYPE_TIMESTAMPDISJOINT, &g_ts_disj_q[b]);
                for (k = 0; k < 10; ++k)
                    dev->lpVtbl->CreateQuery(dev, D3DQUERYTYPE_TIMESTAMP, &g_ts_q[b][k]);
            }
        }
    }

    dlss_apply_d3d9_gpu_prio(dev);
    dlss_apply_max_frame_latency(dev);
    gfx_vel_m1_ensure_device(dev);

    /* 2. Reverse-owned dual-slot shared textures via 64-bit NGX host */
    if (!g_color_tex[0] && want_ngx) {
        if (dlss_host_ensure_started()) {
            g_ipc_shm->render_w     = (uint32_t)rw;
            g_ipc_shm->render_h     = (uint32_t)rh;
            g_ipc_shm->display_w    = (uint32_t)dw;
            g_ipc_shm->display_h    = (uint32_t)dh;
            g_ipc_shm->perf_quality = want_pq;
            g_ipc_shm->preset       = (uint32_t)(want_preset >= 0 ? want_preset : 0);
            g_ipc_shm->create_flags = SM5_DLSS_CREATE_MV_DYN | (want_hdr ? SM5_DLSS_CREATE_HDR_FP16 : 0u);

            if (dlss_host_call(SM5_DLSS_CMD_SETUP_PIPELINE, 10000u) && g_ipc_shm->status == 0 &&
                g_ipc_shm->h_color[0] != 0u && g_ipc_shm->h_depth[0] != 0u && g_ipc_shm->h_out[0] != 0u &&
                g_ipc_shm->h_color[1] != 0u && g_ipc_shm->h_depth[1] != 0u && g_ipc_shm->h_out[1] != 0u) {
                int s, all_ok = 1;
                for (s = 0; s < (int)SM5_DLSS_RING_SLOTS; ++s) {
                    HANDLE hCol = (HANDLE)(uintptr_t)g_ipc_shm->h_color[s];
                    HANDLE hDep = (HANDLE)(uintptr_t)g_ipc_shm->h_depth[s];
                    HANDLE hOut = (HANDLE)(uintptr_t)g_ipc_shm->h_out[s];
                    HRESULT h1, h2, h3;

                    h1 = dev->lpVtbl->CreateTexture(dev, (UINT)rw, (UINT)rh, 1u,
                        D3DUSAGE_RENDERTARGET, col_fmt, D3DPOOL_DEFAULT, &g_color_tex[s], &hCol);
                    h2 = dev->lpVtbl->CreateTexture(dev, (UINT)rw, (UINT)rh, 1u,
                        D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_depth_tex[s], &hDep);
                    h3 = dev->lpVtbl->CreateTexture(dev, (UINT)dw, (UINT)dh, 1u,
                        D3DUSAGE_RENDERTARGET, col_fmt, D3DPOOL_DEFAULT, &g_out_tex[s], &hOut);

                    if (SUCCEEDED(h1) && SUCCEEDED(h2) && SUCCEEDED(h3) &&
                        g_color_tex[s] && g_depth_tex[s] && g_out_tex[s]) {
                        g_color_tex[s]->lpVtbl->GetSurfaceLevel(g_color_tex[s], 0u, &g_color_surf[s]);
                        g_depth_tex[s]->lpVtbl->GetSurfaceLevel(g_depth_tex[s], 0u, &g_depth_surf[s]);
                        g_out_tex[s]->lpVtbl->GetSurfaceLevel(g_out_tex[s], 0u, &g_out_surf[s]);
                        if (!g_color_surf[s] || !g_depth_surf[s] || !g_out_surf[s]) {
                            all_ok = 0;
                            break;
                        }
                        if (g_ipc_shm->h_mv_dyn[s] != 0u) {
                            HANDLE hMv = (HANDLE)(uintptr_t)g_ipc_shm->h_mv_dyn[s];
                            HRESULT h4 = dev->lpVtbl->CreateTexture(dev, (UINT)rw, (UINT)rh, 1u,
                                D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT,
                                &g_mv_dyn_tex[s], &hMv);
                            if (SUCCEEDED(h4) && g_mv_dyn_tex[s]) {
                                g_mv_dyn_tex[s]->lpVtbl->GetSurfaceLevel(g_mv_dyn_tex[s], 0u, &g_mv_dyn_surf[s]);
                            } else {
                                SM5_LOGW("dlss", "Open shared T_mv_dyn[%d] failed hr=0x%08lX; M0-only",
                                         s, (unsigned long)h4);
                                dlss_safe_release((void **)&g_mv_dyn_tex[s]);
                            }
                        }
                    } else {
                        SM5_LOGW("dlss", "D3D9Ex open shared handles[%d] failed (%08lX/%08lX/%08lX); passthrough fallback",
                                 s, (unsigned long)h1, (unsigned long)h2, (unsigned long)h3);
                        g_cfg.stat_last_hr = (int32_t)(FAILED(h1) ? h1 : (FAILED(h2) ? h2 : h3));
                        all_ok = 0;
                        break;
                    }
                }

                if (all_ok) {
                    g_res_is_shared = 1;
                    g_pipe_preset   = want_preset;
                } else {
                    for (s = 0; s < (int)SM5_DLSS_RING_SLOTS; ++s) {
                        dlss_safe_release((void **)&g_mv_dyn_surf[s]);
                        dlss_safe_release((void **)&g_mv_dyn_tex[s]);
                        dlss_safe_release((void **)&g_out_surf[s]);
                        dlss_safe_release((void **)&g_out_tex[s]);
                        dlss_safe_release((void **)&g_color_surf[s]);
                        dlss_safe_release((void **)&g_color_tex[s]);
                        dlss_safe_release((void **)&g_depth_surf[s]);
                        dlss_safe_release((void **)&g_depth_tex[s]);
                    }
                    dlss_host_call(SM5_DLSS_CMD_RELEASE_PIPELINE, 2000u);
                    dlss_host_teardown(1);
                    g_host_failed = 1;
                }
            } else {
                SM5_LOGW("dlss", "host64 SETUP_PIPELINE failed (status=%d msg='%s'); passthrough fallback",
                         g_ipc_shm ? g_ipc_shm->status : -99,
                         g_ipc_shm ? g_ipc_shm->last_msg : "?");
                dlss_host_teardown(1);
                g_host_failed = 1;
            }
        }
    }

    /* 3. Local passthrough fallback textures (slot 0) */
    if (!g_color_tex[0]) {
        hr = dev->lpVtbl->CreateTexture(dev, (UINT)rw, (UINT)rh, 1u,
                                        D3DUSAGE_RENDERTARGET, col_fmt, D3DPOOL_DEFAULT,
                                        &g_color_tex[0], NULL);
        if (FAILED(hr) || !g_color_tex[0]) {
            g_cfg.stat_last_hr = (int32_t)hr;
            SM5_LOGE("dlss", "CreateTexture(T_color %dx%d) failed hr=0x%08lX", rw, rh, (unsigned long)hr);
            return 0;
        }
        hr = g_color_tex[0]->lpVtbl->GetSurfaceLevel(g_color_tex[0], 0u, &g_color_surf[0]);
        if (FAILED(hr) || !g_color_surf[0]) {
            g_cfg.stat_last_hr = (int32_t)hr;
            dlss_safe_release((void **)&g_color_tex[0]);
            return 0;
        }
    }

    if (!g_depth_tex[0]) {
        hr = dev->lpVtbl->CreateTexture(dev, (UINT)rw, (UINT)rh, 1u,
                                        D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                                        &g_depth_tex[0], NULL);
        if (FAILED(hr) || !g_depth_tex[0]) {
            g_cfg.stat_last_hr = (int32_t)hr;
            SM5_LOGE("dlss", "CreateTexture(T_depth %dx%d) failed hr=0x%08lX", rw, rh, (unsigned long)hr);
            return 0;
        }
        hr = g_depth_tex[0]->lpVtbl->GetSurfaceLevel(g_depth_tex[0], 0u, &g_depth_surf[0]);
        if (FAILED(hr) || !g_depth_surf[0]) {
            g_cfg.stat_last_hr = (int32_t)hr;
            dlss_safe_release((void **)&g_depth_tex[0]);
            return 0;
        }
    }

    /* 4. SR low-res INTZ depth textures (2 slots when shared for async depth alignment) */
    if ((rw < dw || rh < dh) && !g_ds_lowres_tex[0]) {
        int s, n_ds = g_res_is_shared ? (int)SM5_DLSS_RING_SLOTS : 1;
        for (s = 0; s < n_ds; ++s) {
            hr = dev->lpVtbl->CreateTexture(dev, (UINT)rw, (UINT)rh, 1u,
                                            D3DUSAGE_DEPTHSTENCIL,
                                            (D3DFORMAT)MAKEFOURCC('I', 'N', 'T', 'Z'),
                                            D3DPOOL_DEFAULT, &g_ds_lowres_tex[s], NULL);
            if (FAILED(hr) || !g_ds_lowres_tex[s]) {
                g_cfg.stat_last_hr = (int32_t)hr;
                SM5_LOGW("dlss", "CreateTexture(DS_lowres[%d] INTZ %dx%d) failed hr=0x%08lX; falling back to DLAA",
                         s, rw, rh, (unsigned long)hr);
                g_cfg.mode = DLSS_MODE_DLAA;
                dlss_release_resources("intz-lowres-fail", 0);
                return 0;
            }
            hr = g_ds_lowres_tex[s]->lpVtbl->GetSurfaceLevel(g_ds_lowres_tex[s], 0u, &g_ds_lowres_surf[s]);
            if (FAILED(hr) || !g_ds_lowres_surf[s]) {
                g_cfg.stat_last_hr = (int32_t)hr;
                dlss_release_resources("intz-lowres-surf-fail", 0);
                return 0;
            }
        }
    }

    g_res_dw        = dw;
    g_res_dh        = dh;
    g_res_rw        = rw;
    g_res_rh        = rh;
    g_pipe_mode     = want_mode;
    g_pipe_pq       = want_pq;
    g_color_is_fp16 = want_hdr;
    g_cfg.stat_rt_w     = dw;
    g_cfg.stat_rt_h     = dh;
    g_cfg.stat_render_w = rw;
    g_cfg.stat_render_h = rh;
    g_cfg.stat_last_hr  = 0;

    if (!g_res_logged) {
        g_res_logged = 1;
        SM5_LOGI("dlss", "Pipeline ready %dx%d->%dx%d (mode=%s pq=%u shared=%d hdr=%d preset=%d slots=%d)",
                 rw, rh, dw, dh,
                 (want_mode >= 0 && want_mode < 5) ? k_mode_names[want_mode] : "?",
                 (unsigned)want_pq, g_res_is_shared, g_color_is_fp16, g_pipe_preset,
                 g_res_is_shared ? (int)SM5_DLSS_RING_SLOTS : 1);
    }
    return 1;
}

/* ---- Lossless 24-bit INTZ -> T_depth (A8R8G8B8) Fullscreen PS Pass ---- */

static int dlss_export_intz_depth(IDirect3DDevice9 *dev, IDirect3DBaseTexture9 *src_intz,
                                  IDirect3DSurface9 *dst_depth_surf, int w, int h)
{
    const d3d_hub_orig_t *o = d3d_hub_orig();
    D3DVIEWPORT9 saved_vp, pass_vp;
    IDirect3DVertexShader9 *saved_vs = NULL;
    IDirect3DPixelShader9 *saved_ps = NULL;
    IDirect3DVertexDeclaration9 *saved_vdecl = NULL;
    DWORD saved_fvf = 0;
    IDirect3DVertexBuffer9 *saved_vb0 = NULL;
    UINT saved_vb0_off = 0, saved_vb0_stride = 0;
    IDirect3DBaseTexture9 *saved_tex0 = NULL;
    DWORD saved_su = 0, saved_sv = 0, saved_mag = 0, saved_min = 0, saved_mip = 0, saved_srgbt = 0;
    DWORD saved_zen = 0, saved_zwr = 0, saved_at = 0, saved_cull = 0, saved_ab = 0;
    DWORD saved_sten = 0, saved_cw = 0, saved_scis = 0, saved_srgbw = 0;
    d3d_pfn_set_vs_t fn_setvs;
    d3d_pfn_set_ps_t fn_setps;
    d3d_pfn_set_rt_t fn_setrt;
    d3d_pfn_set_rs_t fn_setrs;
    d3d_pfn_set_tex_t fn_settex;
    d3d_pfn_set_ss_t fn_setss;
    d3d_pfn_set_vdecl_t fn_setvdecl;
    d3d_pfn_set_stream_t fn_setstream;
    float ox, oy;
    dlss_fs_vtx_t tri[3];
    HRESULT hr;
    LARGE_INTEGER t0, t1;

    if (!g_cfg.depth_export_enable || !dst_depth_surf || !g_depth_vs || !g_depth_ps || !g_depth_vdecl)
        return 0;

    if (!src_intz) {
        if (!g_nointz_logged) {
            g_nointz_logged = 1;
            SM5_LOGW("dlss", "INTZ depth texture is NULL; depth export skipped (ensure depth_intz active)");
        }
        return 0;
    }

    QueryPerformanceCounter(&t0);

    fn_setvs     = (o && o->SetVS)     ? o->SetVS     : (d3d_pfn_set_vs_t)dev->lpVtbl->SetVertexShader;
    fn_setps     = (o && o->SetPS)     ? o->SetPS     : (d3d_pfn_set_ps_t)dev->lpVtbl->SetPixelShader;
    fn_setrt     = (o && o->SetRT)     ? o->SetRT     : (d3d_pfn_set_rt_t)dev->lpVtbl->SetRenderTarget;
    fn_setrs     = (o && o->SetRS)     ? o->SetRS     : (d3d_pfn_set_rs_t)dev->lpVtbl->SetRenderState;
    fn_settex    = (o && o->SetTex)    ? o->SetTex    : (d3d_pfn_set_tex_t)dev->lpVtbl->SetTexture;
    fn_setss     = (o && o->SetSS)     ? o->SetSS     : (d3d_pfn_set_ss_t)dev->lpVtbl->SetSamplerState;
    fn_setvdecl  = (o && o->SetVDecl)  ? o->SetVDecl  : (d3d_pfn_set_vdecl_t)dev->lpVtbl->SetVertexDeclaration;
    fn_setstream = (o && o->SetStream) ? o->SetStream : (d3d_pfn_set_stream_t)dev->lpVtbl->SetStreamSource;

    memset(&saved_vp, 0, sizeof(saved_vp));
    dev->lpVtbl->GetViewport(dev, &saved_vp);
    dev->lpVtbl->GetVertexShader(dev, &saved_vs);
    dev->lpVtbl->GetPixelShader(dev, &saved_ps);
    dev->lpVtbl->GetVertexDeclaration(dev, &saved_vdecl);
    if (!saved_vdecl) dev->lpVtbl->GetFVF(dev, &saved_fvf);
    dev->lpVtbl->GetStreamSource(dev, 0u, &saved_vb0, &saved_vb0_off, &saved_vb0_stride);
    dev->lpVtbl->GetTexture(dev, 0u, &saved_tex0);

    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_ADDRESSU,    &saved_su);
    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_ADDRESSV,    &saved_sv);
    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_MAGFILTER,   &saved_mag);
    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_MINFILTER,   &saved_min);
    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_MIPFILTER,   &saved_mip);
    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_SRGBTEXTURE, &saved_srgbt);

    dev->lpVtbl->GetRenderState(dev, D3DRS_ZENABLE,           &saved_zen);
    dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE,      &saved_zwr);
    dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHATESTENABLE,   &saved_at);
    dev->lpVtbl->GetRenderState(dev, D3DRS_CULLMODE,          &saved_cull);
    dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE,  &saved_ab);
    dev->lpVtbl->GetRenderState(dev, D3DRS_STENCILENABLE,     &saved_sten);
    dev->lpVtbl->GetRenderState(dev, D3DRS_COLORWRITEENABLE,  &saved_cw);
    dev->lpVtbl->GetRenderState(dev, D3DRS_SCISSORTESTENABLE, &saved_scis);
    dev->lpVtbl->GetRenderState(dev, D3DRS_SRGBWRITEENABLE,   &saved_srgbw);

    /* Unbind DS FIRST before sampling INTZ texture as s0 */
    dev->lpVtbl->SetDepthStencilSurface(dev, NULL);
    fn_setrt(dev, 0u, dst_depth_surf);

    pass_vp.X = 0u; pass_vp.Y = 0u;
    pass_vp.Width = (DWORD)w; pass_vp.Height = (DWORD)h;
    pass_vp.MinZ = 0.0f; pass_vp.MaxZ = 1.0f;
    dev->lpVtbl->SetViewport(dev, &pass_vp);

    fn_setrs(dev, D3DRS_ZENABLE,           0u);
    fn_setrs(dev, D3DRS_ZWRITEENABLE,      0u);
    fn_setrs(dev, D3DRS_ALPHATESTENABLE,   0u);
    fn_setrs(dev, D3DRS_CULLMODE,          D3DCULL_NONE);
    fn_setrs(dev, D3DRS_ALPHABLENDENABLE,  0u);
    fn_setrs(dev, D3DRS_STENCILENABLE,     0u);
    fn_setrs(dev, D3DRS_COLORWRITEENABLE,  0x0Fu);
    fn_setrs(dev, D3DRS_SCISSORTESTENABLE, 0u);
    fn_setrs(dev, D3DRS_SRGBWRITEENABLE,   0u);

    fn_settex(dev, 0u, src_intz);
    fn_setss(dev, 0u, D3DSAMP_ADDRESSU,    D3DTADDRESS_CLAMP);
    fn_setss(dev, 0u, D3DSAMP_ADDRESSV,    D3DTADDRESS_CLAMP);
    fn_setss(dev, 0u, D3DSAMP_MAGFILTER,   D3DTEXF_POINT);
    fn_setss(dev, 0u, D3DSAMP_MINFILTER,   D3DTEXF_POINT);
    fn_setss(dev, 0u, D3DSAMP_MIPFILTER,   D3DTEXF_NONE);
    fn_setss(dev, 0u, D3DSAMP_SRGBTEXTURE, 0u);

    fn_setvdecl(dev, g_depth_vdecl);
    fn_setvs(dev, g_depth_vs);
    fn_setps(dev, g_depth_ps);

    ox = 1.0f / (float)w;
    oy = 1.0f / (float)h;
    tri[0].x = -1.0f - ox; tri[0].y =  1.0f + oy; tri[0].u = 0.0f; tri[0].v = 0.0f;
    tri[1].x =  3.0f - ox; tri[1].y =  1.0f + oy; tri[1].u = 2.0f; tri[1].v = 0.0f;
    tri[2].x = -1.0f - ox; tri[2].y = -3.0f + oy; tri[2].u = 0.0f; tri[2].v = 2.0f;

    hr = dev->lpVtbl->DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 1u, tri, sizeof(dlss_fs_vtx_t));
    if (FAILED(hr))
        g_cfg.stat_last_hr = (int32_t)hr;

    /* Unbind INTZ from s0 BEFORE caller rebinds DS */
    fn_settex(dev, 0u, saved_tex0);
    fn_setss(dev, 0u, D3DSAMP_ADDRESSU,    saved_su);
    fn_setss(dev, 0u, D3DSAMP_ADDRESSV,    saved_sv);
    fn_setss(dev, 0u, D3DSAMP_MAGFILTER,   saved_mag);
    fn_setss(dev, 0u, D3DSAMP_MINFILTER,   saved_min);
    fn_setss(dev, 0u, D3DSAMP_MIPFILTER,   saved_mip);
    fn_setss(dev, 0u, D3DSAMP_SRGBTEXTURE, saved_srgbt);

    fn_setvs(dev, saved_vs);
    fn_setps(dev, saved_ps);
    d3d_hub_invalidate_hw_shaders(0);
    if (saved_vdecl)
        fn_setvdecl(dev, saved_vdecl);
    else if (saved_fvf)
        dev->lpVtbl->SetFVF(dev, saved_fvf);
    fn_setstream(dev, 0u, saved_vb0, saved_vb0_off, saved_vb0_stride);

    fn_setrs(dev, D3DRS_ZENABLE,           saved_zen);
    fn_setrs(dev, D3DRS_ZWRITEENABLE,      saved_zwr);
    fn_setrs(dev, D3DRS_ALPHATESTENABLE,   saved_at);
    fn_setrs(dev, D3DRS_CULLMODE,          saved_cull);
    fn_setrs(dev, D3DRS_ALPHABLENDENABLE,  saved_ab);
    fn_setrs(dev, D3DRS_STENCILENABLE,     saved_sten);
    fn_setrs(dev, D3DRS_COLORWRITEENABLE,  saved_cw);
    fn_setrs(dev, D3DRS_SCISSORTESTENABLE, saved_scis);
    fn_setrs(dev, D3DRS_SRGBWRITEENABLE,   saved_srgbw);
    dev->lpVtbl->SetViewport(dev, &saved_vp);

    dlss_safe_release((void **)&saved_vs);
    dlss_safe_release((void **)&saved_ps);
    dlss_safe_release((void **)&saved_vdecl);
    dlss_safe_release((void **)&saved_vb0);
    dlss_safe_release((void **)&saved_tex0);

    QueryPerformanceCounter(&t1);
    if (g_qpc_freq.QuadPart > 0) {
        g_cfg.stat_depth_us =
            (uint32_t)(((t1.QuadPart - t0.QuadPart) * 1000000LL) / g_qpc_freq.QuadPart);
    }
    return SUCCEEDED(hr) ? 1 : 0;
}

/* ---- SR Depth Upsample: DS_lowres (rw x rh) -> orig RT[6] (dw x dh) ---- */

static void dlss_upsample_depth_to_rt6(IDirect3DDevice9 *dev,
                                       IDirect3DBaseTexture9 *src_lowres_intz,
                                       IDirect3DSurface9 *fullres_dummy_rt,
                                       IDirect3DSurface9 *dst_fullres_ds,
                                       int dw, int dh)
{
    const d3d_hub_orig_t *o = d3d_hub_orig();
    D3DVIEWPORT9 saved_vp, pass_vp;
    IDirect3DVertexShader9 *saved_vs = NULL;
    IDirect3DPixelShader9 *saved_ps = NULL;
    IDirect3DVertexDeclaration9 *saved_vdecl = NULL;
    DWORD saved_fvf = 0;
    IDirect3DVertexBuffer9 *saved_vb0 = NULL;
    UINT saved_vb0_off = 0, saved_vb0_stride = 0;
    IDirect3DBaseTexture9 *saved_tex0 = NULL;
    DWORD saved_su = 0, saved_sv = 0, saved_mag = 0, saved_min = 0, saved_mip = 0, saved_srgbt = 0;
    DWORD saved_zen = 0, saved_zwr = 0, saved_zfn = 0, saved_at = 0, saved_cull = 0, saved_ab = 0;
    DWORD saved_sten = 0, saved_cw = 0, saved_scis = 0, saved_dbias = 0, saved_sbias = 0;
    d3d_pfn_set_vs_t fn_setvs;
    d3d_pfn_set_ps_t fn_setps;
    d3d_pfn_set_rt_t fn_setrt;
    d3d_pfn_set_rs_t fn_setrs;
    d3d_pfn_set_tex_t fn_settex;
    d3d_pfn_set_ss_t fn_setss;
    d3d_pfn_set_vdecl_t fn_setvdecl;
    d3d_pfn_set_stream_t fn_setstream;
    float ox, oy;
    dlss_fs_vtx_t tri[3];
    LARGE_INTEGER t0, t1;

    if (!dev || !src_lowres_intz || !fullres_dummy_rt || !dst_fullres_ds ||
        !g_depth_vs || !g_depth_up_ps || !g_depth_vdecl)
        return;

    QueryPerformanceCounter(&t0);

    fn_setvs     = (o && o->SetVS)     ? o->SetVS     : (d3d_pfn_set_vs_t)dev->lpVtbl->SetVertexShader;
    fn_setps     = (o && o->SetPS)     ? o->SetPS     : (d3d_pfn_set_ps_t)dev->lpVtbl->SetPixelShader;
    fn_setrt     = (o && o->SetRT)     ? o->SetRT     : (d3d_pfn_set_rt_t)dev->lpVtbl->SetRenderTarget;
    fn_setrs     = (o && o->SetRS)     ? o->SetRS     : (d3d_pfn_set_rs_t)dev->lpVtbl->SetRenderState;
    fn_settex    = (o && o->SetTex)    ? o->SetTex    : (d3d_pfn_set_tex_t)dev->lpVtbl->SetTexture;
    fn_setss     = (o && o->SetSS)     ? o->SetSS     : (d3d_pfn_set_ss_t)dev->lpVtbl->SetSamplerState;
    fn_setvdecl  = (o && o->SetVDecl)  ? o->SetVDecl  : (d3d_pfn_set_vdecl_t)dev->lpVtbl->SetVertexDeclaration;
    fn_setstream = (o && o->SetStream) ? o->SetStream : (d3d_pfn_set_stream_t)dev->lpVtbl->SetStreamSource;

    memset(&saved_vp, 0, sizeof(saved_vp));
    dev->lpVtbl->GetViewport(dev, &saved_vp);
    dev->lpVtbl->GetVertexShader(dev, &saved_vs);
    dev->lpVtbl->GetPixelShader(dev, &saved_ps);
    dev->lpVtbl->GetVertexDeclaration(dev, &saved_vdecl);
    if (!saved_vdecl) dev->lpVtbl->GetFVF(dev, &saved_fvf);
    dev->lpVtbl->GetStreamSource(dev, 0u, &saved_vb0, &saved_vb0_off, &saved_vb0_stride);
    dev->lpVtbl->GetTexture(dev, 0u, &saved_tex0);

    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_ADDRESSU,    &saved_su);
    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_ADDRESSV,    &saved_sv);
    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_MAGFILTER,   &saved_mag);
    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_MINFILTER,   &saved_min);
    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_MIPFILTER,   &saved_mip);
    dev->lpVtbl->GetSamplerState(dev, 0u, D3DSAMP_SRGBTEXTURE, &saved_srgbt);

    dev->lpVtbl->GetRenderState(dev, D3DRS_ZENABLE,            &saved_zen);
    dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE,       &saved_zwr);
    dev->lpVtbl->GetRenderState(dev, D3DRS_ZFUNC,              &saved_zfn);
    dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHATESTENABLE,    &saved_at);
    dev->lpVtbl->GetRenderState(dev, D3DRS_CULLMODE,           &saved_cull);
    dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE,   &saved_ab);
    dev->lpVtbl->GetRenderState(dev, D3DRS_STENCILENABLE,      &saved_sten);
    dev->lpVtbl->GetRenderState(dev, D3DRS_COLORWRITEENABLE,   &saved_cw);
    dev->lpVtbl->GetRenderState(dev, D3DRS_SCISSORTESTENABLE,  &saved_scis);
    dev->lpVtbl->GetRenderState(dev, D3DRS_DEPTHBIAS,          &saved_dbias);
    dev->lpVtbl->GetRenderState(dev, D3DRS_SLOPESCALEDEPTHBIAS,&saved_sbias);

    fn_setrt(dev, 0u, fullres_dummy_rt);
    dev->lpVtbl->SetDepthStencilSurface(dev, dst_fullres_ds);

    pass_vp.X = 0u; pass_vp.Y = 0u;
    pass_vp.Width = (DWORD)dw; pass_vp.Height = (DWORD)dh;
    pass_vp.MinZ = 0.0f; pass_vp.MaxZ = 1.0f;
    dev->lpVtbl->SetViewport(dev, &pass_vp);

    fn_setrs(dev, D3DRS_ZENABLE,             D3DZB_TRUE);
    fn_setrs(dev, D3DRS_ZWRITEENABLE,        1u);
    fn_setrs(dev, D3DRS_ZFUNC,               D3DCMP_ALWAYS);
    fn_setrs(dev, D3DRS_ALPHATESTENABLE,     0u);
    fn_setrs(dev, D3DRS_CULLMODE,            D3DCULL_NONE);
    fn_setrs(dev, D3DRS_ALPHABLENDENABLE,    0u);
    fn_setrs(dev, D3DRS_STENCILENABLE,       0u);
    fn_setrs(dev, D3DRS_COLORWRITEENABLE,    0u);
    fn_setrs(dev, D3DRS_SCISSORTESTENABLE,   0u);
    fn_setrs(dev, D3DRS_DEPTHBIAS,           0u);
    fn_setrs(dev, D3DRS_SLOPESCALEDEPTHBIAS, 0u);

    fn_settex(dev, 0u, src_lowres_intz);
    fn_setss(dev, 0u, D3DSAMP_ADDRESSU,    D3DTADDRESS_CLAMP);
    fn_setss(dev, 0u, D3DSAMP_ADDRESSV,    D3DTADDRESS_CLAMP);
    fn_setss(dev, 0u, D3DSAMP_MAGFILTER,   D3DTEXF_POINT);
    fn_setss(dev, 0u, D3DSAMP_MINFILTER,   D3DTEXF_POINT);
    fn_setss(dev, 0u, D3DSAMP_MIPFILTER,   D3DTEXF_NONE);
    fn_setss(dev, 0u, D3DSAMP_SRGBTEXTURE, 0u);

    fn_setvdecl(dev, g_depth_vdecl);
    fn_setvs(dev, g_depth_vs);
    fn_setps(dev, g_depth_up_ps);

    ox = 1.0f / (float)dw;
    oy = 1.0f / (float)dh;
    tri[0].x = -1.0f - ox; tri[0].y =  1.0f + oy; tri[0].u = 0.0f; tri[0].v = 0.0f;
    tri[1].x =  3.0f - ox; tri[1].y =  1.0f + oy; tri[1].u = 2.0f; tri[1].v = 0.0f;
    tri[2].x = -1.0f - ox; tri[2].y = -3.0f + oy; tri[2].u = 0.0f; tri[2].v = 2.0f;

    dev->lpVtbl->DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 1u, tri, sizeof(dlss_fs_vtx_t));

    fn_settex(dev, 0u, saved_tex0);
    fn_setss(dev, 0u, D3DSAMP_ADDRESSU,    saved_su);
    fn_setss(dev, 0u, D3DSAMP_ADDRESSV,    saved_sv);
    fn_setss(dev, 0u, D3DSAMP_MAGFILTER,   saved_mag);
    fn_setss(dev, 0u, D3DSAMP_MINFILTER,   saved_min);
    fn_setss(dev, 0u, D3DSAMP_MIPFILTER,   saved_mip);
    fn_setss(dev, 0u, D3DSAMP_SRGBTEXTURE, saved_srgbt);

    fn_setvs(dev, saved_vs);
    fn_setps(dev, saved_ps);
    d3d_hub_invalidate_hw_shaders(0);
    if (saved_vdecl)
        fn_setvdecl(dev, saved_vdecl);
    else if (saved_fvf)
        dev->lpVtbl->SetFVF(dev, saved_fvf);
    fn_setstream(dev, 0u, saved_vb0, saved_vb0_off, saved_vb0_stride);

    fn_setrs(dev, D3DRS_ZENABLE,             saved_zen);
    fn_setrs(dev, D3DRS_ZWRITEENABLE,        saved_zwr);
    fn_setrs(dev, D3DRS_ZFUNC,               saved_zfn);
    fn_setrs(dev, D3DRS_ALPHATESTENABLE,     saved_at);
    fn_setrs(dev, D3DRS_CULLMODE,            saved_cull);
    fn_setrs(dev, D3DRS_ALPHABLENDENABLE,    saved_ab);
    fn_setrs(dev, D3DRS_STENCILENABLE,       saved_sten);
    fn_setrs(dev, D3DRS_COLORWRITEENABLE,    saved_cw);
    fn_setrs(dev, D3DRS_SCISSORTESTENABLE,   saved_scis);
    fn_setrs(dev, D3DRS_DEPTHBIAS,           saved_dbias);
    fn_setrs(dev, D3DRS_SLOPESCALEDEPTHBIAS, saved_sbias);
    dev->lpVtbl->SetViewport(dev, &saved_vp);

    dlss_safe_release((void **)&saved_vs);
    dlss_safe_release((void **)&saved_ps);
    dlss_safe_release((void **)&saved_vdecl);
    dlss_safe_release((void **)&saved_vb0);
    dlss_safe_release((void **)&saved_tex0);

    QueryPerformanceCounter(&t1);
    if (g_qpc_freq.QuadPart > 0) {
        g_cfg.stat_depth_up_us =
            (uint32_t)(((t1.QuadPart - t0.QuadPart) * 1000000LL) / g_qpc_freq.QuadPart);
    }
}

/* ---- Main Entry/Exit Wrapper for RG_BattleFrame_DrawPlayerView_R112 ---- */

static char dlss_draw_player_view(int view_idx, d3d_pfn_draw_view_t fn_draw)
{
    void *ksg_dev;
    IDirect3DDevice9 *rawdev;
    uint32_t *cur;
    uint32_t *cached;
    void *orig_rt, *orig_ds;
    IDirect3DSurface9 *orig_rt_raw, *orig_ds_raw;
    int dw, dh, rw, rh;
    int sr_active = 0;
    void **rt_chain = NULL;
    void *rt5_wrap = NULL;
    IDirect3DBaseTexture9 *orig_rt5_raw = NULL;
    uint16_t orig_rt5_w = 0u, orig_rt5_h = 0u;
    int rt5_swapped = 0;
    D3DVIEWPORT9 saved_dw_vp;
    RECT saved_dw_scis;
    IDirect3DSurface9 *active_ds_surf;
    IDirect3DBaseTexture9 *active_intz_tex;
    float eff_mipbias = 0.0f;
    unsigned char *cam;
    float orig_view[16], orig_proj[16], orig_vp[16], jit_proj[16], jit_vp[16];
    float eye[3] = { 0.0f, 0.0f, 0.0f };
    float fwd[3] = { 0.0f, 0.0f, -1.0f };
    float fov = 0.0f;
    int have_cam = 0;
    int jitter_applied = 0;
    int reset_flag = 0;
    uint32_t reset_reason = 0u;
    int n_phases = 16;
    float jx_px = 0.0f, jy_px = 0.0f;
    float jx_eff = 0.0f, jy_eff = 0.0f;
    int depth_ok = 0;
    int depth_up_done = 0;
    int m1_ok = 0;
    int want_m1 = 0;
    gfx_vel_m1_stats_t m1_st;
    int ran_ngx = 0;
    int want_ngx_run = 0;
    int use_async = 0;
    int cur_slot = 0;
    int prev_slot = 0;
    int async_inflight = 0;
    int display_slot = 0;
    int display_sr_up = 0;
    IDirect3DSurface9 *out_surf;
    D3DTEXTUREFILTERTYPE out_flt = D3DTEXF_NONE;
    LARGE_INTEGER t_start, t_draw0, t_draw1, t_sync0, t_sync1, t_ipc0, t_ipc1, t_end;
    char ret;

    memset(&m1_st, 0, sizeof(m1_st));
    memset(&saved_dw_vp, 0, sizeof(saved_dw_vp));
    memset(&saved_dw_scis, 0, sizeof(saved_dw_scis));

    QueryPerformanceCounter(&t_start);

    /* Measure battle frame-to-frame time & smoothed FPS */
    if (g_has_frame_qpc && g_qpc_freq.QuadPart > 0) {
        LONGLONG dt_ticks = t_start.QuadPart - g_prev_frame_qpc.QuadPart;
        if (dt_ticks > 0) {
            uint32_t dt_us = (uint32_t)((dt_ticks * 1000000LL) / g_qpc_freq.QuadPart);
            g_cfg.stat_frame_us = dt_us;
            if (dt_us >= 1000u && dt_us <= 250000u) {
                if (g_ema_frame_us <= 0.0f) g_ema_frame_us = (float)dt_us;
                else g_ema_frame_us = g_ema_frame_us * 0.90f + (float)dt_us * 0.10f;
                g_cfg.stat_fps_x10 = (uint32_t)(10000000.0f / g_ema_frame_us + 0.5f);
            }
        }
    }
    g_prev_frame_qpc = t_start;
    g_has_frame_qpc  = 1;

    if (!g_va.d3d.dat_dx9dev_ptr)
        return fn_draw(view_idx);
    ksg_dev = *(void * const *)g_va.d3d.dat_dx9dev_ptr;
    if (!sm5_is_valid_ptr(ksg_dev))
        return fn_draw(view_idx);

    rawdev = *(IDirect3DDevice9 * const *)((const char *)ksg_dev + SM5_OFF_DX9DEV_ID3DDEV);
    cur    = *(uint32_t * const *)((const char *)ksg_dev + SM5_OFF_DX9DEV_RT_STACK);
    cached = *(uint32_t * const *)((const char *)ksg_dev + SM5_OFF_DX9DEV_BOUND_RT);
    if (!sm5_is_valid_ptr(rawdev) || !sm5_is_valid_ptr(cur) ||
        !sm5_is_valid_ptr(cached) || cur[1] < 1u)
        return fn_draw(view_idx);

    orig_ds = (void *)(uintptr_t)cur[2];
    orig_rt = (void *)(uintptr_t)cur[3];
    if (!sm5_is_valid_ptr(orig_rt) || !sm5_is_valid_ptr(orig_ds))
        return fn_draw(view_idx);

    orig_rt_raw = *(IDirect3DSurface9 * const *)((const char *)orig_rt + SM5_OFF_SURFWRAP_RAW);
    orig_ds_raw = *(IDirect3DSurface9 * const *)((const char *)orig_ds + SM5_OFF_SURFWRAP_RAW);
    dw = (int)*(const uint32_t *)((const char *)orig_rt + SM5_OFF_SURFWRAP_W);
    dh = (int)*(const uint32_t *)((const char *)orig_rt + SM5_OFF_SURFWRAP_H);
    if (!sm5_is_valid_ptr(orig_rt_raw) || !sm5_is_valid_ptr(orig_ds_raw) || dw <= 0 || dh <= 0)
        return fn_draw(view_idx);

    if (!dlss_ensure_resources(ksg_dev, rawdev, dw, dh))
        return fn_draw(view_idx);

    dlss_apply_d3d9_gpu_prio(rawdev);
    dlss_apply_max_frame_latency(rawdev);

    rw = g_res_rw;
    rh = g_res_rh;

    want_ngx_run = (g_cfg.backend == DLSS_BACKEND_NVNGX &&
                    g_res_is_shared && g_out_surf[0] && g_out_surf[1] &&
                    g_host_inited && g_ipc_shm && g_cfg.debug_view != 1) ? 1 : 0;
    use_async = (want_ngx_run && g_cfg.sync_mode >= 2 && g_cfg.sync_mode <= 9) ? 1 : 0;
    if (!use_async) {
        dlss_pipe_reset_state();
        cur_slot = 0;
    } else if (g_pipe_primed) {
        cur_slot = g_pipe_prev_slot ^ 1;
    } else if (g_pipe_has_out0) {
        cur_slot = 1;
    } else {
        cur_slot = 0;
    }

    sr_active = ((rw < dw || rh < dh) &&
                 g_ds_lowres_surf[cur_slot] != NULL && g_ds_lowres_tex[cur_slot] != NULL) ? 1 : 0;
    want_m1 = (g_cfg.mv_mode == 1 && g_mv_dyn_surf[cur_slot] != NULL) ? 1 : 0;

    if (g_va.gfx.dat_rt_chain_ptr)
        rt_chain = *(void ** const *)g_va.gfx.dat_rt_chain_ptr;
    rt5_wrap     = sm5_is_valid_ptr(rt_chain) ? rt_chain[5] : NULL;
    orig_rt5_raw = sm5_is_valid_ptr(rt5_wrap)
                   ? *(IDirect3DBaseTexture9 * const *)((const char *)rt5_wrap + SM5_OFF_RTWRAP_TEX)
                   : NULL;
    if (sm5_is_valid_ptr(rt5_wrap)) {
        orig_rt5_w = *(const uint16_t *)((const char *)rt5_wrap + SM5_OFF_RTWRAP_W);
        orig_rt5_h = *(const uint16_t *)((const char *)rt5_wrap + SM5_OFF_RTWRAP_H);
    }

    active_ds_surf  = sr_active ? g_ds_lowres_surf[cur_slot] : orig_ds_raw;
    active_intz_tex = sr_active ? (IDirect3DBaseTexture9 *)g_ds_lowres_tex[cur_slot] : orig_rt5_raw;

    /* Detect live backend / calibration sign switch -> clean 1-frame temporal reset */
    if (g_prev_backend != g_cfg.backend ||
        g_prev_ngx_jsign != g_cfg.ngx_jitter_sign ||
        g_prev_mv_sign != g_cfg.mv_sign) {
        g_prev_backend   = g_cfg.backend;
        g_prev_ngx_jsign = g_cfg.ngx_jitter_sign;
        g_prev_mv_sign   = g_cfg.mv_sign;
        g_need_reset     = 1;
        g_reset_pending |= DLSS_RST_REENABLE;
    }

    /* ---- 1. Read unjittered camera + evaluate Shot-Cut Guard ---- */
    cam = dlss_get_camera(view_idx);
    if (cam) {
        float flen;
        memcpy(eye,       cam + SM5_OFF_CAM_EYE,       sizeof(eye));
        memcpy(orig_view, cam + SM5_OFF_CAM_VIEW,      sizeof(orig_view));
        memcpy(orig_proj, cam + SM5_OFF_CAM_PROJ,      sizeof(orig_proj));
        memcpy(orig_vp,   cam + SM5_OFF_CAM_VIEW_PROJ, sizeof(orig_vp));
        fov = *(const float *)(cam + SM5_OFF_CAM_FOV);

        fwd[0] = -orig_view[2];
        fwd[1] = -orig_view[6];
        fwd[2] = -orig_view[10];
        flen = sqrtf(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
        if (flen > 1e-6f) {
            fwd[0] /= flen;
            fwd[1] /= flen;
            fwd[2] /= flen;
        }
        have_cam = 1;
    }

    if (!g_has_prev_cam) {
        reset_flag = 1;
        reset_reason |= DLSS_RST_FIRST;
    }
    if (g_need_reset) {
        reset_flag = 1;
        reset_reason |= (g_reset_pending ? g_reset_pending : DLSS_RST_LIFECYCLE);
        g_need_reset    = 0;
        g_reset_pending = 0u;
    }
    if (g_cfg.force_reset) {
        g_cfg.force_reset = 0;
        reset_flag = 1;
        reset_reason |= DLSS_RST_MANUAL;
    }
    if (have_cam && g_has_prev_cam) {
        float dx = eye[0] - g_prev_eye[0];
        float dy = eye[1] - g_prev_eye[1];
        float dz = eye[2] - g_prev_eye[2];
        float dist2   = dx * dx + dy * dy + dz * dz;
        float dist_th = g_cfg.shotcut_dist_thresh;
        float dot_fwd = fwd[0] * g_prev_fwd[0] + fwd[1] * g_prev_fwd[1] + fwd[2] * g_prev_fwd[2];
        float dfov    = fabsf(fov - g_prev_fov);

        if (dist_th > 0.0f && dist2 > dist_th * dist_th) {
            reset_flag = 1;
            reset_reason |= DLSS_RST_SHOTCUT_POS;
        }
        if (dot_fwd < g_cfg.shotcut_dot_thresh) {
            reset_flag = 1;
            reset_reason |= DLSS_RST_SHOTCUT_ROT;
        }
        if (g_cfg.shotcut_fov_thresh > 0.0f && dfov > g_cfg.shotcut_fov_thresh) {
            reset_flag = 1;
            reset_reason |= DLSS_RST_SHOTCUT_FOV;
        }
    }

    n_phases = dlss_effective_phases(rw, dw);
    if (reset_flag) {
        g_jitter_phase = 0;
        g_cfg.stat_reset_count++;
        if (have_cam) {
            memcpy(g_prev_view,     orig_view, sizeof(orig_view));
            memcpy(g_prev_proj,     orig_proj, sizeof(orig_proj));
            memcpy(g_prev_unjit_vp, orig_vp,   sizeof(orig_vp));
        }
    }

    /* ---- 2. Compute & apply scoped sub-pixel jitter (in renderW x renderH pixels) ---- */
    if (have_cam && g_cfg.jitter_enable) {
        int jmode = g_cfg.jitter_mode;
        int jsign = (g_cfg.jitter_sign < 0) ? -1 : 1;

        if (jmode == 0) {
            jx_px = dlss_halton(g_jitter_phase + 1, 2) - 0.5f;
            jy_px = dlss_halton(g_jitter_phase + 1, 3) - 0.5f;
        } else if (jmode == 1) {
            jx_px = +0.5f; jy_px = 0.0f;
        } else if (jmode == 2) {
            jx_px = -0.5f; jy_px = 0.0f;
        } else if (jmode == 3) {
            jx_px = 0.0f;  jy_px = +0.5f;
        } else if (jmode == 4) {
            jx_px = 0.0f;  jy_px = -0.5f;
        } else {
            jx_px = g_cfg.manual_jx;
            jy_px = g_cfg.manual_jy;
        }

        jx_eff = jx_px * (float)jsign;
        jy_eff = jy_px * (float)jsign;

        if (jx_eff != 0.0f || jy_eff != 0.0f) {
            float jx_ndc = ( 2.0f * jx_eff) / (float)rw;
            float jy_ndc = (-2.0f * jy_eff) / (float)rh;
            float p11 = orig_proj[11];

            memcpy(jit_proj, orig_proj, sizeof(orig_proj));
            if (fabsf(p11) > 0.5f) {
                jit_proj[8] += jx_ndc * p11;
                jit_proj[9] += jy_ndc * p11;
            } else {
                jit_proj[12] += jx_ndc;
                jit_proj[13] += jy_ndc;
            }
            dlss_mat4_mul_sse2(jit_vp, orig_view, jit_proj);
            memcpy(cam + SM5_OFF_CAM_PROJ,      jit_proj, sizeof(jit_proj));
            memcpy(cam + SM5_OFF_CAM_VIEW_PROJ, jit_vp,   sizeof(jit_vp));
            jitter_applied = 1;
        }
    }

    /* ---- 3. Zero-copy RT0 swap (+ SR low-res DS, RT[5], Viewport, Scissor, MipLODBias) ---- */
    memcpy(g_color_wrap, orig_rt, 68);
    *(uint32_t *)(g_color_wrap + 4)    = 0x10000u;
    *(void **)(g_color_wrap + 8)       = (void *)g_color_surf[cur_slot];
    *(uint32_t *)(g_color_wrap + 0x18) = (uint32_t)rw;
    *(uint32_t *)(g_color_wrap + 0x1C) = (uint32_t)rh;
    *(uint8_t  *)(g_color_wrap + 0x23) = 1u;
    *(uint32_t *)(g_color_wrap + 0x24) = 0u;
    *(uint32_t *)(g_color_wrap + 0x28) = 0u;
    *(uint32_t *)(g_color_wrap + 0x2C) = (uint32_t)rw;
    *(uint32_t *)(g_color_wrap + 0x30) = (uint32_t)rh;
    *(uint32_t *)(g_color_wrap + 0x34) = 0u;
    *(uint32_t *)(g_color_wrap + 0x38) = 0u;
    *(uint32_t *)(g_color_wrap + 0x3C) = (uint32_t)rw;
    *(uint32_t *)(g_color_wrap + 0x40) = (uint32_t)rh;

    cur[3] = (uint32_t)(uintptr_t)g_color_wrap;
    *(void **)((char *)ksg_dev + SM5_OFF_DX9DEV_CUR_RT0) = (void *)g_color_wrap;
    cached[3] = cur[3];

    if (sr_active) {
        D3DVIEWPORT9 sr_vp;
        RECT sr_scis;

        rawdev->lpVtbl->GetViewport(rawdev, &saved_dw_vp);
        rawdev->lpVtbl->GetScissorRect(rawdev, &saved_dw_scis);

        memcpy(g_ds_wrap, orig_ds, 68);
        *(uint32_t *)(g_ds_wrap + 4)    = 0x10000u;
        *(void **)(g_ds_wrap + 8)       = (void *)g_ds_lowres_surf[cur_slot];
        *(uint32_t *)(g_ds_wrap + 0x18) = (uint32_t)rw;
        *(uint32_t *)(g_ds_wrap + 0x1C) = (uint32_t)rh;
        *(uint32_t *)(g_ds_wrap + 0x2C) = (uint32_t)rw;
        *(uint32_t *)(g_ds_wrap + 0x30) = (uint32_t)rh;
        *(uint32_t *)(g_ds_wrap + 0x3C) = (uint32_t)rw;
        *(uint32_t *)(g_ds_wrap + 0x40) = (uint32_t)rh;

        cur[2]    = (uint32_t)(uintptr_t)g_ds_wrap;
        cached[2] = cur[2];

        if (sm5_is_valid_ptr(rt5_wrap)) {
            *(void **)((char *)rt5_wrap + SM5_OFF_RTWRAP_TEX)     = (void *)g_ds_lowres_tex[cur_slot];
            *(uint16_t *)((char *)rt5_wrap + SM5_OFF_RTWRAP_W)    = (uint16_t)rw;
            *(uint16_t *)((char *)rt5_wrap + SM5_OFF_RTWRAP_H)    = (uint16_t)rh;
            rt5_swapped = 1;
        }

        rawdev->lpVtbl->SetRenderTarget(rawdev, 0u, g_color_surf[cur_slot]);
        rawdev->lpVtbl->SetDepthStencilSurface(rawdev, g_ds_lowres_surf[cur_slot]);

        sr_vp.X = 0u; sr_vp.Y = 0u; sr_vp.Width = (DWORD)rw; sr_vp.Height = (DWORD)rh;
        sr_vp.MinZ = 0.0f; sr_vp.MaxZ = 1.0f;
        rawdev->lpVtbl->SetViewport(rawdev, &sr_vp);
        sr_scis.left = 0; sr_scis.top = 0; sr_scis.right = rw; sr_scis.bottom = rh;
        rawdev->lpVtbl->SetScissorRect(rawdev, &sr_scis);

        rawdev->lpVtbl->Clear(rawdev, 0u, NULL,
                              D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL,
                              0xFF323232u, 1.0f, 0u);

        if (g_cfg.sr_mipbias_auto)
            eff_mipbias = log2f((float)rw / (float)dw) - 1.0f;
        else
            eff_mipbias = g_cfg.sr_mipbias_override;
        if (eff_mipbias < -4.0f) eff_mipbias = -4.0f;
        if (eff_mipbias >  0.0f) eff_mipbias =  0.0f;
        gfx_vel_m1_set_sr_mipbias(rawdev, 1, eff_mipbias);

        g_sr_cur_rw  = rw;
        g_sr_cur_rh  = rh;
        g_sr_cur_dw  = dw;
        g_sr_cur_dh  = dh;
        g_sr_in_view = 1u;
    } else {
        rawdev->lpVtbl->SetRenderTarget(rawdev, 0u, g_color_surf[cur_slot]);
        rawdev->lpVtbl->SetDepthStencilSurface(rawdev, orig_ds_raw);
        rawdev->lpVtbl->Clear(rawdev, 0u, NULL, D3DCLEAR_TARGET, 0xFF323232u, 1.0f, 0u);
    }

    *((unsigned char *)ksg_dev + SM5_OFF_DX9DEV_RT_DIRTY0) = 0;
    *((unsigned char *)ksg_dev + SM5_OFF_DX9DEV_RT_DIRTY1) = 0;

    /* ---- 3b. Async Launch & Early Zero-Collision Collect ---- */
    g_cfg.stat_ipc_us      = 0u;
    g_cfg.stat_depth_up_us = 0u;
    if (use_async && g_pipe_primed) {
        if (!g_pipe_inflight && !g_pipe_collected) {
            g_cfg.stat_d3d9_sync_us = 0u;
            if (!dlss_kick_async_host64(0))
                use_async = 0;
        }
        if ((g_cfg.sync_mode == 5 || g_cfg.sync_mode == 6 ||
             g_cfg.sync_mode == 8 || g_cfg.sync_mode == 9) &&
            g_pipe_inflight && !g_pipe_collected) {
            dlss_pipe_collect_early();
        }
        if (g_pipe_inflight) {
            prev_slot      = g_pipe_inflight_slot;
            async_inflight = 1;
        } else if (g_pipe_collected) {
            prev_slot      = g_pipe_collect_slot;
            async_inflight = 1;
        }
    } else {
        g_cfg.stat_d3d9_sync_us = 0u;
    }

    /* ---- 4. Execute game's 3D player view pass (with scoped M1 recording) ---- */
    {
        int tb = g_ts_bank;
        int pb = tb ^ 1;
        int prof = (g_cfg.profile_gpu && g_ts_freq_q && g_ts_disj_q[tb] &&
                    g_ts_q[tb][0] && g_ts_q[tb][1] && g_ts_q[tb][2] && g_ts_q[tb][3] &&
                    g_ts_q[tb][4] && g_ts_q[tb][5] && g_ts_q[tb][6]) ? 1 : 0;

        if (prof && g_ts_valid[pb] && g_ts_disj_q[pb] &&
            g_ts_q[pb][0] && g_ts_q[pb][1] && g_ts_q[pb][2] && g_ts_q[pb][3] &&
            g_ts_q[pb][4] && g_ts_q[pb][5] && g_ts_q[pb][6]) {
            BOOL disj = TRUE;
            UINT64 fq = 0ull, ts[10] = { 0 };
            if (g_ts_disj_q[pb]->lpVtbl->GetData(g_ts_disj_q[pb], &disj, sizeof(disj), 0u) == S_OK && !disj &&
                g_ts_freq_q->lpVtbl->GetData(g_ts_freq_q, &fq, sizeof(fq), 0u) == S_OK && fq > 0ull &&
                g_ts_q[pb][0]->lpVtbl->GetData(g_ts_q[pb][0], &ts[0], sizeof(ts[0]), 0u) == S_OK &&
                g_ts_q[pb][1]->lpVtbl->GetData(g_ts_q[pb][1], &ts[1], sizeof(ts[1]), 0u) == S_OK &&
                g_ts_q[pb][2]->lpVtbl->GetData(g_ts_q[pb][2], &ts[2], sizeof(ts[2]), 0u) == S_OK &&
                g_ts_q[pb][3]->lpVtbl->GetData(g_ts_q[pb][3], &ts[3], sizeof(ts[3]), 0u) == S_OK &&
                g_ts_q[pb][4]->lpVtbl->GetData(g_ts_q[pb][4], &ts[4], sizeof(ts[4]), 0u) == S_OK &&
                g_ts_q[pb][5]->lpVtbl->GetData(g_ts_q[pb][5], &ts[5], sizeof(ts[5]), 0u) == S_OK &&
                g_ts_q[pb][6]->lpVtbl->GetData(g_ts_q[pb][6], &ts[6], sizeof(ts[6]), 0u) == S_OK) {
                double to_us = 1e6 / (double)fq;
                int have_es = (g_ts_es_valid[pb] && g_ts_q[pb][9] &&
                               g_ts_q[pb][9]->lpVtbl->GetData(g_ts_q[pb][9], &ts[9], sizeof(ts[9]), 0u) == S_OK) ? 1 : 0;
                if (g_ts_prev_blit > 0ull && ts[0] >= g_ts_prev_blit)
                    g_cfg.stat_gpu_pre_us = (uint32_t)((double)(ts[0] - g_ts_prev_blit) * to_us);
                if (have_es && g_ts_prev_blit > 0ull && ts[9] >= g_ts_prev_blit)
                    g_cfg.stat_gpu_postfx_us = (uint32_t)((double)(ts[9] - g_ts_prev_blit) * to_us);
                if (g_ts_sh_valid[pb] == 2 &&
                    g_ts_q[pb][7]->lpVtbl->GetData(g_ts_q[pb][7], &ts[7], sizeof(ts[7]), 0u) == S_OK &&
                    g_ts_q[pb][8]->lpVtbl->GetData(g_ts_q[pb][8], &ts[8], sizeof(ts[8]), 0u) == S_OK) {
                    if (g_ts_prev_blit > 0ull && ts[7] >= g_ts_prev_blit)
                        g_cfg.stat_gpu_post_us = (uint32_t)((double)(ts[7] - g_ts_prev_blit) * to_us);
                    if (have_es && ts[7] >= ts[9])
                        g_cfg.stat_gpu_idle_us = (uint32_t)((double)(ts[7] - ts[9]) * to_us);
                    if (ts[8] >= ts[7])
                        g_cfg.stat_gpu_shadow_us = (uint32_t)((double)(ts[8] - ts[7]) * to_us);
                    if (ts[0] >= ts[8])
                        g_cfg.stat_gpu_clear_us = (uint32_t)((double)(ts[0] - ts[8]) * to_us);
                }
                if (ts[1] >= ts[0]) g_cfg.stat_gpu_3d_us   = (uint32_t)((double)(ts[1] - ts[0]) * to_us);
                if (ts[2] >= ts[1]) g_cfg.stat_gpu_m1_us   = (uint32_t)((double)(ts[2] - ts[1]) * to_us);
                if (ts[3] >= ts[2]) g_cfg.stat_gpu_dep_us  = (uint32_t)((double)(ts[3] - ts[2]) * to_us);
                if (ts[5] >= ts[4]) g_cfg.stat_gpu_up_us   = (uint32_t)((double)(ts[5] - ts[4]) * to_us);
                if (ts[6] >= ts[5]) g_cfg.stat_gpu_blit_us = (uint32_t)((double)(ts[6] - ts[5]) * to_us);
                g_ts_prev_blit    = ts[6];
                g_ts_valid[pb]    = 0;
                g_ts_sh_valid[pb] = 0;
                g_ts_es_valid[pb] = 0;
            }
        }
        if (prof) {
            if (!g_ts_open[tb]) {
                g_ts_disj_q[tb]->lpVtbl->Issue(g_ts_disj_q[tb], D3DISSUE_BEGIN);
                g_ts_freq_q->lpVtbl->Issue(g_ts_freq_q, D3DISSUE_END);
                g_ts_open[tb] = 1;
            }
            g_ts_q[tb][0]->lpVtbl->Issue(g_ts_q[tb][0], D3DISSUE_END);
        }

        if (g_cfg.early_flush && g_flush_query && !(g_cfg.sync_mode == 7 && g_pipe_inflight)) {
            g_flush_query->lpVtbl->Issue(g_flush_query, D3DISSUE_END);
            g_flush_query->lpVtbl->GetData(g_flush_query, NULL, 0u, D3DGETDATA_FLUSH);
        }

        gfx_vel_m1_begin_frame(rawdev, g_color_surf[cur_slot],
                               want_m1 && have_cam,
                               g_cfg.m1_stage_dyn,
                               g_cfg.m1_nozwrite,
                               g_cfg.m1_skip_static,
                               have_cam ? eye : NULL,
                               g_cfg.m1_max_dist);
        g_hdr_in_view = g_color_is_fp16 ? 1u : 0u;
        QueryPerformanceCounter(&t_draw0);
        ret = fn_draw(view_idx);
        QueryPerformanceCounter(&t_draw1);

        if (*(const uint32_t *)((const char *)ksg_dev + SM5_OFF_DX9DEV_DRAW_PENDING) != 0u &&
            g_va.gfx.fn_flush_prim_batch)
            ((pfn_dlss_flush_batch_t)g_va.gfx.fn_flush_prim_batch)(ksg_dev);
        g_hdr_in_view = 0u;
        gfx_vel_m1_end_record();
        /* Restore true game VS/PS & unbind any PBR companion pair BEFORE post-3D passes
         * snapshot GetVertexShader/GetPixelShader (prevents stale PBR shaders leaking to PostFX/HUD). */
        d3d_hub_invalidate_hw_shaders(1);

        if (prof) g_ts_q[tb][1]->lpVtbl->Issue(g_ts_q[tb][1], D3DISSUE_END);

        if (g_cfg.early_flush && g_flush_query && !(g_cfg.sync_mode == 7 && g_pipe_inflight)) {
            g_flush_query->lpVtbl->Issue(g_flush_query, D3DISSUE_END);
            g_flush_query->lpVtbl->GetData(g_flush_query, NULL, 0u, D3DGETDATA_FLUSH);
        }
    }

    /* Turn off SR scoped hooks & negative MipLODBias immediately */
    if (sr_active) {
        g_sr_in_view = 0u;
        gfx_vel_m1_set_sr_mipbias(rawdev, 0, 0.0f);
    }

    /* ---- 5. IMMEDIATELY restore unjittered camera ---- */
    if (jitter_applied && cam) {
        memcpy(cam + SM5_OFF_CAM_PROJ,      orig_proj, sizeof(orig_proj));
        memcpy(cam + SM5_OFF_CAM_VIEW_PROJ, orig_vp,   sizeof(orig_vp));
    }

    /* ---- 5b. M1 Dynamic Velocity Replay ---- */
    if (want_m1 && have_cam) {
        const float *use_jit_vp = jitter_applied ? jit_vp : orig_vp;
        m1_ok = gfx_vel_m1_replay(rawdev, g_mv_dyn_surf[cur_slot], active_ds_surf, rw, rh,
                                  reset_flag, g_cfg.m1_depth_bias,
                                  use_jit_vp, orig_vp, g_prev_unjit_vp, &m1_st);
    }
    if (g_cfg.profile_gpu && g_ts_q[g_ts_bank][2])
        g_ts_q[g_ts_bank][2]->lpVtbl->Issue(g_ts_q[g_ts_bank][2], D3DISSUE_END);

    /* ---- 6. Export 24-bit lossless INTZ depth -> T_depth[cur_slot] ---- */
    depth_ok = dlss_export_intz_depth(rawdev, active_intz_tex, g_depth_surf[cur_slot], rw, rh);
    if (g_cfg.profile_gpu && g_ts_q[g_ts_bank][3])
        g_ts_q[g_ts_bank][3]->lpVtbl->Issue(g_ts_q[g_ts_bank][3], D3DISSUE_END);

    /* Restore RT[5] back to full-res INTZ immediately after depth export */
    if (rt5_swapped && sm5_is_valid_ptr(rt5_wrap)) {
        *(void **)((char *)rt5_wrap + SM5_OFF_RTWRAP_TEX)  = (void *)orig_rt5_raw;
        *(uint16_t *)((char *)rt5_wrap + SM5_OFF_RTWRAP_W) = orig_rt5_w;
        *(uint16_t *)((char *)rt5_wrap + SM5_OFF_RTWRAP_H) = orig_rt5_h;
        rt5_swapped = 0;
    }

    /* ---- 7. Execute / Collect 64-bit NGX DLAA / DLSS ---- */
    display_slot  = cur_slot;
    display_sr_up = sr_active;

    if (want_ngx_run) {
        float ngx_jsign = (g_cfg.ngx_jitter_sign < 0) ? -1.0f : 1.0f;
        uint32_t fflags = 0u;
        dlss_pipe_meta_t cur_meta;

        if (reset_flag)                fflags |= SM5_DLSS_FF_RESET;
        if (depth_ok)                  fflags |= SM5_DLSS_FF_DEPTH_OK;
        if (g_cfg.mv_mode == 2)        fflags |= SM5_DLSS_FF_MV_ZERO;
        if (g_cfg.mv_sign < 0)         fflags |= SM5_DLSS_FF_MV_NEG;
        if (g_cfg.debug_view == 2)     fflags |= SM5_DLSS_FF_DBG_MV;
        if (g_cfg.debug_view == 3)     fflags |= SM5_DLSS_FF_DBG_DEPTH;
        if (g_cfg.profile_gpu)         fflags |= SM5_DLSS_FF_PROFILE;
        if (m1_ok)                     fflags |= SM5_DLSS_FF_MV_DYN_OK;
        if (g_cfg.debug_view == 4)     fflags |= SM5_DLSS_FF_DBG_M1;

        memset(&cur_meta, 0, sizeof(cur_meta));
        cur_meta.frame_index = g_cfg.stat_frame_idx;
        cur_meta.frame_flags = fflags;
        cur_meta.jitter_x    = jx_eff * ngx_jsign;
        cur_meta.jitter_y    = jy_eff * ngx_jsign;
        cur_meta.have_cam    = have_cam;
        cur_meta.sr_active   = sr_active;
        cur_meta.depth_ok    = depth_ok;
        if (have_cam) {
            memcpy(cur_meta.cur_view,  orig_view,       64);
            memcpy(cur_meta.cur_proj,  orig_proj,       64);
            memcpy(cur_meta.cur_vp,    orig_vp,         64);
            memcpy(cur_meta.prev_view, g_prev_view,     64);
            memcpy(cur_meta.prev_proj, g_prev_proj,     64);
            memcpy(cur_meta.prev_vp,   g_prev_unjit_vp, 64);
        }

        if (use_async && async_inflight) {
            int ok_res = 0;
            DWORD w_res = WAIT_OBJECT_0;

            if (g_pipe_collected) {
                if (g_event_query[cur_slot]) {
                    g_event_query[cur_slot]->lpVtbl->Issue(g_event_query[cur_slot], D3DISSUE_END);
                    g_event_query[cur_slot]->lpVtbl->GetData(g_event_query[cur_slot], NULL, 0u, D3DGETDATA_FLUSH);
                }
                g_cfg.stat_ipc_us = g_pipe_collect_ipc_us;
                ok_res            = g_pipe_collect_ok;
                g_pipe_collected  = 0;
                g_pipe_collect_ok = 0;
            } else if (g_cfg.sync_mode == 7) {
                QueryPerformanceCounter(&t_ipc0);
                w_res = dlss_wait_host_done(2000u);
                g_pipe_inflight = 0;
                QueryPerformanceCounter(&t_ipc1);
                if (g_qpc_freq.QuadPart > 0) {
                    g_cfg.stat_ipc_us =
                        (uint32_t)(((t_ipc1.QuadPart - t_ipc0.QuadPart) * 1000000LL) / g_qpc_freq.QuadPart);
                }
                if (g_event_query[cur_slot]) {
                    g_event_query[cur_slot]->lpVtbl->Issue(g_event_query[cur_slot], D3DISSUE_END);
                    g_event_query[cur_slot]->lpVtbl->GetData(g_event_query[cur_slot], NULL, 0u, D3DGETDATA_FLUSH);
                }
                ok_res = (w_res == WAIT_OBJECT_0 && g_ipc_shm && g_ipc_shm->status == 0) ? 1 : 0;
            } else {
                if (g_event_query[cur_slot]) {
                    g_event_query[cur_slot]->lpVtbl->Issue(g_event_query[cur_slot], D3DISSUE_END);
                    g_event_query[cur_slot]->lpVtbl->GetData(g_event_query[cur_slot], NULL, 0u, D3DGETDATA_FLUSH);
                }
                QueryPerformanceCounter(&t_ipc0);
                w_res = dlss_wait_host_done(2000u);
                g_pipe_inflight = 0;
                QueryPerformanceCounter(&t_ipc1);
                if (g_qpc_freq.QuadPart > 0) {
                    g_cfg.stat_ipc_us =
                        (uint32_t)(((t_ipc1.QuadPart - t_ipc0.QuadPart) * 1000000LL) / g_qpc_freq.QuadPart);
                }
                ok_res = (w_res == WAIT_OBJECT_0 && g_ipc_shm && g_ipc_shm->status == 0) ? 1 : 0;
            }

            if (ok_res) {
                ran_ngx       = 1;
                display_slot  = prev_slot;
                display_sr_up = g_pipe_prev_meta.sr_active;
                g_cfg.stat_ngx_eval_res    = g_ipc_shm->ngx_eval_result;
                g_cfg.stat_host_total_us   = g_ipc_shm->host_total_us;
                g_cfg.stat_host_cs_gpu_us  = g_ipc_shm->host_cs_gpu_us;
                g_cfg.stat_host_ngx_gpu_us = g_ipc_shm->host_ngx_gpu_us;
                g_pipe_prev_meta = cur_meta;
                g_pipe_prev_slot = cur_slot;
            } else {
                SM5_LOGW("dlss", "host64 SYNC=%d RUN_FRAME failed (wait=%lu status=%d eval=0x%08X); passthrough fallback",
                         g_cfg.sync_mode, (unsigned long)w_res,
                         g_ipc_shm ? g_ipc_shm->status : -99,
                         g_ipc_shm ? g_ipc_shm->ngx_eval_result : 0u);
                dlss_host_teardown(0);
                g_host_failed = 1;
                dlss_pipe_reset_state();
            }
        } else if (use_async && g_pipe_has_out0) {
            if (g_event_query[cur_slot]) {
                g_event_query[cur_slot]->lpVtbl->Issue(g_event_query[cur_slot], D3DISSUE_END);
                g_event_query[cur_slot]->lpVtbl->GetData(g_event_query[cur_slot], NULL, 0u, D3DGETDATA_FLUSH);
            }
            g_pipe_prev_meta = cur_meta;
            g_pipe_prev_slot = cur_slot;
            g_pipe_primed    = 1;
            ran_ngx          = 1;
            display_slot     = 0;
            display_sr_up    = g_pipe_out0_sr;
        } else {
            QueryPerformanceCounter(&t_sync0);
            if (g_event_query[cur_slot]) {
                g_event_query[cur_slot]->lpVtbl->Issue(g_event_query[cur_slot], D3DISSUE_END);
                if (use_async || g_cfg.sync_mode == 1) {
                    if (g_event_query[cur_slot]->lpVtbl->GetData(g_event_query[cur_slot], NULL, 0u, D3DGETDATA_FLUSH) == S_FALSE) {
                        while (g_event_query[cur_slot]->lpVtbl->GetData(g_event_query[cur_slot], NULL, 0u, 0u) == S_FALSE)
                            YieldProcessor();
                    }
                } else {
                    g_event_query[cur_slot]->lpVtbl->GetData(g_event_query[cur_slot], NULL, 0u, D3DGETDATA_FLUSH);
                }
            }
            QueryPerformanceCounter(&t_sync1);

            g_ipc_shm->frame_index = cur_meta.frame_index;
            g_ipc_shm->sync_mode   = (uint32_t)((use_async || g_cfg.sync_mode == 1) ? 1u : 0u);
            g_ipc_shm->frame_flags = cur_meta.frame_flags;
            g_ipc_shm->slot        = (uint32_t)cur_slot;
            g_ipc_shm->jitter_x    = cur_meta.jitter_x;
            g_ipc_shm->jitter_y    = cur_meta.jitter_y;
            g_ipc_shm->mv_scale_x  = 1.0f;
            g_ipc_shm->mv_scale_y  = 1.0f;
            if (cur_meta.have_cam) {
                memcpy(g_ipc_shm->cur_view,  cur_meta.cur_view,  64);
                memcpy(g_ipc_shm->cur_proj,  cur_meta.cur_proj,  64);
                memcpy(g_ipc_shm->cur_vp,    cur_meta.cur_vp,    64);
                memcpy(g_ipc_shm->prev_view, cur_meta.prev_view, 64);
                memcpy(g_ipc_shm->prev_proj, cur_meta.prev_proj, 64);
                memcpy(g_ipc_shm->prev_vp,   cur_meta.prev_vp,   64);
            }

            QueryPerformanceCounter(&t_ipc0);
            if (g_ipc_evt_req && g_ipc_evt_done && dlss_host_is_alive()) {
                DWORD w_res;
                g_ipc_shm->cmd = SM5_DLSS_CMD_RUN_FRAME;
                MemoryBarrier();
                SetEvent(g_ipc_evt_req);
                w_res = dlss_wait_host_done(2000u);
                if (w_res == WAIT_OBJECT_0 && g_ipc_shm->status == 0) {
                    ran_ngx = 1;
                    g_cfg.stat_ngx_eval_res    = g_ipc_shm->ngx_eval_result;
                    g_cfg.stat_host_total_us   = g_ipc_shm->host_total_us;
                    g_cfg.stat_host_cs_gpu_us  = g_ipc_shm->host_cs_gpu_us;
                    g_cfg.stat_host_ngx_gpu_us = g_ipc_shm->host_ngx_gpu_us;
                    if (use_async) {
                        g_pipe_has_out0 = 1;
                        g_pipe_out0_sr  = sr_active;
                    }
                } else {
                    SM5_LOGW("dlss", "host64 RUN_FRAME failed (wait=%lu status=%d eval=0x%08X); passthrough fallback",
                             (unsigned long)w_res,
                             g_ipc_shm ? g_ipc_shm->status : -99,
                             g_ipc_shm ? g_ipc_shm->ngx_eval_result : 0u);
                    dlss_host_teardown(0);
                    g_host_failed = 1;
                    dlss_pipe_reset_state();
                }
            } else {
                dlss_host_teardown(0);
                g_host_failed = 1;
                dlss_pipe_reset_state();
            }
            QueryPerformanceCounter(&t_ipc1);

            if (g_qpc_freq.QuadPart > 0) {
                g_cfg.stat_d3d9_sync_us =
                    (uint32_t)(((t_sync1.QuadPart - t_sync0.QuadPart) * 1000000LL) / g_qpc_freq.QuadPart);
                g_cfg.stat_ipc_us =
                    (uint32_t)(((t_ipc1.QuadPart - t_ipc0.QuadPart) * 1000000LL) / g_qpc_freq.QuadPart);
            }
        }
    }

    /* Upsample DS_lowres[display_slot] -> full-res RT[6] matching displayed frame */
    if (g_cfg.profile_gpu && g_ts_q[g_ts_bank][4])
        g_ts_q[g_ts_bank][4]->lpVtbl->Issue(g_ts_q[g_ts_bank][4], D3DISSUE_END);
    if (!depth_up_done && display_sr_up && g_cfg.sr_depth_upsample && g_ds_lowres_tex[display_slot]) {
        dlss_upsample_depth_to_rt6(rawdev, (IDirect3DBaseTexture9 *)g_ds_lowres_tex[display_slot],
                                   orig_rt_raw, orig_ds_raw, dw, dh);
        depth_up_done = 1;
    }
    if (g_cfg.profile_gpu && g_ts_q[g_ts_bank][5])
        g_ts_q[g_ts_bank][5]->lpVtbl->Issue(g_ts_q[g_ts_bank][5], D3DISSUE_END);

    if (sr_active) {
        rawdev->lpVtbl->SetViewport(rawdev, &saved_dw_vp);
        rawdev->lpVtbl->SetScissorRect(rawdev, &saved_dw_scis);
    }

    /* Final output -> game's full-res orig_rt */
    if (g_cfg.debug_view == 1 && depth_ok) {
        out_surf = g_depth_surf[cur_slot];
        out_flt  = sr_active ? D3DTEXF_POINT : D3DTEXF_NONE;
        rawdev->lpVtbl->StretchRect(rawdev, out_surf, NULL, orig_rt_raw, NULL, out_flt);
    } else if (g_color_is_fp16) {
        IDirect3DTexture9 *post_tex = (ran_ngx && g_out_tex[display_slot]) ? g_out_tex[display_slot] : g_color_tex[cur_slot];
        int post_w = (ran_ngx && g_out_tex[display_slot]) ? dw : rw;
        int post_h = (ran_ngx && g_out_tex[display_slot]) ? dh : rh;
        if (g_cfg.debug_view >= 2)
            gfx_hdr_blit_to_ldr(rawdev, post_tex, post_w, post_h, NULL, orig_rt_raw, dw, dh, NULL, 0);
        else
            gfx_hdr_run_postfx(rawdev, post_tex, post_w, post_h, orig_rt_raw, dw, dh, view_idx);
    } else {
        if (ran_ngx && g_out_surf[display_slot]) {
            out_surf = g_out_surf[display_slot];
            out_flt  = D3DTEXF_NONE;
        } else {
            out_surf = g_color_surf[cur_slot];
            out_flt  = sr_active ? D3DTEXF_LINEAR : D3DTEXF_NONE;
        }
        rawdev->lpVtbl->StretchRect(rawdev, out_surf, NULL, orig_rt_raw, NULL, out_flt);
    }

    if (g_cfg.profile_gpu && g_ts_q[g_ts_bank][6] && g_ts_disj_q[g_ts_bank]) {
        int nb;
        g_ts_q[g_ts_bank][6]->lpVtbl->Issue(g_ts_q[g_ts_bank][6], D3DISSUE_END);
        g_ts_disj_q[g_ts_bank]->lpVtbl->Issue(g_ts_disj_q[g_ts_bank], D3DISSUE_END);
        g_ts_open[g_ts_bank]  = 0;
        g_ts_valid[g_ts_bank] = 1;
        g_ts_bank ^= 1;
        nb = g_ts_bank;
        if (g_ts_disj_q[nb] && !g_ts_valid[nb]) {
            g_ts_disj_q[nb]->lpVtbl->Issue(g_ts_disj_q[nb], D3DISSUE_BEGIN);
            if (g_ts_freq_q)
                g_ts_freq_q->lpVtbl->Issue(g_ts_freq_q, D3DISSUE_END);
            g_ts_open[nb]     = 1;
            g_ts_sh_valid[nb] = 0;
            g_ts_es_valid[nb] = 0;
        }
    }

    /* ---- 8. Restore top-of-stack RT/DS record & full-res D3D9 bindings cleanly ---- */
    cur[2] = (uint32_t)(uintptr_t)orig_ds;
    cur[3] = (uint32_t)(uintptr_t)orig_rt;
    *(void **)((char *)ksg_dev + SM5_OFF_DX9DEV_CUR_RT0) = orig_rt;

    rawdev->lpVtbl->SetDepthStencilSurface(rawdev, NULL);
    rawdev->lpVtbl->SetRenderTarget(rawdev, 0u, orig_rt_raw);
    rawdev->lpVtbl->SetDepthStencilSurface(rawdev, orig_ds_raw);
    if (sr_active) {
        rawdev->lpVtbl->SetViewport(rawdev, &saved_dw_vp);
        rawdev->lpVtbl->SetScissorRect(rawdev, &saved_dw_scis);
    }

    cached[2] = cur[2];
    cached[3] = cur[3];
    *((unsigned char *)ksg_dev + SM5_OFF_DX9DEV_RT_DIRTY0) = 0;
    *((unsigned char *)ksg_dev + SM5_OFF_DX9DEV_RT_DIRTY1) = 0;

    /* ---- 9. Publish telemetry & commit temporal history ---- */
    QueryPerformanceCounter(&t_end);

    g_cfg.stat_active         = 1;
    g_cfg.stat_active_mipbias = eff_mipbias;
    g_cfg.stat_jitter_phase   = g_jitter_phase;
    g_cfg.stat_cur_jx         = jx_eff;
    g_cfg.stat_cur_jy         = jy_eff;
    g_cfg.stat_reset_flag     = reset_flag;
    g_cfg.stat_reset_reason   = reset_reason;
    g_cfg.stat_depth_ok       = depth_ok;
    g_cfg.stat_m1_ok          = m1_ok;
    g_cfg.stat_m1_us          = m1_st.rec_us;
    g_cfg.stat_m1_recorded    = m1_st.draws_recorded;
    g_cfg.stat_m1_replayed    = m1_st.draws_replayed;
    g_cfg.stat_m1_skipped     = m1_st.draws_skipped_same;
    g_cfg.stat_m1_dist_skip   = m1_st.draws_skipped_dist;
    g_cfg.stat_m1_skin        = m1_st.draws_skin;
    g_cfg.stat_m1_rigid       = m1_st.draws_rigid;
    g_cfg.stat_m1_cloth       = m1_st.draws_cloth;
    g_cfg.stat_m1_stage_dyn   = m1_st.draws_stage_dyn;
    g_cfg.stat_m1_overflows   = m1_st.overflows;
    g_cfg.stat_frame_idx++;

    if (have_cam) {
        memcpy(g_prev_eye,      eye,       sizeof(eye));
        memcpy(g_prev_fwd,      fwd,       sizeof(fwd));
        g_prev_fov = fov;
        memcpy(g_prev_view,     orig_view, sizeof(orig_view));
        memcpy(g_prev_proj,     orig_proj, sizeof(orig_proj));
        memcpy(g_prev_unjit_vp, orig_vp,   sizeof(orig_vp));
        g_has_prev_cam = 1;
    }

    g_jitter_phase = (g_jitter_phase + 1) % n_phases;

    if (g_qpc_freq.QuadPart > 0) {
        LONGLONG draw_ticks = t_draw1.QuadPart - t_draw0.QuadPart;
        LONGLONG overhead_ticks = (t_draw0.QuadPart - t_start.QuadPart) +
                                  (t_end.QuadPart - t_draw1.QuadPart);
        if (draw_ticks < 0) draw_ticks = 0;
        if (overhead_ticks < 0) overhead_ticks = 0;
        g_cfg.stat_draw_us  = (uint32_t)((draw_ticks * 1000000LL) / g_qpc_freq.QuadPart);
        g_cfg.stat_total_us = (uint32_t)((overhead_ticks * 1000000LL) / g_qpc_freq.QuadPart);
    }

    if (g_cfg.verbose_log && (g_cfg.stat_frame_idx % 120u) == 1u) {
        SM5_LOGI("dlss", "frame=%u %dx%d->%dx%d(m%d) fps=%.1f draw=%uus ngx=%d(P%d) ph=%d/%d rst=%d(0x%X) dep=%d(%uus/up=%uus) m1=%d(%u/%u dskip=%u sk=%u cl=%u %uus) sync=%uus ipc=%uus host=%uus ovh=%uus bias=%.2f",
                 g_cfg.stat_frame_idx, rw, rh, dw, dh, g_pipe_mode,
                 (double)g_cfg.stat_fps_x10 * 0.1,
                 g_cfg.stat_draw_us, ran_ngx, g_pipe_preset,
                 g_cfg.stat_jitter_phase, n_phases,
                 reset_flag, reset_reason,
                 depth_ok, g_cfg.stat_depth_us, g_cfg.stat_depth_up_us,
                 m1_ok, m1_st.draws_replayed, m1_st.draws_recorded,
                 m1_st.draws_skipped_dist, m1_st.draws_skin, m1_st.draws_cloth, m1_st.rec_us,
                 g_cfg.stat_d3d9_sync_us, g_cfg.stat_ipc_us, g_cfg.stat_host_total_us,
                 g_cfg.stat_total_us, (double)eff_mipbias);
        if (g_cfg.profile_gpu) {
            SM5_LOGI("dlss", "GPU: pre=%uus(pfx=%u+idle=%u+sh=%u+clr=%u) 3d=%uus m1=%uus dep=%uus up=%uus blit=%uus | hostCS=%uus hostNGX=%uus | sync=%d lat=%d prio=%+d",
                     g_cfg.stat_gpu_pre_us, g_cfg.stat_gpu_postfx_us, g_cfg.stat_gpu_idle_us,
                     g_cfg.stat_gpu_shadow_us, g_cfg.stat_gpu_clear_us,
                     g_cfg.stat_gpu_3d_us, g_cfg.stat_gpu_m1_us, g_cfg.stat_gpu_dep_us,
                     g_cfg.stat_gpu_up_us, g_cfg.stat_gpu_blit_us,
                     g_cfg.stat_host_cs_gpu_us, g_cfg.stat_host_ngx_gpu_us,
                     g_cfg.sync_mode, g_cfg.max_frame_latency, g_cfg.d3d9_gpu_prio);
        }
    }

    return ret;
}

/* ---- d3d_hub & d3d_scene_pipe Subscribers ---- */

static void dlss_hub_on_pre_reset(void *ksg_dev, int b_full)
{
    (void)ksg_dev;
    (void)b_full;
    dlss_release_resources("device-reset", 1);
}

static void dlss_hub_on_rt_release(void *rt_chain)
{
    (void)rt_chain;
    dlss_release_resources("rt-release", 0);
}

static int dlss_pipe_should_run(int view_idx, int is_2p)
{
    if (!g_cfg.live_enable) {
        dlss_pipe_reset_state();
        g_need_reset = 1;
        g_reset_pending |= DLSS_RST_REENABLE;
        g_cfg.stat_active = 0;
        return 0;
    }
    if (view_idx != 0 || is_2p) {
        dlss_pipe_reset_state();
        g_cfg.stat_2p_bypasses++;
        g_need_reset = 1;
        g_reset_pending |= DLSS_RST_REENABLE;
        g_cfg.stat_active = 0;
        if (!g_2p_logged) {
            g_2p_logged = 1;
            SM5_LOGI("dlss", "2P split-screen detected (view=%d); bypassing DLSS cleanly", view_idx);
        }
        return 0;
    }
    return 1;
}

static char dlss_pipe_draw_view(int view_idx, d3d_pfn_draw_view_t fn_orig)
{
    return dlss_draw_player_view(view_idx, fn_orig);
}

static int dlss_pipe_stretch_rect(void *ksg_dev, int idx, const RECT *src_rect,
                                  void *dst_wrap, const RECT *dst_rect, int *out_ret)
{
    if (!g_sr_in_view && !g_hdr_in_view)
        return 0;
    if (out_ret)
        *out_ret = dlss_stretch_rect_c(ksg_dev, idx, src_rect, dst_wrap, dst_rect);
    return 1;
}

/* ---- Boot, Dependency Pre-Declaration & Shutdown ---- */

static void dlss_restore_text(uintptr_t va, const uint8_t *orig, size_t len)
{
    DWORD oldp = 0;
    void *p = (void *)va;
    if (VirtualProtect(p, len, PAGE_EXECUTE_READWRITE, &oldp)) {
        memcpy(p, orig, len);
        FlushInstructionCache(GetCurrentProcess(), p, len);
        VirtualProtect(p, len, oldp, &oldp);
    }
}

static int dlss_can_install(void)
{
    if (!g_cfg.boot_enable)
        return 0;
    if (!d3d_hub_is_active() || !d3d_scene_pipe_is_active())
        return 0;
    if (!g_va.gfx.va_dlss_flare_quad_call || !g_va.gfx.fn_emit_quad_from_rect ||
        !g_va.gfx.va_dlss_endscene_call   || !g_va.gfx.fn_dx9_endscene ||
        !g_va.d3d.dat_dx9dev_ptr || !g_va.gfx.dat_rt_chain_ptr ||
        !g_va.fps.dat_view_ctx_ptr || !gfx_vel_m1_can_install())
        return 0;
    return 1;
}

void gfx_dlss_request_deps(void)
{
    if (!dlss_can_install())
        return;
    gfx_depth_request_intz("dlss");
    gfx_msaa_set_external_disable("Upscale.Enable=1 (DLSS/DLAA active)");
}

int gfx_dlss_install(void)
{
    uint32_t mark;
    uint8_t orig_flare[5], orig_es[5];
    d3d_hub_lifecycle_t lc;
    d3d_hub_present_sub_t pres;
    d3d_pipe_backend_t be;

    if (g_dlss_active)
        return 1;

    QueryPerformanceFrequency(&g_qpc_freq);

    if (!g_cfg.boot_enable) {
        SM5_LOGI("dlss", "Disabled (Upscale.Enable=0) -> 0 hooks, 0 memory, 0 host64");
        return 0;
    }

    if (!dlss_can_install()) {
        SM5_LOGW("dlss", "Incomplete VA profile or inactive d3d_hub/d3d_scene_pipe -> skipped");
        return 0;
    }

    /* Legacy SM5GFX_DLSS_BACKEND=off & SM5GFX_DLSS_MIPBIAS env compatibility */
    {
        char bbuf[32];
        DWORD bn = GetEnvironmentVariableA("SM5GFX_DLSS_BACKEND", bbuf, (DWORD)sizeof(bbuf) - 1);
        if (bn > 0 && bn < sizeof(bbuf) - 1) {
            bbuf[bn] = '\0';
            if (_stricmp(bbuf, "off") == 0)
                g_cfg.backend = DLSS_BACKEND_PASSTHROUGH;
        }
    }
    {
        char mbuf[32];
        DWORD mn = GetEnvironmentVariableA("SM5GFX_DLSS_MIPBIAS", mbuf, (DWORD)sizeof(mbuf) - 1);
        if (mn > 0 && mn < sizeof(mbuf) - 1) {
            mbuf[mn] = '\0';
            if (_stricmp(mbuf, "auto") == 0) {
                g_cfg.sr_mipbias_auto = 1;
            } else {
                char *endp = NULL;
                double v = strtod(mbuf, &endp);
                if (endp && endp != mbuf) {
                    if (v < -4.0) v = -4.0;
                    if (v >  0.0) v =  0.0;
                    g_cfg.sr_mipbias_auto     = 0;
                    g_cfg.sr_mipbias_override = (float)v;
                }
            }
        }
    }

    /* Atomic pre-check of the 2 direct hooks before installing velocity_m1 or writing any bytes */
    if (!sm5_hook_verify_rel32_target(g_va.gfx.va_dlss_flare_quad_call, 0xE8u,
                                      g_va.gfx.fn_emit_quad_from_rect) ||
        !sm5_hook_verify_rel32_target(g_va.gfx.va_dlss_endscene_call, 0xE8u,
                                      g_va.gfx.fn_dx9_endscene)) {
        SM5_LOGE("dlss", "Pre-check failed -> 0 dlss hooks installed");
        return 0;
    }

    /* Install velocity_m1 first (atomic pre-check + VirtualAlloc + full .text rollback on failure) */
    if (!gfx_vel_m1_install()) {
        SM5_LOGE("dlss", "velocity_m1 install failed -> 0 dlss hooks installed");
        return 0;
    }

    g_fn_emit_quad = g_va.gfx.fn_emit_quad_from_rect;
    g_fn_endscene  = g_va.gfx.fn_dx9_endscene;
    memcpy(orig_flare, (const void *)g_va.gfx.va_dlss_flare_quad_call, 5);
    memcpy(orig_es,    (const void *)g_va.gfx.va_dlss_endscene_call,   5);

    mark = sm5_hook_region_mark();
    if (!sm5_hook_patch_rel_call(g_va.gfx.va_dlss_flare_quad_call, (void *)stub_dlss_flare_quad,
                                 g_va.gfx.fn_emit_quad_from_rect, &g_fn_emit_quad, "dlss.flare_quad")) {
        sm5_hook_rollback_regions(mark);
        gfx_vel_m1_shutdown(0);
        SM5_LOGE("dlss", "Direct hook flare_quad install failed");
        return 0;
    }
    if (!sm5_hook_patch_rel_call(g_va.gfx.va_dlss_endscene_call, (void *)stub_dlss_endscene,
                                 g_va.gfx.fn_dx9_endscene, &g_fn_endscene, "dlss.endscene")) {
        dlss_restore_text(g_va.gfx.va_dlss_flare_quad_call, orig_flare, 5);
        sm5_hook_rollback_regions(mark);
        gfx_vel_m1_shutdown(0);
        SM5_LOGE("dlss", "Direct hook endscene install failed -> restored .text");
        return 0;
    }
    (void)orig_es;

    memset(&lc, 0, sizeof(lc));
    lc.name                = "dlss_client";
    lc.on_pre_reset        = dlss_hub_on_pre_reset;
    lc.on_rt_chain_release = dlss_hub_on_rt_release;
    d3d_hub_reg_lifecycle(&lc);

    memset(&pres, 0, sizeof(pres));
    pres.name            = "dlss_client";
    pres.on_pre_present  = dlss_hub_on_pre_present;
    pres.on_post_present = dlss_hub_on_post_present;
    d3d_hub_reg_present(&pres);

    memset(&be, 0, sizeof(be));
    be.name         = "dlss_client";
    be.should_run   = dlss_pipe_should_run;
    be.draw_view    = dlss_pipe_draw_view;
    be.stretch_rect = dlss_pipe_stretch_rect;
    d3d_scene_pipe_reg_dlss(&be);

    d3d_rt_scale_set_render_dim_cb(gfx_dlss_get_expected_render_dim);
    gfx_pbr_set_sr_mipbias_cb(gfx_vel_m1_get_sr_mipbias);
    gfx_shadow_cascade_set_pass_cb(dlss_on_shadow_begin, dlss_on_shadow_end);

    g_dlss_active = 1;
    SM5_LOGI("dlss", "ACTIVE (2 direct hooks + 4 M1 hooks + d3d_hub/scene_pipe) mode=%s scale=%.2f backend=%s preset=%s sync=%d mv=%d",
             (g_cfg.mode >= 0 && g_cfg.mode < 5) ? k_mode_names[g_cfg.mode] : "?",
             (double)g_cfg.custom_scale,
             (g_cfg.backend >= 0 && g_cfg.backend < 2) ? k_backend_names[g_cfg.backend] : "?",
             (g_cfg.preset_idx >= 0 && g_cfg.preset_idx < 5) ? k_preset_names[g_cfg.preset_idx] : "?",
             g_cfg.sync_mode, g_cfg.mv_mode);
    return 1;
}

void gfx_dlss_shutdown(int proc_term)
{
    if (!g_dlss_active)
        return;

    SM5_LOGI("dlss", "stats: frames=%u resets=%u 2p_bypass=%u sr_stretch=%u sr_flare=%u",
             g_cfg.stat_frame_idx, g_cfg.stat_reset_count, g_cfg.stat_2p_bypasses,
             g_cfg.stat_sr_stretch_cnt, g_cfg.stat_sr_flare_cnt);

    gfx_shadow_cascade_set_pass_cb(NULL, NULL);
    gfx_pbr_set_sr_mipbias_cb(NULL);
    d3d_rt_scale_set_render_dim_cb(NULL);

    if (!proc_term) {
        dlss_release_resources("shutdown", 1);
        dlss_host_teardown(1);
    } else {
        /* Process terminating: host64 exits automatically on parent handle signal; just close handles */
        if (g_host_proc)    { CloseHandle(g_host_proc);    g_host_proc = NULL; }
        if (g_ipc_shm)      { UnmapViewOfFile(g_ipc_shm);  g_ipc_shm = NULL; }
        if (g_ipc_evt_done) { CloseHandle(g_ipc_evt_done); g_ipc_evt_done = NULL; }
        if (g_ipc_evt_req)  { CloseHandle(g_ipc_evt_req);  g_ipc_evt_req = NULL; }
        if (g_ipc_map)      { CloseHandle(g_ipc_map);      g_ipc_map = NULL; }
    }
    gfx_vel_m1_shutdown(proc_term);
    g_dlss_active = 0;
}

int gfx_dlss_is_active(void)
{
    return g_dlss_active;
}
