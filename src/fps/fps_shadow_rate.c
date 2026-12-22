/* ============================================================================
 * fps_shadow_rate.c - Split Near Every-Frame + Far 60/30Hz Shadow Decoupling
 *
 * Hooks:
 *   - va_shadow_pass_1p_call (TW 0x0040BF0F, call fn_draw_shadow_pass)
 *   - va_shadow_pass_2p_call (TW 0x0040BC45, call fn_draw_shadow_pass)
 *
 * Modes (g_fps_cfg.shadow_rate_div):
 *    0      : full render-rate shadows (Near + Far every render frame)
 *   -1      : Near every render frame + Far 60Hz reuse (DEFAULT; falls back
 *             to 60Hz single-map reuse when dual-cascade is inactive)
 *   -2..-6  : Near every render frame + Far 60/N Hz reuse (e.g. -2 = Far 30Hz)
 *    1      : Both Near+Far 60Hz reuse
 *    2..6   : Both Near+Far 60/N Hz reuse (e.g. 2 = Both 30Hz)
 *
 * Dual-cascade integration:
 *   Calls native direct API in src/gfx/shadow/shadow_cascade.h directly
 *   with zero dynamic lookup or signature scanning overhead.
 * ============================================================================ */
#include "fps_internal.h"
#include "gfx/shadow/shadow_cascade.h"
#include "sm5_hook.h"
#include "sm5_log.h"

static int    g_sh_cache_valid = 0;
static int    g_sh_sim_countdown = 0;
static int    g_sh_last_div = -1;
static float  g_sh_cached_m_far[16];
static int    g_sh_cached_m_far_valid = 0;
static void  *g_sh_last_mapper = NULL;
static void  *g_sh_last_far_tex = NULL;

/* ---- Engine Helpers ---- */

static inline void fps_call_draw_shadow_pass(int view_idx)
{
    uint32_t fn = (uint32_t)g_va.fps.fn_draw_shadow_pass;
    if (!fn) return;
    __asm__ __volatile__ (
        "call %0"
        : "+a"(fn), "+D"(view_idx)
        :
        : "ecx", "edx", "cc", "memory",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7"
    );
}

static uint8_t *fps_get_shadow_mapper(void)
{
    uint8_t *alt, *mapper;
    uint32_t vt;
    if (!g_va.fps.dat_subobj_alt_ptr) return NULL;
    alt = *(uint8_t * const *)(uintptr_t)g_va.fps.dat_subobj_alt_ptr;
    if (!sm5_is_valid_ptr(alt)) return NULL;
    mapper = *(uint8_t * const *)(alt + 0x14u);
    if (!sm5_is_valid_ptr(mapper)) return NULL;
    vt = *(const uint32_t *)mapper;
    if (vt != (uint32_t)g_va.fps.vft_lsp_shadow_mapper &&
        vt != (uint32_t)g_va.fps.vft_shadow_mapper)
        return NULL;
    return mapper;
}

/* ---- Hook Handler ---- */

