/* ============================================================================
 * fps_pacer.c - Decoupled 60Hz Simulation + High-FPS Pacer & Interpolation Hub
 *
 * Coordinates all src/fps/ sub-modules via frame_loop callbacks + 2 direct
 * hooks (va_frametick_call 0x40CEE7, va_input_update_call 0x40D1F1):
 *   - Exact 64-bit integer 60.000 Hz accumulator (immune to D3D9 24-bit x87)
 *   - Present-anchored zero-drift smooth clock (20% EMA + 25% error feedback)
 *   - Hybrid Sleep + QPC _mm_pause() pacer with lazy winmm.dll timer resolution
 *   - Seamless cooperation with video_pacer (vid_pacer_is_active()) during FMVs
 *   - JIT Pre-Sim DirectInput polling (0x40D1F1)
 * ============================================================================ */
#include "fps_pacer.h"
#include "fps_internal.h"
#include "frame_loop.h"
#include "video_pacer.h"
#include "gfx/shadow/shadow_cascade.h"
#include "sm5_hook.h"
#include "sm5_log.h"
#include "sm5_param.h"

#include <stddef.h>

/* ---- Engine FrameTiming struct @ dat_frame_timing (TW 0x00756060) ---- */
typedef struct {
    float    f_smoothed_delta;  /* +0x00 */
    float    f_scale;           /* +0x04 (60.0f) */
    int64_t  n_last_qpc;        /* +0x08 */
    int64_t  n_cap_qpc;         /* +0x10 */
    float    f_frame_seconds;   /* +0x18 */
    float    f_elapsed_seconds; /* +0x1C */
    float    f_scaled_frame;    /* +0x20 */
    float    f_frame_delta;     /* +0x24 */
    uint8_t  b_skip_flag;       /* +0x28 */
    uint8_t  _pad29[3];         /* +0x29 */
    float    f_frame_step;      /* +0x2C */
    uint16_t b_battle_sim_tick; /* +0x30 */
} fps_frame_timing_t;

_Static_assert(offsetof(fps_frame_timing_t, n_last_qpc) == 0x08, "n_last_qpc offset");
_Static_assert(offsetof(fps_frame_timing_t, f_frame_delta) == 0x24, "f_frame_delta offset");
_Static_assert(offsetof(fps_frame_timing_t, b_battle_sim_tick) == 0x30, "b_battle_sim_tick offset");

/* ---- Shared Global Config & State ---- */

fps_cfg_t g_fps_cfg = {
    .enabled                 = 1,
    .target_fps              = -1,
    .interp_enable           = 1,
    .interp_flags            = (int)FPS_IFLAG_DEFAULT_ALL,
    .max_sim_ticks           = 3,
    .jit_input               = 1,
    .pacer_spin_us           = 1500,
    .frustum_pad_deg         = 6.0f,
    .unit_interp_dist        = 5500.0f,
    .shadow_rate_div         = -1,
    .shadow_unit_cull_enable = 1,
    .fx_render_rate          = 1,
    .cur_mode                = -1
};

fps_state_t g_fps_state;

/* ---- Internal Timing, Pacer & Lazy winmm.dll State ---- */

static int      g_fps_installed = 0;
static int      g_was_battle_active = 0;
static int      g_first_battle_frame = 1;
static int      g_input_deferred = 0;

static int64_t  g_last_sim_qpc = 0;
static int64_t  g_sim_clock_base_qpc = 0;
static int64_t  g_dt_ema_qpc = 0;
static int64_t  g_clock_err_qpc = 0;
static int64_t  g_sim_acc_60 = 0;

static int64_t  g_pacer_base_qpc = 0;
static int64_t  g_pacer_frame_idx = 0;
static int      g_pacer_last_target = 0;
static int64_t  g_pacer_last_qpc = 0;

static int64_t  g_present_t0_qpc = 0;
static int64_t  g_present_qpc_cur = 0;

static int64_t  g_stat_win_start_qpc = 0;
static uint32_t g_stat_win_renders = 0;
static uint32_t g_stat_win_sim_ticks = 0;

/* Lazy winmm.dll timer resolution (keeps winmm.dll out of static IAT!) */
typedef UINT (WINAPI *pfn_time_period_t)(UINT uPeriod);
static HMODULE           g_h_winmm = NULL;
static pfn_time_period_t g_pfn_time_begin_period = NULL;
static pfn_time_period_t g_pfn_time_end_period = NULL;
static int               g_time_period_active = 0;

/* Dynamic target VAs for naked stubs */
static uint32_t __attribute__((used)) g_fps_frametick_fn_va = 0;
static uint32_t __attribute__((used)) g_fps_input_fn_va = 0;

