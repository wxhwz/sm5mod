/* ============================================================================
 * video_pacer.c - High-Resolution Clock & Audio-PLL Exact-FPS Movie Pacer
 *
 * Replaces vanilla RG_IRoutine_RunFrame_R14 Sleep(1) and Battle Cutscene
 * 60.006Hz cap during movie playback with a CreateWaitableTimerExW(HIGH_RES)
 * + audio-clock-disciplined PLL pacer matching exact stream FPS.
 *
 * Non-movie hot path at RG_FrameTick_Update_R14: 1 aligned read + not-taken
 * branch + jmp trampoline (~1 ns/frame, 0% impact on high-FPS gameplay).
 *
 * XMM audit (IDA CFG + depth <= 10 LTCG): 0 live XMM conflicts across both
 * RG_IRoutine_RunFrame_R14+Sleep and RG_FrameTick_Update_R14 -> 0 XMM overhead.
 * ============================================================================ */
#include "video_pacer.h"
#include "sm5_hook.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_va.h"

#include <math.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002u
#endif

typedef HANDLE (WINAPI *pfn_create_waitable_timer_ex_w_t)(
    LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);

/* ---- Runtime Parameters ---- */
static int g_cfg_match_fps      = 1;
static int g_cfg_pll_max_nudge  = 250;
static int g_cfg_spin_tail_us   = 800;
static int g_cfg_use_hires_tmr  = 1;

static const sm5_param_t k_pacer_params[] = {
    { "Pacing", "MatchVideoFps",   "SM5MEDIA_MATCHFPS", "Match Video Stream FPS",
      "Lock movie cadence to exact stream FPS (59.94/30/29.97/60) via audio-clock PLL",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_match_fps, 0, 1.0, 0.0, 1.0, 1.0,
      NULL, NULL, 0, "Video.Enable", NULL, NULL },
    { "Pacing", "PllMaxNudgeUs",   "SM5MEDIA_PLLUS",    "Audio PLL Max Nudge (us)",
      "Maximum per-frame phase nudge in microseconds to stay locked to audio clock",
      SM5_PARAM_INT,  SM5_APPLY_LIVE,    SM5_PF_ADVANCED, &g_cfg_pll_max_nudge, 0, 250.0, 0.0, 2000.0, 25.0,
      NULL, NULL, 0, "Pacing.MatchVideoFps", NULL, NULL },
    { "Pacing", "SpinTailUs",      "SM5MEDIA_SPINUS",   "Spin-Wait Tail (us)",
      "Sub-millisecond spin window after waitable timer wakeup for exact frame edge",
      SM5_PARAM_INT,  SM5_APPLY_LIVE,    SM5_PF_ADVANCED, &g_cfg_spin_tail_us, 0, 800.0, 0.0, 5000.0, 50.0,
      NULL, NULL, 0, "Pacing.MatchVideoFps", NULL, NULL },
    { "Pacing", "UseHighResTimer", "SM5MEDIA_HIRESTMR", "Use High-Res Waitable Timer",
      "Use CreateWaitableTimerExW(HIGH_RESOLUTION) without global timeBeginPeriod(1)",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_ADVANCED, &g_cfg_use_hires_tmr, 0, 1.0, 0.0, 1.0, 1.0,
      NULL, NULL, 0, "Pacing.MatchVideoFps", NULL, NULL },
};

void vid_pacer_register_params(void)
{
    sm5_param_register_list(k_pacer_params, SM5_ARRAY_LEN(k_pacer_params));
}

/* ---- High-Resolution QPC Clock ---- */
static int64_t g_qpc_freq   = 10000000;
static HANDLE  g_wait_timer = NULL;
static int     g_is_hires   = 0;

