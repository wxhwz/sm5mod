/* ============================================================================
 * fps_internal.h - Shared Internal State & Sub-Module API for src/fps/
 * ============================================================================ */
#ifndef SM5_FPS_INTERNAL_H
#define SM5_FPS_INTERNAL_H

#include "sm5_core.h"
#include "sm5_va.h"

#include <string.h>
#include <math.h>
#include <xmmintrin.h>
#include <emmintrin.h>

/* ---- Interpolation Subsystem Bitmask Flags (100% compatible with legacy IFLAGS) ---- */
#define FPS_IFLAG_CAM          (1u << 0)  /* 1P/2P camera interpolation */
#define FPS_IFLAG_MAT          (1u << 1)  /* Bone/skin matrix bank interpolation */
#define FPS_IFLAG_HUD_PROJ     (1u << 2)  /* 120Hz+ overhead HP/nameplate projection */
#define FPS_IFLAG_FADE30       (1u << 3)  /* Gate FadeTimer30 to 60Hz Sim frames */
#define FPS_IFLAG_FBBLUR       (1u << 4)  /* Scale FeedbackBlur decay rate to render FPS */
#define FPS_IFLAG_CLOTH        (1u << 5)  /* CClothObject vertex interpolation */
#define FPS_IFLAG_ENV_TIME     (1u << 6)  /* c29 wind/water + PTShimmer + cloud yaw */
#define FPS_IFLAG_FRUSTUM_PAD  (1u << 7)  /* 4-site frustum culling FOV padding */
#define FPS_IFLAG_EFFECTS      (1u << 8)  /* M4 BattleHeap CEffectContainer & display list */
#define FPS_IFLAG_RIBBONS      (1u << 9)  /* M4 35 CLocusEffect weapon/joint ribbons */
#define FPS_IFLAG_WEATHER      (1u << 10) /* M4 CWeatherEffectManager particles */
#define FPS_IFLAG_STAGE_DYN    (1u << 11) /* M4 p_scene dynamic stage objects + CustomPT */
#define FPS_IFLAG_DEFAULT_ALL  (0xFFFu)

#define FPS_PI_F 3.14159265358979323846f

/* Shared engine arena/bank descriptor (CActionMgrComposite & CScene) */
typedef struct {
    uint8_t *base;
    uint32_t cursor;
    uint32_t capacity;
} fps_bank_desc_t;

/* ---- Runtime Configuration & Live Telemetry ---- */
typedef struct {
    /* [FPS] User-configurable settings (registered via sm5_param) */
    int   enabled;
    int   target_fps;              /* 0=passthrough 60, 120, 144, 165, 240, -1=uncapped */
    int   interp_enable;
    int   interp_flags;            /* bitmask of FPS_IFLAG_* */
    int   max_sim_ticks;           /* clamp 1..6, default 3 */
    int   jit_input;               /* 1 = defer input poll until first sim tick */
    int   pacer_spin_us;           /* hybrid sleep+spin tail in microseconds */
    float frustum_pad_deg;         /* degrees added to culling FOV (0..30) */
    float unit_interp_dist;        /* 0=unlimited; >0 skips ultra-far generic soldier bone interp when UnitCap>150 */
    int   shadow_rate_div;         /* -1=auto split Near+Far60, -2=Near+Far30, 0=every frame, 1=60Hz, 2=30Hz */
    int   shadow_unit_cull_enable;
    int   fx_render_rate;          /* 1 = async render-rate BattleHeap FX */

    /* Read-only live telemetry */
    int   cur_mode;
    int   battle_active;
    float fps_render_ema;
    float fps_sim_ema;
    float alpha_last;
    int   bone_jobs_last;
    int   cloth_objs_last;
    int   fx_conts_last;
    int   ribbon_active_last;
    int   weather_parts_last;
    int   stage_dyn_last;
    int   shadow_near_runs;
    int   shadow_far_skips;
    int   shadow_full_runs;
    int   shadow_unit_cull_kept;
    int   shadow_unit_cull_total;
    int   mode_resets;
} fps_cfg_t;

typedef struct {
    volatile int32_t battle_active;
    int              in_sim_tick;
    int              in_draw_pass;
    int              cur_sim_ticks;
    uint32_t         sim_tick_seq;
    uint32_t         render_frame_idx;
    int64_t          qpc_freq;
    double           inv_qpc_freq;
    int64_t          last_dt_use_qpc;
    int              cam_num_views;
    double           win_interp_us_sum;
    uint32_t         win_interp_calls;
    double           win_fx_us_sum;
    uint32_t         win_fx_calls;
    double           win_shadow_ms_sum;
    uint32_t         win_shadow_calls;
    double           win_shadow_near_ms_sum;
    uint32_t         win_shadow_near_calls;
} fps_state_t;

extern fps_cfg_t   g_fps_cfg;
extern fps_state_t g_fps_state;

/* ---- Shared Inline Helpers ---- */