static void fps_set_time_period(int enable)
{
    if (enable && !g_time_period_active) {
        if (!g_pfn_time_begin_period) {
            g_h_winmm = LoadLibraryA("winmm.dll");
            if (g_h_winmm) {
                g_pfn_time_begin_period =
                    (pfn_time_period_t)(void *)GetProcAddress(g_h_winmm, "timeBeginPeriod");
                g_pfn_time_end_period =
                    (pfn_time_period_t)(void *)GetProcAddress(g_h_winmm, "timeEndPeriod");
            }
        }
        if (g_pfn_time_begin_period) {
            g_pfn_time_begin_period(1u);
            g_time_period_active = 1;
        }
    } else if (!enable && g_time_period_active) {
        if (g_pfn_time_end_period)
            g_pfn_time_end_period(1u);
        g_time_period_active = 0;
    }
}

/* ---- State Helpers ---- */

static int fps_any_live_dirty(void)
{
    return fps_cam_is_dirty() || fps_unit_is_dirty() || fps_fx_is_dirty();
}

static void fps_restore_all_live(void)
{
    fps_cam_restore_live();
    fps_unit_restore_live();
    fps_fx_restore_live();
}

static void fps_reset_timing_state(int count_mode_reset, int restore_live)
{
    fps_cam_invalidate(restore_live);
    fps_unit_invalidate(restore_live);
    fps_fx_invalidate(restore_live);
    fps_shadow_invalidate();

    g_first_battle_frame = 1;
    g_last_sim_qpc = 0;
    g_sim_clock_base_qpc = 0;
    g_dt_ema_qpc = 0;
    g_clock_err_qpc = 0;
    g_sim_acc_60 = 0;
    g_pacer_base_qpc = 0;
    g_pacer_frame_idx = 0;
    g_fps_state.cur_sim_ticks = 1;
    g_fps_state.last_dt_use_qpc = 0;
    g_fps_cfg.alpha_last = 0.0f;
    if (count_mode_reset)
        g_fps_cfg.mode_resets++;
}

static int fps_is_battle_eligible(const void *self)
{
    int32_t mode;
    uint32_t *stage_rt;

    if (!sm5_is_valid_ptr(self)) return 0;
    mode = *(const int32_t *)((const uint8_t *)self + 0x10);
    g_fps_cfg.cur_mode = (int)mode;

    if (!g_fps_cfg.enabled) return 0;
    if (g_fps_cfg.target_fps == 0) return 0; /* 0 = stock 60Hz passthrough */
    if (mode != 0) return 0;                 /* 0 = active battle */
    if (vid_pacer_is_active()) return 0;

    if (g_va.fps.dat_movie_ctx_ptr) {
        if (*(void * const *)(uintptr_t)g_va.fps.dat_movie_ctx_ptr != NULL)
            return 0;
    }

    if (g_va.fps.dat_stage_rt_ptr) {
        stage_rt = *(uint32_t * const *)(uintptr_t)g_va.fps.dat_stage_rt_ptr;
        if (sm5_is_valid_ptr(stage_rt) && ((*stage_rt) & 0x3E0u) != 0u)
            return 0;
    }

    return 1;
}

static void fps_flush_deferred_input(void)
{
    if (g_input_deferred && g_va.fps.fn_input_update_all) {
        typedef int (__cdecl *pfn_input_t)(void);
        ((pfn_input_t)(uintptr_t)g_va.fps.fn_input_update_all)();
        g_input_deferred = 0;
    }
}

/* ---- Frame Loop Callbacks ---- */

