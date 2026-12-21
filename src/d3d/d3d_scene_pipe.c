/* ============================================================================
 * d3d_scene_pipe.c - Unified 3-Mode Scene Pipeline Orchestrator
 *
 * All game addresses come exclusively from g_va.d3d.* / g_va.fps.*.
 * All hooks go through core/sm5_hook with pre-checks and overlap guards.
 *
 * XMM liveness audit (IDA read-only):
 *   - 0x40BCAC/0x40BF67 (call 0x40B3C0), 0x6297D0 (StretchRect_R70),
 *     0x40B45B (call 0x492080), 0x40BC94/0x40BF4E (call 0x58FC30):
 *     0 live XMM across all sites -> 0 runtime XMM save overhead.
 * ============================================================================ */
#include "d3d_scene_pipe.h"
#include "d3d_hub.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_va.h"
#include "sm5_offsets.h"
#include <string.h>

#define PIPE_MAX_SPLIT_CBS   8
#define PIPE_MAX_PREPFX_CBS  8
#define PIPE_MAX_VIEW_CBS    8

/* Cross-EXE invariant prologue of GG_KsgDX9Device_StretchRect_R70 (7B) */
static const uint8_t k_exp_stretch_rect[7] = { 0x51, 0x56, 0x8B, 0xF1, 0x8B, 0x46, 0x7C };

/* ---- Internal State ---- */
static int g_pipe_active   = 0;
static int g_split_hooked  = 0;
static int g_prepfx_hooked = 0;

static d3d_pipe_backend_t   g_dlss_be;
static volatile int         g_has_dlss = 0;

static d3d_pipe_backend_t   g_msaa_be;
static volatile int         g_has_msaa = 0;

static d3d_pipe_hdr_hooks_t g_hdr_hooks;
static volatile int         g_has_hdr  = 0;

static d3d_pipe_opaque_split_fn g_split_cbs[PIPE_MAX_SPLIT_CBS];
static volatile int             g_split_cb_count = 0;

static d3d_pipe_pre_postfx_fn   g_prepfx_cbs[PIPE_MAX_PREPFX_CBS];
static volatile int             g_prepfx_cb_count = 0;

static d3d_pipe_view_cb_fn      g_view_cbs[PIPE_MAX_VIEW_CBS];
static volatile int             g_view_cb_count = 0;

static d3d_pipe_mode_t g_cur_mode = D3D_PIPE_MODE_NATIVE;
static int             g_in_view  = 0;
static int             g_cur_view = 0;

/* Diagnostic telemetry */
static uint32_t g_stat_native  = 0u;
static uint32_t g_stat_msaa    = 0u;
static uint32_t g_stat_dlss    = 0u;
static uint32_t g_stat_stretch = 0u;

/* Runtime targets used by naked asm stubs */
static volatile uint32_t g_pipe_stretch_armed __attribute__((used)) = 0u;
static void             *g_pipe_stretch_tramp __attribute__((used)) = NULL;
static uintptr_t         g_pipe_fn_post_opq   __attribute__((used)) = 0u;
static uintptr_t         g_pipe_fn_build_cam  __attribute__((used)) = 0u;
static d3d_pfn_draw_view_t g_pipe_fn_draw_view = NULL;

static inline int pipe_is_2p(void)
{
    if (!g_va.fps.dat_stage_rt_ptr)
        return 0;
    {
        const uint32_t *stage_rt = *(const uint32_t * const *)g_va.fps.dat_stage_rt_ptr;
        if (!sm5_is_valid_ptr(stage_rt))
            return 0;
        return ((*stage_rt) & 1u) ? 1 : 0;
    }
}