static void __cdecl __attribute__((used, noinline, force_align_arg_pointer))
fps_on_draw_shadow_pass(int view_idx)
{
    int sdiv = g_fps_cfg.shadow_rate_div;
    int split_near_every, reuse_div;
    uint8_t *mapper = NULL;
    void *far_tex = NULL;
    int cascade_ok;

    if (sdiv < -6) sdiv = -6;
    if (sdiv > 6)  sdiv = 6;

    if (sdiv != g_sh_last_div) {
        g_sh_last_div = sdiv;
        g_sh_cache_valid = 0;
        g_sh_sim_countdown = 0;
        g_sh_cached_m_far_valid = 0;
    }

    if (!g_fps_state.battle_active) {
        g_sh_cache_valid = 0;
        g_sh_sim_countdown = 0;
        g_sh_cached_m_far_valid = 0;
        fps_call_draw_shadow_pass(view_idx);
        return;
    }

    cascade_ok = gfx_shadow_cascade_is_active();
    if (!cascade_ok) {
        g_fps_cfg.shadow_unit_cull_kept  = 0;
        g_fps_cfg.shadow_unit_cull_total = 0;
    }

    mapper = fps_get_shadow_mapper();
    if (mapper)
        far_tex = *(void * const *)(mapper + 0xFCu);

    if (mapper != g_sh_last_mapper || far_tex != g_sh_last_far_tex) {
        g_sh_last_mapper = mapper;
        g_sh_last_far_tex = far_tex;
        g_sh_cache_valid = 0;
        g_sh_sim_countdown = 0;
        g_sh_cached_m_far_valid = 0;
    }

    split_near_every = (sdiv < 0) ? 1 : 0;
    reuse_div        = (sdiv < 0) ? -sdiv : sdiv;

    if (reuse_div >= 1 &&
        view_idx == 0 &&
        fps_get_num_views() == 1 &&
        g_sh_cache_valid) {
        int skip_far = 0;
        if (g_fps_state.cur_sim_ticks == 0) {
            skip_far = 1;
        } else if (reuse_div >= 2 && g_sh_sim_countdown > 0) {
            g_sh_sim_countdown--;
            skip_far = 1;
        }

        if (skip_far) {
            if (g_fps_state.cur_sim_ticks > 0 && g_sh_cached_m_far_valid && mapper)
                memcpy(mapper + 0x18u, g_sh_cached_m_far, 64u);

            if (split_near_every && cascade_ok && mapper && g_sh_cached_m_far_valid) {
                int64_t t0 = fps_qpc_now();
                if (gfx_shadow_cascade_run_near_only(0)) {
                    uint32_t kept = 0, tot = 0;
                    gfx_shadow_cascade_get_unit_cull_stats(&kept, &tot);
                    g_fps_cfg.shadow_unit_cull_kept  = (int)kept;
                    g_fps_cfg.shadow_unit_cull_total = (int)tot;
                    g_fps_state.win_shadow_near_ms_sum +=
                        (double)(fps_qpc_now() - t0) * g_fps_state.inv_qpc_freq * 1000.0;
                    g_fps_state.win_shadow_near_calls++;
                    g_fps_cfg.shadow_near_runs++;
                    g_fps_cfg.shadow_far_skips++;
                    return;
                }
            }

            g_fps_cfg.shadow_far_skips++;
            return;
        }
    }

    /* Full shadow pass (Near + Far) */
    {
        int64_t t0 = fps_qpc_now();
        fps_call_draw_shadow_pass(view_idx);
        if (cascade_ok) {
            uint32_t kept = 0, tot = 0;
            gfx_shadow_cascade_get_unit_cull_stats(&kept, &tot);
            g_fps_cfg.shadow_unit_cull_kept  = (int)kept;
            g_fps_cfg.shadow_unit_cull_total = (int)tot;
        }
        g_fps_state.win_shadow_ms_sum +=
            (double)(fps_qpc_now() - t0) * g_fps_state.inv_qpc_freq * 1000.0;
        g_fps_state.win_shadow_calls++;
        g_fps_cfg.shadow_full_runs++;

        if (fps_get_num_views() == 1 && view_idx == 0) {
            if (mapper) {
                memcpy(g_sh_cached_m_far, mapper + 0x18u, 64u);
                g_sh_cached_m_far_valid = 1;
            }
            g_sh_cache_valid = 1;
            g_sh_sim_countdown = (reuse_div >= 2) ? (reuse_div - 1) : 0;
        } else {
            g_sh_cache_valid = 0;
            g_sh_sim_countdown = 0;
            g_sh_cached_m_far_valid = 0;
        }
    }
}

/* 0x40BF0F (1P) & 0x40BC45 (2P): char __usercall DrawShadowPass(edi=view_idx) ret (return value ignored by callers) */
static void __attribute__((naked)) fps_hook_draw_shadow_pass_asm(void)
{
    __asm__ __volatile__ (
        "pushfd\n"
        "pushad\n"
        SM5_ASM_SAVE_XMM
        "push edi\n"
        "call _fps_on_draw_shadow_pass\n"
        "add  esp, 4\n"
        SM5_ASM_RESTORE_XMM
        "popad\n"
        "popfd\n"
        "ret\n"
    );
}

/* ---- Public Sub-module API ---- */

void fps_shadow_on_sim_ticks(int sim_ticks)
{
    (void)sim_ticks;
}

void fps_shadow_invalidate(void)
{
    g_sh_cache_valid = 0;
    g_sh_sim_countdown = 0;
    g_sh_cached_m_far_valid = 0;
    g_sh_last_mapper = NULL;
    g_sh_last_far_tex = NULL;
}

int fps_shadow_install(void)
{
    int ok = 1;

    if (!g_va.fps.va_shadow_pass_1p_call || !g_va.fps.va_shadow_pass_2p_call ||
        !g_va.fps.fn_draw_shadow_pass) {
        SM5_LOGW("fps_shadow", "Missing shadow pass VAs in active profile; skipped");
        return 0;
    }

    ok &= sm5_hook_patch_rel_call(g_va.fps.va_shadow_pass_1p_call,
                                  (void *)fps_hook_draw_shadow_pass_asm,
                                  g_va.fps.fn_draw_shadow_pass, NULL,
                                  "fps.shadow_pass_1p");
    ok &= sm5_hook_patch_rel_call(g_va.fps.va_shadow_pass_2p_call,
                                  (void *)fps_hook_draw_shadow_pass_asm,
                                  g_va.fps.fn_draw_shadow_pass, NULL,
                                  "fps.shadow_pass_2p");
    return ok;
}

void fps_shadow_shutdown(void)
{
    fps_shadow_invalidate();
}