static void fps_on_tick_driver(void *main_routine)
{
    fps_frame_timing_t *ft = (fps_frame_timing_t *)(uintptr_t)g_va.fps.dat_frame_timing;
    int eligible;
    int64_t now;

    eligible = fps_is_battle_eligible(main_routine);
    g_fps_state.battle_active = eligible;
    g_fps_cfg.battle_active = eligible;

    if (!eligible) {
        if (fps_any_live_dirty() || g_was_battle_active) {
            fps_reset_timing_state(0, 1);
            fps_set_time_period(0);
            g_was_battle_active = 0;
        }
        fps_flush_deferred_input();
        g_fps_state.cur_sim_ticks = 1;
        g_fps_state.in_sim_tick = 1;
        frame_loop_invoke_native_tick(main_routine);
        g_fps_state.in_sim_tick = 0;
        g_fps_state.sim_tick_seq++;
        g_stat_win_sim_ticks++;
        return;
    }

    /* Active decoupled battle mode */
    fps_set_time_period(g_fps_cfg.target_fps > 0 ? 1 : 0);
    now = fps_qpc_now();

    if (!g_was_battle_active || g_first_battle_frame) {
        int nviews;

        g_was_battle_active = 1;
        g_first_battle_frame = 0;
        g_last_sim_qpc = now;
        g_sim_clock_base_qpc = (g_present_qpc_cur != 0) ? g_present_qpc_cur : now;
        g_dt_ema_qpc = 0;
        g_clock_err_qpc = 0;
        g_fps_state.last_dt_use_qpc = 0;
        g_sim_acc_60 = 0;
        g_pacer_base_qpc = 0;
        g_pacer_frame_idx = 0;

        fps_flush_deferred_input();
        fps_restore_all_live();

        if (ft) {
            ft->f_elapsed_seconds = 0.0f;
            ft->f_frame_delta = 0.0f;
            ft->f_frame_step = 1.0f;
            ft->b_battle_sim_tick = 0;
        }

        g_fps_state.in_sim_tick = 1;
        frame_loop_invoke_native_tick(main_routine);
        g_fps_state.in_sim_tick = 0;

        nviews = fps_get_num_views();
        g_fps_state.cam_num_views = nviews;
        g_fps_state.cur_sim_ticks = 1;
        g_fps_state.sim_tick_seq++;
        fps_cam_capture_after_sim(1, nviews);
        fps_unit_capture_after_sim(1);
        fps_fx_capture_after_sim(1, nviews);
        fps_shadow_on_sim_ticks(1);

        g_fps_cfg.alpha_last = 0.0f;
        g_stat_win_sim_ticks++;
        return;
    }

    /* Exact 64-bit integer 60.000 Hz accumulator with Present-anchored smooth clock */
    {
        int64_t dt_raw, dt_use;
        int64_t qpc_freq = g_fps_state.qpc_freq;
        int64_t max_dt_qpc = qpc_freq / 10LL;
        int64_t snap_thresh = (qpc_freq * 99LL) / 100LL;
        int sim_ticks = 0;
        uint32_t timebase_slowmo = 0;
        int max_catchup = g_fps_cfg.max_sim_ticks;

        if (max_catchup < 1) max_catchup = 1;
        if (max_catchup > 5) max_catchup = 5;
        if (g_va.fps.dat_cfg_video_timebase)
            timebase_slowmo = *(const uint32_t *)(uintptr_t)g_va.fps.dat_cfg_video_timebase;

        if (g_present_qpc_cur == 0 || g_sim_clock_base_qpc == 0) {
            dt_raw = now - g_last_sim_qpc;
            g_last_sim_qpc = now;
            if (g_present_qpc_cur != 0)
                g_sim_clock_base_qpc = g_present_qpc_cur;
            if (dt_raw < 0) dt_raw = 0;
            if (dt_raw > max_dt_qpc) dt_raw = max_dt_qpc;
            dt_use = dt_raw;
            g_dt_ema_qpc = dt_raw;
            g_clock_err_qpc = 0;
        } else {
            dt_raw = g_present_qpc_cur - g_sim_clock_base_qpc;
            g_sim_clock_base_qpc = g_present_qpc_cur;
            g_last_sim_qpc = now;
            if (dt_raw < 0) dt_raw = 0;
            if (dt_raw > max_dt_qpc) dt_raw = max_dt_qpc;

            if (dt_raw > 0) {
                int64_t hitch_thresh = qpc_freq / 50LL;
                int64_t diff;
                if (g_dt_ema_qpc <= 0) {
                    g_dt_ema_qpc = dt_raw;
                    g_clock_err_qpc = 0;
                    dt_use = dt_raw;
                } else {
                    diff = dt_raw - g_dt_ema_qpc;
                    if (diff < 0) diff = -diff;
                    if (diff > hitch_thresh) {
                        g_dt_ema_qpc = dt_raw;
                        g_clock_err_qpc = 0;
                        dt_use = dt_raw;
                    } else {
                        int64_t err_cap = qpc_freq / 15LL;
                        int64_t min_use, max_use;
                        g_dt_ema_qpc = (g_dt_ema_qpc * 4LL + dt_raw + 2LL) / 5LL;
                        dt_use = g_dt_ema_qpc + (g_clock_err_qpc / 4LL);
                        min_use = g_dt_ema_qpc / 2LL;
                        max_use = (g_dt_ema_qpc * 3LL) / 2LL;
                        if (dt_use < min_use) dt_use = min_use;
                        if (dt_use > max_use) dt_use = max_use;
                        if (dt_use < 0) dt_use = 0;
                        g_clock_err_qpc += (dt_raw - dt_use);
                        if (g_clock_err_qpc > err_cap)  g_clock_err_qpc = err_cap;
                        if (g_clock_err_qpc < -err_cap) g_clock_err_qpc = -err_cap;
                    }
                }
            } else {
                dt_use = 0;
            }
        }

        g_fps_state.last_dt_use_qpc = dt_use;
        g_sim_acc_60 += dt_use * 60LL;

        if (g_sim_acc_60 >= snap_thresh) {
            while (g_sim_acc_60 >= snap_thresh && sim_ticks < 6) {
                g_sim_acc_60 -= qpc_freq;
                sim_ticks++;
            }
            if (sim_ticks > 5) {
                sim_ticks = max_catchup;
                g_sim_acc_60 = 0;
            } else if (sim_ticks > max_catchup) {
                sim_ticks = max_catchup;
                if (g_sim_acc_60 > (qpc_freq * 95LL) / 100LL)
                    g_sim_acc_60 = 0;
            }
            if (timebase_slowmo != 0 && sim_ticks > 1) {
                sim_ticks = 1;
                g_sim_acc_60 = 0;
            }
        }

        {
            double a = (double)g_sim_acc_60 * g_fps_state.inv_qpc_freq;
            if (a < 0.0) a = 0.0;
            if (a > 1.0) a = 1.0;
            g_fps_cfg.alpha_last = (float)a;
        }

        if (sim_ticks == 0) {
            g_fps_state.cur_sim_ticks = 0;
            return;
        }

        /* JIT Pre-Sim Input Poll */
        fps_flush_deferred_input();

        /* Restore live state before simulation tick */
        fps_restore_all_live();

        if (ft) {
            ft->f_elapsed_seconds = 0.0f;
            ft->b_battle_sim_tick = 0;
            if (sim_ticks == 1) {
                ft->f_frame_delta = 0.0f;
                ft->f_frame_step = 1.0f;
            } else {
                ft->f_frame_delta = (float)sim_ticks + 0.05f;
                ft->f_frame_step = (float)sim_ticks;
            }
        }

        g_fps_state.in_sim_tick = 1;
        frame_loop_invoke_native_tick(main_routine);
        g_fps_state.in_sim_tick = 0;

        if (ft) {
            ft->f_elapsed_seconds = 0.0f;
            ft->f_frame_delta = 0.0f;
            ft->f_frame_step = 1.0f;
            ft->b_battle_sim_tick = 0;
        }

        {
            int nviews = fps_get_num_views();
            g_fps_state.cam_num_views = nviews;
            g_fps_state.cur_sim_ticks = sim_ticks;
            g_fps_state.sim_tick_seq++;
            fps_cam_capture_after_sim(sim_ticks, nviews);
            fps_unit_capture_after_sim(sim_ticks);
            fps_fx_capture_after_sim(sim_ticks, nviews);
            fps_shadow_on_sim_ticks(sim_ticks);
        }

        g_stat_win_sim_ticks += (uint32_t)sim_ticks;
    }
}