/* ---- Unified DrawPlayerView Dispatcher (0x40BF67 1P / 0x40BCAC 2P) ---- */
static char __attribute__((used, stdcall, force_align_arg_pointer))
pipe_draw_view_c(int view_idx)
{
    d3d_pfn_draw_view_t fn_orig = g_pipe_fn_draw_view;
    int is_2p = pipe_is_2p();
    char ret;

    if (!fn_orig)
        return 0;

    g_in_view  = 1;
    g_cur_view = view_idx;
    if (d3d_hub_is_active())
        d3d_hub_invalidate_hw_shaders(0);
    if (g_view_cb_count > 0) {
        int vi;
        for (vi = 0; vi < g_view_cb_count; vi++) {
            if (g_view_cbs[vi])
                g_view_cbs[vi](view_idx, 1);
        }
    }

    if (g_has_dlss && g_dlss_be.should_run && g_dlss_be.should_run(view_idx, is_2p)) {
        g_cur_mode = D3D_PIPE_MODE_DLSS;
        g_stat_dlss++;
        g_pipe_stretch_armed = (g_dlss_be.stretch_rect != NULL ||
                                (g_has_hdr && g_hdr_hooks.stretch_rect_fallback != NULL)) ? 1u : 0u;
        ret = g_dlss_be.draw_view(view_idx, fn_orig);
    } else if (g_has_msaa && g_msaa_be.should_run && g_msaa_be.should_run(view_idx, is_2p)) {
        g_cur_mode = D3D_PIPE_MODE_MSAA;
        g_stat_msaa++;
        g_pipe_stretch_armed = (g_msaa_be.stretch_rect != NULL ||
                                (g_has_hdr && g_hdr_hooks.stretch_rect_fallback != NULL)) ? 1u : 0u;
        ret = g_msaa_be.draw_view(view_idx, fn_orig);
    } else {
        g_cur_mode = D3D_PIPE_MODE_NATIVE;
        g_stat_native++;
        g_pipe_stretch_armed = (g_has_hdr && g_hdr_hooks.stretch_rect_fallback != NULL) ? 1u : 0u;
        if (g_has_hdr && g_hdr_hooks.wrap_native_view)
            ret = g_hdr_hooks.wrap_native_view(view_idx, fn_orig);
        else
            ret = fn_orig(view_idx);
    }

    g_pipe_stretch_armed = 0u;
    g_in_view  = 0;
    if (d3d_hub_is_active())
        d3d_hub_invalidate_hw_shaders(1);
    if (g_view_cb_count > 0) {
        int vi;
        for (vi = 0; vi < g_view_cb_count; vi++) {
            if (g_view_cbs[vi])
                g_view_cbs[vi](view_idx, 0);
        }
    }
    return ret;
}

/* ---- Unified StretchRect_R70 Dispatcher (0x6297D0) ---- */
static int __attribute__((used, cdecl, force_align_arg_pointer))
pipe_stretch_rect_c(void *ksg_dev, int idx, const RECT *src_rect,
                    void *dst_wrap, const RECT *dst_rect, int *out_ret)
{
    int handled = 0;

    if (g_cur_mode == D3D_PIPE_MODE_DLSS && g_has_dlss && g_dlss_be.stretch_rect)
        handled = g_dlss_be.stretch_rect(ksg_dev, idx, src_rect, dst_wrap, dst_rect, out_ret);
    else if (g_cur_mode == D3D_PIPE_MODE_MSAA && g_has_msaa && g_msaa_be.stretch_rect)
        handled = g_msaa_be.stretch_rect(ksg_dev, idx, src_rect, dst_wrap, dst_rect, out_ret);

    if (!handled && g_has_hdr && g_hdr_hooks.stretch_rect_fallback)
        handled = g_hdr_hooks.stretch_rect_fallback(ksg_dev, idx, src_rect, dst_wrap, dst_rect, out_ret);

    if (handled)
        g_stat_stretch++;
    return handled;
}

/* ---- Lazy Opaque/Transparent Split Dispatcher (0x40B45B) ---- */
static void __attribute__((used, cdecl, force_align_arg_pointer))
pipe_opaque_split_c(void)
{
    int i;
    for (i = 0; i < g_split_cb_count; i++) {
        if (g_split_cbs[i])
            g_split_cbs[i](g_cur_view, g_cur_mode);
    }
}