static inline int64_t fps_qpc_now(void)
{
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

static inline float fps_lerp_angle(float a, float b, float t)
{
    float d = b - a;
    while (d >  FPS_PI_F) d -= 2.0f * FPS_PI_F;
    while (d < -FPS_PI_F) d += 2.0f * FPS_PI_F;
    return a + d * t;
}

static inline void fps_lerp_vec4_sse2(float *dst, const float *prev, const float *cur,
                                      uint32_t n_vec4, float alpha)
{
    if (alpha <= 0.0005f) {
        memcpy(dst, prev, (size_t)n_vec4 * 16u);
        return;
    }
    if (alpha >= 0.9995f) {
        memcpy(dst, cur, (size_t)n_vec4 * 16u);
        return;
    }
    {
        __m128 va = _mm_set1_ps(alpha);
        uint32_t i = 0;
        for (; i + 4u <= n_vec4; i += 4u) {
            __m128 p0 = _mm_loadu_ps(prev + 0);
            __m128 c0 = _mm_loadu_ps(cur  + 0);
            __m128 p1 = _mm_loadu_ps(prev + 4);
            __m128 c1 = _mm_loadu_ps(cur  + 4);
            __m128 p2 = _mm_loadu_ps(prev + 8);
            __m128 c2 = _mm_loadu_ps(cur  + 8);
            __m128 p3 = _mm_loadu_ps(prev + 12);
            __m128 c3 = _mm_loadu_ps(cur  + 12);
            _mm_storeu_ps(dst + 0,  _mm_add_ps(p0, _mm_mul_ps(_mm_sub_ps(c0, p0), va)));
            _mm_storeu_ps(dst + 4,  _mm_add_ps(p1, _mm_mul_ps(_mm_sub_ps(c1, p1), va)));
            _mm_storeu_ps(dst + 8,  _mm_add_ps(p2, _mm_mul_ps(_mm_sub_ps(c2, p2), va)));
            _mm_storeu_ps(dst + 12, _mm_add_ps(p3, _mm_mul_ps(_mm_sub_ps(c3, p3), va)));
            dst += 16; prev += 16; cur += 16;
        }
        for (; i < n_vec4; i++) {
            __m128 p0 = _mm_loadu_ps(prev);
            __m128 c0 = _mm_loadu_ps(cur);
            _mm_storeu_ps(dst, _mm_add_ps(p0, _mm_mul_ps(_mm_sub_ps(c0, p0), va)));
            dst += 4; prev += 4; cur += 4;
        }
    }
}

static inline int fps_get_num_views(void)
{
    uint32_t *stage_rt;
    if (!g_va.fps.dat_stage_rt_ptr) return 1;
    stage_rt = *(uint32_t * const *)(uintptr_t)g_va.fps.dat_stage_rt_ptr;
    if (sm5_is_valid_ptr(stage_rt) && ((*stage_rt) & 1u) != 0u)
        return 2;
    return 1;
}

static inline void *fps_get_composite(void)
{
    uint8_t *amgr;
    if (!g_va.fps.dat_action_mgr_ptr) return NULL;
    amgr = *(uint8_t * const *)(uintptr_t)g_va.fps.dat_action_mgr_ptr;
    if (!sm5_is_valid_ptr(amgr)) return NULL;
    return *(void * const *)(amgr + 0x0Cu);
}

/* ---- Sub-module interfaces ---- */

/* fps_interp_cam.c */
int  fps_cam_install(void);
void fps_cam_capture_after_sim(int sim_ticks, int nviews);
int  fps_cam_apply_before_draw(float alpha, uint32_t flags);
void fps_cam_restore_live(void);
void fps_cam_invalidate(int restore_live);
int  fps_cam_is_dirty(void);
void fps_cam_reproject_hud(int nviews);
int  fps_cam_get_eye_xz(int view_idx, float *out_x, float *out_z);

/* fps_interp_unit.c */
int  fps_unit_install(void);
void fps_unit_shutdown(int process_terminating);
void fps_unit_capture_after_sim(int sim_ticks);
int  fps_unit_apply_before_draw(float alpha, uint32_t flags);
void fps_unit_restore_live(void);
void fps_unit_invalidate(int restore_live);
int  fps_unit_is_dirty(void);

/* fps_interp_fx.c */
int  fps_fx_install(void);
void fps_fx_shutdown(int process_terminating);
void fps_fx_capture_after_sim(int sim_ticks, int nviews);
int  fps_fx_apply_before_draw(float alpha, uint32_t flags);
void fps_fx_dispatch_async_for_draw(void);
void fps_fx_restore_live(void);
void fps_fx_invalidate(int restore_live);
int  fps_fx_is_dirty(void);

/* fps_shadow_rate.c */
int  fps_shadow_install(void);
void fps_shadow_shutdown(void);
void fps_shadow_on_sim_ticks(int sim_ticks);
void fps_shadow_invalidate(void);

#endif /* SM5_FPS_INTERNAL_H */