static void fps_on_before_draw(void *main_routine)
{
    (void)main_routine;
    g_fps_state.in_draw_pass = 1;
    g_fps_state.render_frame_idx++;

    if (g_fps_state.battle_active) {
        if (g_fps_cfg.interp_enable) {
            float alpha = g_fps_cfg.alpha_last;
            uint32_t flags = (uint32_t)g_fps_cfg.interp_flags;
            int64_t t0 = fps_qpc_now();

            fps_cam_apply_before_draw(alpha, flags);
            fps_unit_apply_before_draw(alpha, flags);
            fps_fx_apply_before_draw(alpha, flags);
            if (flags & FPS_IFLAG_HUD_PROJ)
                fps_cam_reproject_hud(g_fps_state.cam_num_views);

            g_fps_state.win_interp_us_sum +=
                (double)(fps_qpc_now() - t0) * g_fps_state.inv_qpc_freq * 1000000.0;
            g_fps_state.win_interp_calls++;
        }
        fps_fx_dispatch_async_for_draw();
    } else {
        if (fps_any_live_dirty())
            fps_restore_all_live();
    }
}

static void fps_on_after_draw(void *main_routine)
{
    (void)main_routine;
    g_fps_state.in_draw_pass = 0;
}

static void fps_on_before_present(void *dx9_dev)
{
    (void)dx9_dev;
    g_present_t0_qpc = fps_qpc_now();
}

static void fps_on_after_present(void *dx9_dev, int video_rebuilt, int present_ret)
{
    int64_t now = fps_qpc_now();
    (void)dx9_dev;
    (void)present_ret;

    g_present_qpc_cur = now;

    if (video_rebuilt) {
        fps_reset_timing_state(0, 1);
        SM5_LOGI("fps", "Device lost/rebuilt detected after Present -> interpolation reset");
    }

    g_stat_win_renders++;
    if (g_stat_win_start_qpc == 0) {
        g_stat_win_start_qpc = now;
        return;
    }

    {
        double win_sec = (double)(now - g_stat_win_start_qpc) * g_fps_state.inv_qpc_freq;
        if (win_sec >= 0.5) {
            g_fps_cfg.fps_render_ema = (float)((double)g_stat_win_renders / win_sec);
            g_fps_cfg.fps_sim_ema = (float)((double)g_stat_win_sim_ticks / win_sec);
            g_stat_win_start_qpc = now;
            g_stat_win_renders = 0;
            g_stat_win_sim_ticks = 0;
            g_fps_state.win_interp_us_sum = 0.0;
            g_fps_state.win_interp_calls = 0;
            g_fps_state.win_fx_us_sum = 0.0;
            g_fps_state.win_fx_calls = 0;
            g_fps_state.win_shadow_ms_sum = 0.0;
            g_fps_state.win_shadow_calls = 0;
            g_fps_state.win_shadow_near_ms_sum = 0.0;
            g_fps_state.win_shadow_near_calls = 0;
        }
    }
}