/* ---- Lazy Pre-PostFX Frame-Boundary Dispatcher (0x40BF4E 1P / 0x40BC94 2P) ---- */
static void __attribute__((used, cdecl, force_align_arg_pointer))
pipe_pre_postfx_c(void *p_postfx_ctrl, int view_idx)
{
    int i;
    for (i = 0; i < g_prepfx_cb_count; i++) {
        if (g_prepfx_cbs[i])
            g_prepfx_cbs[i](p_postfx_ctrl, view_idx);
    }
}

/* ---- Naked Asm Stubs ---- */

/* 0x6297D0 (7B): GG_KsgDX9Device_StretchRect_R70 (__thiscall, 4 stack args, ret 16) */
static void __attribute__((naked)) stub_stretch_rect(void)
{
    __asm__ __volatile__(
        "cmp  dword ptr [%P[armed]], 0\n\t"
        "je   1f\n\t"
        "push ecx\n\t"                 /* save ksg_dev */
        "push 0\n\t"                   /* [esp] = int out_ret (zero-initialized) */
        "mov  eax, esp\n\t"
        "push eax\n\t"                 /* &out_ret */
        "push dword ptr [esp+28]\n\t"  /* dst_rect */
        "push dword ptr [esp+28]\n\t"  /* dst_wrap */
        "push dword ptr [esp+28]\n\t"  /* src_rect */
        "push dword ptr [esp+28]\n\t"  /* idx */
        "push ecx\n\t"                 /* ksg_dev */
        "call %P[fn]\n\t"
        "add  esp, 24\n\t"
        "test eax, eax\n\t"
        "jz   2f\n\t"
        "pop  eax\n\t"                 /* out_ret */
        "add  esp, 4\n\t"              /* discard saved ecx */
        "ret  16\n\t"
        "2:\n\t"
        "add  esp, 4\n\t"              /* discard out_ret */
        "pop  ecx\n\t"                 /* restore ksg_dev */
        "1:\n\t"
        "jmp  dword ptr [%P[tramp]]\n\t"
        : : [armed]"i"(&g_pipe_stretch_armed),
            [fn]"i"(pipe_stretch_rect_c),
            [tramp]"i"(&g_pipe_stretch_tramp)
    );
}

/* 0x40B45B (5B call): pre-DrawPostOpaqueWaterAndFadePasses_S265 (eax=view, esi=p_scene) */
static void __attribute__((naked)) stub_opaque_split(void)
{
    __asm__ __volatile__(
        "pushfd\n\t"
        "pushad\n\t"
        "call %P[fn]\n\t"
        "popad\n\t"
        "popfd\n\t"
        "jmp  dword ptr [%P[orig]]\n\t"
        : : [fn]"i"(pipe_opaque_split_c),
            [orig]"i"(&g_pipe_fn_post_opq)
    );
}

/* 0x40BC94 / 0x40BF4E (5B call): pre-BuildPlayerCameraAttachment_R118 (ecx=postfx, [esp+4]=view_idx) */
static void __attribute__((naked)) stub_pre_postfx(void)
{
    __asm__ __volatile__(
        "push ecx\n\t"
        "push edx\n\t"
        "push dword ptr [esp+12]\n\t"
        "push ecx\n\t"
        "call %P[fn]\n\t"
        "add  esp, 8\n\t"
        "pop  edx\n\t"
        "pop  ecx\n\t"
        "jmp  dword ptr [%P[orig]]\n\t"
        : : [fn]"i"(pipe_pre_postfx_c),
            [orig]"i"(&g_pipe_fn_build_cam)
    );
}

/* ---- Public API ---- */