void vid_clock_init(void)
{
    LARGE_INTEGER f;
    if (QueryPerformanceFrequency(&f) && f.QuadPart > 0)
        g_qpc_freq = f.QuadPart;

    if (!g_wait_timer) {
        if (g_cfg_use_hires_tmr) {
            HMODULE k32 = GetModuleHandleA("kernel32.dll");
            pfn_create_waitable_timer_ex_w_t pfn =
                k32 ? (pfn_create_waitable_timer_ex_w_t)(void *)GetProcAddress(k32, "CreateWaitableTimerExW")
                    : NULL;
            if (pfn) {
                g_wait_timer = pfn(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
                if (g_wait_timer) g_is_hires = 1;
            }
        }
        if (!g_wait_timer) {
            g_wait_timer = CreateWaitableTimerW(NULL, TRUE, NULL);
            g_is_hires = 0;
        }
        SM5_LOGD("video", "Clock initialized: qpc_freq=%lld hires_timer=%d",
                 (long long)g_qpc_freq, g_is_hires);
    }
}

void vid_clock_shutdown(void)
{
    if (g_wait_timer) {
        CloseHandle(g_wait_timer);
        g_wait_timer = NULL;
    }
}

int64_t vid_clock_now_qpc(void)
{
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return q.QuadPart;
}

double vid_clock_qpc_to_sec(int64_t ticks)
{
    return (double)ticks / (double)g_qpc_freq;
}

static void clock_sleep_until_qpc(int64_t target_qpc, int spin_tail_us)
{
    int64_t now = vid_clock_now_qpc();
    int64_t rem = target_qpc - now;
    if (rem <= 0) return;

    int64_t spin_ticks = (g_qpc_freq * (int64_t)spin_tail_us) / 1000000LL;
    if (g_wait_timer && rem > spin_ticks) {
        int64_t sleep_100ns = ((rem - spin_ticks) * 10000000LL) / g_qpc_freq;
        if (sleep_100ns > 1000LL) {
            LARGE_INTEGER due;
            due.QuadPart = -sleep_100ns;
            if (SetWaitableTimer(g_wait_timer, &due, 0, NULL, NULL, FALSE))
                WaitForSingleObject(g_wait_timer, 50u);
        }
    }

    while (vid_clock_now_qpc() < target_qpc)
        __asm__ __volatile__("pause");
}

/* ---- Pacer State & Hooks ---- */
volatile LONG g_vid_pacer_active __asm__("_g_vid_pacer_active") = 0;
void         *g_vid_tramp_ftick  __asm__("_g_vid_tramp_ftick")  = NULL;

static double  g_target_fps       = 60000.0 / 1001.0;
static int     g_use_audio_pll    = 0;
static int     g_deadline_valid   = 0;
static double  g_next_deadline_d  = 0.0;
static int64_t g_fps_win_start    = 0;
static int     g_fps_win_frames   = 0;
static float   g_measured_fps     = 0.0f;
static int     g_pll_sample_valid = 0;
static double  g_pll_err_sec      = 0.0;

static void __stdcall vid_pacer_sleep_filter(DWORD ms)
{
    if (g_vid_pacer_active) return;
    Sleep(ms);
}

void __cdecl __attribute__((used, noinline)) vid_pacer_wait_step(void)
    __asm__("_vid_pacer_wait_step");
void __cdecl __attribute__((used, noinline)) vid_pacer_wait_step(void)
{
    int64_t now = vid_clock_now_qpc();
    double  fps = (g_target_fps > 1.0 && g_target_fps <= 240.0) ? g_target_fps : (60000.0 / 1001.0);
    double  period_ticks = (double)g_qpc_freq / fps;

    if (!g_deadline_valid) {
        g_next_deadline_d = (double)now + period_ticks;
        g_deadline_valid  = 1;
        g_fps_win_start   = now;
        g_fps_win_frames  = 0;
        return;
    }

    if (g_use_audio_pll && g_pll_sample_valid) {
        double err = g_pll_err_sec;
        g_pll_sample_valid = 0;
        if (fabs(err) < 0.200) {
            double max_nudge = (double)g_cfg_pll_max_nudge * 1e-6;
            if (max_nudge < 0.0)   max_nudge = 0.0;
            if (max_nudge > 0.002) max_nudge = 0.002;
            double nudge = -err * 0.15;
            if (nudge >  max_nudge) nudge =  max_nudge;
            if (nudge < -max_nudge) nudge = -max_nudge;
            g_next_deadline_d += nudge * (double)g_qpc_freq;
        }
    }

    int64_t target_qpc = (int64_t)(g_next_deadline_d + 0.5);
    if (target_qpc > now)
        clock_sleep_until_qpc(target_qpc, g_cfg_spin_tail_us);

    int64_t after = vid_clock_now_qpc();
    g_next_deadline_d += period_ticks;
    if ((double)after - g_next_deadline_d > 2.0 * period_ticks)
        g_next_deadline_d = (double)after + period_ticks;

    g_fps_win_frames++;
    double win_sec = vid_clock_qpc_to_sec(after - g_fps_win_start);
    if (win_sec >= 0.5) {
        g_measured_fps   = (float)((double)g_fps_win_frames / win_sec);
        g_fps_win_start  = after;
        g_fps_win_frames = 0;
    }
}

/* Naked detour at RG_FrameTick_Update_R14 (0x00613970):
 *   void __userpurge(RSG_KsgFrameTiming *p_timing@<esi>, char bFrameCap), ret 4. */
__attribute__((naked)) static void vid_stub_frametick(void)
{
    __asm__ __volatile__(
        "cmp dword ptr [_g_vid_pacer_active], 0\n"
        "jne 1f\n"
        "jmp dword ptr [_g_vid_tramp_ftick]\n"
        "1:\n"
        "push esi\n"
        "call _vid_pacer_wait_step\n"
        "mov esi, dword ptr [esp]\n"
        "push 0\n"
        "call dword ptr [_g_vid_tramp_ftick]\n"
        "mov eax, dword ptr [esi+8]\n"
        "mov edx, dword ptr [esi+12]\n"
        "mov dword ptr [esi+16], eax\n"
        "mov dword ptr [esi+20], edx\n"
        "pop esi\n"
        "ret 4\n"
    );
}

int vid_pacer_install(void)
{
    if (!g_cfg_match_fps) {
        SM5_LOGI("video", "Pacer disabled by config (Pacing.MatchVideoFps=0)");
        return 1;
    }
    if (!g_va.video.va_iroutine_movie_sleep || !g_va.fps.fn_frametick_update ||
        !g_va.vfs.iat_sleep) {
        SM5_LOGW("video", "Pacer VAs not populated for this EXE profile -> skipped");
        return 0;
    }

    static const uint8_t k_exp_ftick[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8 };

    int ok_sleep = sm5_hook_patch_iat_call6(g_va.video.va_iroutine_movie_sleep,
                                            (void *)vid_pacer_sleep_filter,
                                            g_va.vfs.iat_sleep,
                                            "video.iroutine_sleep");
    int ok_ftick = sm5_hook_install_detour(g_va.fps.fn_frametick_update,
                                           k_exp_ftick, NULL, sizeof(k_exp_ftick),
                                           (void *)vid_stub_frametick,
                                           &g_vid_tramp_ftick,
                                           "video.frametick_pacer");

    SM5_LOGI("video", "Pacer installed (sleep=%d ftick=%d pll=%dus spin=%dus)",
             ok_sleep, ok_ftick, g_cfg_pll_max_nudge, g_cfg_spin_tail_us);
    return ok_sleep && ok_ftick;
}

void vid_pacer_begin_movie(double video_fps, int use_audio_pll)
{
    if (!g_cfg_match_fps || !g_vid_tramp_ftick) return;
    g_target_fps       = (video_fps > 1.0 && video_fps <= 240.0) ? video_fps : (60000.0 / 1001.0);
    g_use_audio_pll    = use_audio_pll ? 1 : 0;
    g_deadline_valid   = 0;
    g_pll_sample_valid = 0;
    g_pll_err_sec      = 0.0;
    g_measured_fps     = 0.0f;
    InterlockedExchange(&g_vid_pacer_active, 1);
    SM5_LOGD("video", "Pacer active: fps=%.4f pll=%d", g_target_fps, g_use_audio_pll);
}

void vid_pacer_end_movie(void)
{
    if (InterlockedExchange(&g_vid_pacer_active, 0) != 0) {
        g_deadline_valid   = 0;
        g_pll_sample_valid = 0;
        SM5_LOGD("video", "Pacer stopped (last measured_fps=%.2f)", (double)g_measured_fps);
    }
}

void vid_pacer_sync_audio_clock(double audio_sec, double video_pts_sec)
{
    g_pll_err_sec      = audio_sec - video_pts_sec;
    g_pll_sample_valid = 1;
}

int vid_pacer_is_active(void)
{
    return (int)InterlockedCompareExchange(&g_vid_pacer_active, 0, 0);
}