static void fps_on_after_submode(void *main_routine, int old_mode, int req_mode)
{
    int32_t actual_mode = sm5_is_valid_ptr(main_routine)
        ? *(const int32_t *)((const uint8_t *)main_routine + 0x10)
        : -1;
    (void)req_mode;
    g_fps_cfg.cur_mode = (int)actual_mode;
    if (actual_mode != old_mode) {
        int safe_restore = (old_mode == 0 && (actual_mode == 1 || actual_mode == 2)) ? 1 : 0;
        fps_reset_timing_state(1, safe_restore);
        if (actual_mode != 0) {
            g_fps_state.battle_active = 0;
            g_fps_cfg.battle_active = 0;
            g_was_battle_active = 0;
            fps_set_time_period(0);
        }
    }
}

/* ---- Direct Hooks: FrameTick (0x40CEE7) & InputUpdate (0x40D1F1) ---- */

static int __cdecl __attribute__((used, noinline, force_align_arg_pointer))
fps_on_frame_tick(fps_frame_timing_t *ft, uint32_t b_frame_cap)
{
    int target;
    int64_t now;

    if (!g_fps_state.battle_active || vid_pacer_is_active())
        return 0; /* menus / pause / loading / movie / disabled -> stock 60Hz */

    target = g_fps_cfg.target_fps;
    if (target == 0)
        return 0;

    now = fps_qpc_now();

    if (b_frame_cap != 0 && target > 0) {
        int64_t qpc_freq = g_fps_state.qpc_freq;
        int64_t target64 = (int64_t)target;
        int64_t frame_ticks = (qpc_freq + target64 / 2LL) / target64;
        int64_t deadline;
        double spin_ms = (double)g_fps_cfg.pacer_spin_us * 0.001;
        if (spin_ms < 0.0) spin_ms = 0.0;
        if (spin_ms > 5.0) spin_ms = 5.0;

        if (g_pacer_base_qpc == 0 || target != g_pacer_last_target) {
            g_pacer_base_qpc = now;
            g_pacer_frame_idx = 1;
            g_pacer_last_target = target;
            deadline = g_pacer_base_qpc + (g_pacer_frame_idx * qpc_freq + target64 / 2LL) / target64;
        } else {
            g_pacer_frame_idx++;
            if (g_pacer_frame_idx > target64 * 60LL) {
                g_pacer_base_qpc += qpc_freq * 60LL;
                g_pacer_frame_idx -= target64 * 60LL;
            }
            deadline = g_pacer_base_qpc + (g_pacer_frame_idx * qpc_freq + target64 / 2LL) / target64;
            if (now > deadline) {
                g_pacer_base_qpc = now;
                g_pacer_frame_idx = 0;
                deadline = now;
            }
        }

        /* Anti-burst G-SYNC floor anchored to pre-Present timestamp */
        if (g_present_t0_qpc != 0) {
            int64_t pres_floor = g_present_t0_qpc + frame_ticks - (frame_ticks / 50LL);
            if (deadline < pres_floor)
                deadline = pres_floor;
        }

        while (now < deadline) {
            int64_t rem_ticks = deadline - now;
            double rem_ms = (double)rem_ticks * g_fps_state.inv_qpc_freq * 1000.0;
            if (rem_ms > spin_ms + 0.25) {
                DWORD slp = (DWORD)((rem_ms - spin_ms) * 0.5);
                if (slp < 1u) slp = 1u;
                Sleep(slp);
            } else {
                _mm_pause();
            }
            now = fps_qpc_now();
        }
    } else {
        g_pacer_base_qpc = 0;
        g_pacer_frame_idx = 0;
        g_pacer_last_target = target;
    }

    if (ft) {
        float dt_f = 0.0f;
        if (g_pacer_last_qpc != 0 && now > g_pacer_last_qpc)
            dt_f = (float)((double)(now - g_pacer_last_qpc) * g_fps_state.inv_qpc_freq);
        g_pacer_last_qpc = now;

        ft->n_last_qpc = now;
        ft->n_cap_qpc = now;
        ft->f_frame_seconds = dt_f;
        ft->f_smoothed_delta = dt_f;
        ft->f_elapsed_seconds = 0.0f;
        ft->f_scaled_frame = 0.0f;
        ft->f_frame_delta = 0.0f;
        ft->f_frame_step = 1.0f;
        ft->b_battle_sim_tick = 0;
    }

    return 1;
}