int d3d_scene_pipe_install(void)
{
    if (g_pipe_active)
        return 1;

    if (!g_va.d3d.va_pipe_draw_view_2p || !g_va.d3d.va_pipe_draw_view_1p ||
        !g_va.d3d.fn_draw_player_view  || !g_va.d3d.fn_stretch_rect) {
        SM5_LOGW("d3d_pipe", "Incomplete VA profile for d3d_scene_pipe -> skipped");
        return 0;
    }

    /* Atomic pre-check of all 3 core sites */
    if (!sm5_hook_verify_rel32_target(g_va.d3d.va_pipe_draw_view_2p, 0xE8u,
                                      g_va.d3d.fn_draw_player_view) ||
        !sm5_hook_verify_rel32_target(g_va.d3d.va_pipe_draw_view_1p, 0xE8u,
                                      g_va.d3d.fn_draw_player_view) ||
        !sm5_hook_verify_masked(g_va.d3d.fn_stretch_rect, k_exp_stretch_rect, NULL, 7)) {
        SM5_LOGE("d3d_pipe", "Pre-check failed -> 0 scene-pipe hooks installed");
        return 0;
    }

    g_pipe_fn_draw_view = (d3d_pfn_draw_view_t)g_va.d3d.fn_draw_player_view;
    g_pipe_fn_post_opq  = g_va.d3d.fn_draw_post_opaque;
    g_pipe_fn_build_cam = g_va.d3d.fn_postfx_build_cam;

    if (!sm5_hook_patch_rel_call(g_va.d3d.va_pipe_draw_view_2p,
                                 (void *)pipe_draw_view_c,
                                 g_va.d3d.fn_draw_player_view, NULL,
                                 "d3d_pipe.draw_view_2p"))
        return 0;

    if (!sm5_hook_patch_rel_call(g_va.d3d.va_pipe_draw_view_1p,
                                 (void *)pipe_draw_view_c,
                                 g_va.d3d.fn_draw_player_view, NULL,
                                 "d3d_pipe.draw_view_1p"))
        return 0;

    if (!sm5_hook_install_detour(g_va.d3d.fn_stretch_rect,
                                 k_exp_stretch_rect, NULL, 7,
                                 (void *)stub_stretch_rect,
                                 &g_pipe_stretch_tramp,
                                 "d3d_pipe.stretch_rect"))
        return 0;

    g_pipe_active = 1;
    SM5_LOGI("d3d_pipe", "ACTIVE (3 core sites: draw_view_1p/2p, stretch_rect; opaque_split & pre_postfx lazy)");
    return 1;
}

void d3d_scene_pipe_shutdown(int proc_term)
{
    if (!g_pipe_active)
        return;
    SM5_LOGI("d3d_pipe", "stats: native=%u msaa=%u dlss=%u stretch=%u",
             g_stat_native, g_stat_msaa, g_stat_dlss, g_stat_stretch);
    g_pipe_stretch_armed = 0u;
    g_has_dlss           = 0;
    g_has_msaa           = 0;
    g_has_hdr            = 0;
    g_split_cb_count     = 0;
    g_prepfx_cb_count    = 0;
    g_view_cb_count      = 0;
    if (!proc_term) {
        g_pipe_active = 0;
    }
}

int d3d_scene_pipe_is_active(void)
{
    return g_pipe_active;
}

int d3d_scene_pipe_reg_dlss(const d3d_pipe_backend_t *be)
{
    if (!be || !be->draw_view)
        return 0;
    g_dlss_be = *be;
    __asm__ __volatile__("" ::: "memory");
    g_has_dlss = 1;
    return 1;
}

int d3d_scene_pipe_reg_msaa(const d3d_pipe_backend_t *be)
{
    if (!be || !be->draw_view)
        return 0;
    g_msaa_be = *be;
    __asm__ __volatile__("" ::: "memory");
    g_has_msaa = 1;
    return 1;
}

int d3d_scene_pipe_reg_hdr(const d3d_pipe_hdr_hooks_t *hdr)
{
    if (!hdr)
        return 0;
    g_hdr_hooks = *hdr;
    __asm__ __volatile__("" ::: "memory");
    g_has_hdr = 1;
    return 1;
}

int d3d_scene_pipe_reg_opaque_split(d3d_pipe_opaque_split_fn cb)
{
    int idx;
    if (!g_pipe_active || !cb || g_split_cb_count >= PIPE_MAX_SPLIT_CBS)
        return 0;
    if (!g_split_hooked) {
        if (!g_va.d3d.va_pipe_opaque_split || !g_va.d3d.fn_draw_post_opaque)
            return 0;
        g_pipe_fn_post_opq = g_va.d3d.fn_draw_post_opaque;
        if (!sm5_hook_patch_rel_call(g_va.d3d.va_pipe_opaque_split,
                                     (void *)stub_opaque_split,
                                     g_va.d3d.fn_draw_post_opaque,
                                     &g_pipe_fn_post_opq,
                                     "d3d_pipe.opaque_split"))
            return 0;
        g_split_hooked = 1;
        SM5_LOGI("d3d_pipe", "Armed lazy opaque/transparent split hook");
    }
    idx = g_split_cb_count;
    g_split_cbs[idx] = cb;
    __asm__ __volatile__("" ::: "memory");
    g_split_cb_count = idx + 1;
    return 1;
}

int d3d_scene_pipe_reg_pre_postfx(d3d_pipe_pre_postfx_fn cb)
{
    int idx;
    if (!g_pipe_active || !cb || g_prepfx_cb_count >= PIPE_MAX_PREPFX_CBS)
        return 0;
    if (!g_prepfx_hooked) {
        if (!g_va.d3d.va_pipe_pre_postfx_2p || !g_va.d3d.va_pipe_pre_postfx_1p ||
            !g_va.d3d.fn_postfx_build_cam)
            return 0;
        if (!sm5_hook_verify_rel32_target(g_va.d3d.va_pipe_pre_postfx_2p, 0xE8u,
                                          g_va.d3d.fn_postfx_build_cam) ||
            !sm5_hook_verify_rel32_target(g_va.d3d.va_pipe_pre_postfx_1p, 0xE8u,
                                          g_va.d3d.fn_postfx_build_cam))
            return 0;
        g_pipe_fn_build_cam = g_va.d3d.fn_postfx_build_cam;
        if (!sm5_hook_patch_rel_call(g_va.d3d.va_pipe_pre_postfx_2p,
                                     (void *)stub_pre_postfx,
                                     g_va.d3d.fn_postfx_build_cam,
                                     &g_pipe_fn_build_cam,
                                     "d3d_pipe.pre_postfx_2p"))
            return 0;
        if (!sm5_hook_patch_rel_call(g_va.d3d.va_pipe_pre_postfx_1p,
                                     (void *)stub_pre_postfx,
                                     g_va.d3d.fn_postfx_build_cam,
                                     NULL,
                                     "d3d_pipe.pre_postfx_1p"))
            return 0;
        g_prepfx_hooked = 1;
        SM5_LOGI("d3d_pipe", "Armed lazy shared pre-PostFX hook (1P/2P)");
    }
    idx = g_prepfx_cb_count;
    g_prepfx_cbs[idx] = cb;
    __asm__ __volatile__("" ::: "memory");
    g_prepfx_cb_count = idx + 1;
    return 1;
}

int d3d_scene_pipe_reg_view_cb(d3d_pipe_view_cb_fn cb)
{
    int idx;
    if (!cb || g_view_cb_count >= PIPE_MAX_VIEW_CBS)
        return 0;
    idx = g_view_cb_count;
    g_view_cbs[idx] = cb;
    __asm__ __volatile__("" ::: "memory");
    g_view_cb_count = idx + 1;
    return 1;
}

d3d_pipe_mode_t d3d_scene_pipe_cur_mode(void)
{
    return g_cur_mode;
}

int d3d_scene_pipe_in_view(void)
{
    return g_in_view;
}