static int __cdecl __attribute__((used, noinline, force_align_arg_pointer))
fps_should_run_input_at_loop_end(void)
{
    if (!g_fps_state.battle_active) {
        g_input_deferred = 0;
        return 1;
    }

    if (g_va.fps.dat_stage_rt_ptr) {
        uint32_t *stage_rt = *(uint32_t * const *)(uintptr_t)g_va.fps.dat_stage_rt_ptr;
        if (sm5_is_valid_ptr(stage_rt) && ((*stage_rt) & 0x3E0u) != 0u) {
            g_input_deferred = 0;
            return 1;
        }
    }

    if (g_fps_cfg.jit_input) {
        g_input_deferred = 1;
        return 0;
    } else {
        if (g_fps_state.cur_sim_ticks == 0)
            return 0;
        g_input_deferred = 0;
        return 1;
    }
}

/* 0x40CEE7: __userpurge FrameTick_Update(esi=&RVG_FrameTiming, [esp+4]=bFrameCap) ret 4 */
static void __attribute__((naked)) fps_hook_frame_tick_asm(void)
{
    __asm__ __volatile__ (
        "mov  eax, [esp+4]\n"
        "push eax\n"
        "push esi\n"
        "call _fps_on_frame_tick\n"
        "add  esp, 8\n"
        "test eax, eax\n"
        "jz   1f\n"
        "ret  4\n"
        "1:\n"
        "jmp  dword ptr [_g_fps_frametick_fn_va]\n"
    );
}

/* 0x40D1F1: int __cdecl Input_UpdateAllPlayerStates(void) */
static void __attribute__((naked)) fps_hook_input_update_asm(void)
{
    __asm__ __volatile__ (
        "call _fps_should_run_input_at_loop_end\n"
        "test eax, eax\n"
        "jz   2f\n"
        "jmp  dword ptr [_g_fps_input_fn_va]\n"
        "2:\n"
        "mov  eax, 2\n"
        "ret\n"
    );
}

/* ---- Parameter Registration ([FPS]) ---- */

static void fps_on_shadow_unit_cull_changed(const sm5_param_t *p)
{
    (void)p;
    gfx_shadow_cascade_set_unit_cull(g_fps_cfg.shadow_unit_cull_enable ? 1 : 0);
}

void fps_pacer_register_params(void)
{
    static const char *const k_shadow_rate_names[] = {
        "Near Full + Far 30Hz",
        "Near Full + Far 60Hz",
        "Full Render Rate",
        "Both 60Hz",
        "Both 30Hz"
    };
    static const int k_shadow_rate_vals[] = { -2, -1, 0, 1, 2 };
    static const sm5_param_t k_fps_params[] = {
        {
            .section   = "FPS",
            .key       = "Enable",
            .env_alias = "SM5FPS_ENABLE",
            .label     = "High-FPS Mode",
            .tooltip   = "Decouple 60Hz battle simulation from high-refresh rendering.",
            .type      = SM5_PARAM_BOOL,
            .apply     = SM5_APPLY_LIVE,
            .flags     = SM5_PF_NONE,
            .value_ptr = &g_fps_cfg.enabled,
            .def_val   = 1, .min_val = 0, .max_val = 1, .step = 1
        },
        {
            .section   = "FPS",
            .key       = "TargetFPS",
            .env_alias = "SM5FPS_TARGET",
            .label     = "Target FPS",
            .tooltip   = "Target battle framerate (0=stock 60Hz, 120/144/165/240, -1=uncapped).",
            .type      = SM5_PARAM_INT,
            .apply     = SM5_APPLY_LIVE,
            .flags     = SM5_PF_NONE,
            .value_ptr = &g_fps_cfg.target_fps,
            .def_val   = -1, .min_val = -1, .max_val = 500, .step = 10
        },
        {
            .section   = "FPS",
            .key       = "InterpEnable",
            .env_alias = "SM5FPS_INTERP",
            .label     = "Interpolation",
            .tooltip   = "Enable 60Hz-to-render-rate camera, bone, cloth, and FX interpolation.",
            .type      = SM5_PARAM_BOOL,
            .apply     = SM5_APPLY_LIVE,
            .flags     = SM5_PF_NONE,
            .value_ptr = &g_fps_cfg.interp_enable,
            .def_val   = 1, .min_val = 0, .max_val = 1, .step = 1
        },
        {
            .section   = "FPS",
            .key       = "InterpFlags",
            .env_alias = "SM5FPS_IFLAGS",
            .label     = "Interp Flags Bitmask",
            .tooltip   = "12-bit subsystem interpolation mask (default 4095 = all).",
            .type      = SM5_PARAM_INT,
            .apply     = SM5_APPLY_LIVE,
            .flags     = SM5_PF_ADVANCED,
            .value_ptr = &g_fps_cfg.interp_flags,
            .def_val   = 4095, .min_val = 0, .max_val = 4095, .step = 1
        },
        {
            .section   = "FPS",
            .key       = "MaxSimTicks",
            .env_alias = "SM5FPS_MAXTICKS",
            .label     = "Max Catchup Ticks",
            .tooltip   = "Maximum 60Hz simulation ticks executed per frame after a hitch.",
            .type      = SM5_PARAM_INT,
            .apply     = SM5_APPLY_LIVE,
            .flags     = SM5_PF_ADVANCED,
            .value_ptr = &g_fps_cfg.max_sim_ticks,
            .def_val   = 3, .min_val = 1, .max_val = 5, .step = 1
        },
        {
            .section   = "FPS",
            .key       = "JitInput",
            .env_alias = "SM5FPS_JITINPUT",
            .label     = "JIT Pre-Sim Input",
            .tooltip   = "Defer DirectInput polling until right before each 60Hz simulation tick.",
            .type      = SM5_PARAM_BOOL,
            .apply     = SM5_APPLY_LIVE,
            .flags     = SM5_PF_ADVANCED,
            .value_ptr = &g_fps_cfg.jit_input,
            .def_val   = 1, .min_val = 0, .max_val = 1, .step = 1
        },
        {
            .section   = "FPS",
            .key       = "PacerSpinUs",
            .env_alias = "SM5FPS_SPINUS",
            .label     = "Pacer Spin Tail (us)",
            .tooltip   = "Microsecond spin-wait tail for sub-millisecond frame pacing accuracy.",
            .type      = SM5_PARAM_INT,
            .apply     = SM5_APPLY_LIVE,
            .flags     = SM5_PF_ADVANCED,
            .value_ptr = &g_fps_cfg.pacer_spin_us,
            .def_val   = 1500, .min_val = 0, .max_val = 5000, .step = 100
        },
        {
            .section   = "FPS",
            .key       = "FrustumPadDeg",
            .env_alias = "SM5FPS_FRUSTUMPAD",
            .label     = "Frustum Pad (deg)",
            .tooltip   = "Extra FOV degrees added to culling frustum to prevent edge pop-in.",
            .type      = SM5_PARAM_FLOAT,
            .apply     = SM5_APPLY_LIVE,
            .flags     = SM5_PF_ADVANCED,
            .value_ptr = &g_fps_cfg.frustum_pad_deg,
            .def_val   = 6.0, .min_val = 0.0, .max_val = 30.0, .step = 0.5
        },
        {
            .section   = "FPS",
            .key       = "UnitInterpDist",
            .env_alias = "SM5GFX_FPS_INTERP_DIST",
            .label     = "Soldier Bone Interp Dist",
            .tooltip   = "Max distance for generic soldier bone interpolation when UnitCap>150 (0=unlimited; players/officers always interpolated).",
            .type      = SM5_PARAM_FLOAT,
            .apply     = SM5_APPLY_LIVE,
            .flags     = SM5_PF_ADVANCED,
            .value_ptr = &g_fps_cfg.unit_interp_dist,
            .def_val   = 5500.0, .min_val = 0.0, .max_val = 30000.0, .step = 500.0
        },
        {
            .section     = "FPS",
            .key         = "ShadowRateDiv",
            .env_alias   = "SM5FPS_SHADOW60",
            .label       = "Shadow Rate Mode",
            .tooltip     = "-1=Near full+Far 60Hz, -2=Near full+Far 30Hz, 0=Full, 1=Both 60Hz, 2=Both 30Hz.",
            .type        = SM5_PARAM_ENUM,
            .apply       = SM5_APPLY_LIVE,
            .flags       = SM5_PF_NONE,
            .value_ptr   = &g_fps_cfg.shadow_rate_div,
            .def_val     = -1, .min_val = -2, .max_val = 2, .step = 1,
            .enum_names  = k_shadow_rate_names,
            .enum_count  = 5,
            .enum_values = k_shadow_rate_vals
        },
        {
            .section   = "FPS",
            .key       = "ShadowUnitCull",
            .env_alias = "SM5FPS_SHUCULL",
            .label     = "Near Shadow Unit Cull",
            .tooltip   = "Cull distant dynamic units outside the Near shadow cascade frustum.",
            .type      = SM5_PARAM_BOOL,
            .apply     = SM5_APPLY_LIVE,
            .flags     = SM5_PF_ADVANCED,
            .value_ptr = &g_fps_cfg.shadow_unit_cull_enable,
            .def_val   = 1, .min_val = 0, .max_val = 1, .step = 1,
            .on_change = fps_on_shadow_unit_cull_changed
        },
        {
            .section   = "FPS",
            .key       = "FxRenderRate",
            .env_alias = "SM5FPS_FXRATE",
            .label     = "Render-Rate Battle FX",
            .tooltip   = "Interpolate BattleHeap particle effects at full render framerate.",
            .type      = SM5_PARAM_BOOL,
            .apply     = SM5_APPLY_LIVE,
            .flags     = SM5_PF_ADVANCED,
            .value_ptr = &g_fps_cfg.fx_render_rate,
            .def_val   = 1, .min_val = 0, .max_val = 1, .step = 1
        },
        /* Live telemetry (read-only, for Overlay / CE inspection) */
        {
            .section   = "FPS",
            .key       = "TelemetryRenderFPS",
            .label     = "Render FPS",
            .tooltip   = "Live measured render framerate.",
            .type      = SM5_PARAM_FLOAT,
            .apply     = SM5_APPLY_LIVE,
            .flags     = SM5_PF_READONLY | SM5_PF_NO_SAVE,
            .value_ptr = &g_fps_cfg.fps_render_ema
        },
        {
            .section   = "FPS",
            .key       = "TelemetrySimTPS",
            .label     = "Sim TPS",
            .tooltip   = "Live measured 60Hz simulation tick rate.",
            .type      = SM5_PARAM_FLOAT,
            .apply     = SM5_APPLY_LIVE,
            .flags     = SM5_PF_READONLY | SM5_PF_NO_SAVE,
            .value_ptr = &g_fps_cfg.fps_sim_ema
        }
    };

    sm5_param_register_list(k_fps_params, sizeof(k_fps_params) / sizeof(k_fps_params[0]));
}

/* ---- Install / Shutdown ---- */

int fps_pacer_install(void)
{
    LARGE_INTEGER freq;
    int ok = 1;

    if (g_fps_installed) return 1;

    if (!frame_loop_is_installed()) {
        SM5_LOGE("fps", "frame_loop must be installed before fps_pacer");
        return 0;
    }

    if (!g_va.fps.va_frametick_call || !g_va.fps.fn_frametick_update ||
        !g_va.fps.va_input_update_call || !g_va.fps.fn_input_update_all ||
        !g_va.fps.dat_frame_timing) {
        SM5_LOGW("fps", "Missing core FPS VAs in active profile; skipped");
        return 0;
    }

    memset(&g_fps_state, 0, sizeof(g_fps_state));
    QueryPerformanceFrequency(&freq);
    g_fps_state.qpc_freq = (freq.QuadPart > 0) ? freq.QuadPart : 10000000LL;
    g_fps_state.inv_qpc_freq = 1.0 / (double)g_fps_state.qpc_freq;
    g_fps_state.cur_sim_ticks = 1;
    g_fps_state.cam_num_views = 1;

    g_fps_frametick_fn_va = (uint32_t)g_va.fps.fn_frametick_update;
    g_fps_input_fn_va     = (uint32_t)g_va.fps.fn_input_update_all;

    /* 1) Install core pacer & JIT input hooks */
    ok &= sm5_hook_patch_rel_call(g_va.fps.va_frametick_call,
                                  (void *)fps_hook_frame_tick_asm,
                                  g_va.fps.fn_frametick_update, NULL,
                                  "fps.frametick");
    ok &= sm5_hook_patch_rel_call(g_va.fps.va_input_update_call,
                                  (void *)fps_hook_input_update_asm,
                                  g_va.fps.fn_input_update_all, NULL,
                                  "fps.input_update");

    /* 2) Install interpolation & shadow sub-modules */
    ok &= fps_cam_install();
    ok &= fps_unit_install();
    ok &= fps_fx_install();
    ok &= fps_shadow_install();

    /* 3) Wire into single main-loop dispatcher */
    frame_loop_set_tick_driver(fps_on_tick_driver);
    frame_loop_add_before_draw(fps_on_before_draw);
    frame_loop_add_after_draw(fps_on_after_draw);
    frame_loop_add_before_present(fps_on_before_present);
    frame_loop_add_after_present(fps_on_after_present);
    frame_loop_add_after_submode(fps_on_after_submode);

    g_fps_installed = 1;
    SM5_LOGI("fps",
             "High-FPS pacer & interpolation armed (enable=%d target=%d interp=%d flags=0x%X shadow=%d fx_rate=%d)",
             g_fps_cfg.enabled, g_fps_cfg.target_fps, g_fps_cfg.interp_enable,
             g_fps_cfg.interp_flags, g_fps_cfg.shadow_rate_div, g_fps_cfg.fx_render_rate);
    return ok;
}

void fps_pacer_shutdown(int process_terminating)
{
    if (!g_fps_installed) return;
    if (!process_terminating) {
        fps_set_time_period(0);
        if (g_h_winmm) {
            FreeLibrary(g_h_winmm);
        }
    }
    g_h_winmm = NULL;
    g_pfn_time_begin_period = NULL;
    g_pfn_time_end_period = NULL;
    g_time_period_active = 0;
    fps_shadow_shutdown();
    fps_fx_shutdown(process_terminating);
    fps_unit_shutdown(process_terminating);
    fps_cam_invalidate(0);
    g_fps_installed = 0;
}
