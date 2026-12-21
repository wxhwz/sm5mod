/* ============================================================================
 * fps_interp_fx.c - Env Shader Time, PostFX Rate-Sync, M4 BattleHeap Effects,
 *                   35 CLocusEffect Ribbons, Weather Particles, Stage Dynamic
 *                   Objects & Custom Particle Quads
 * ============================================================================ */
#include "fps_internal.h"
#include "sm5_hook.h"
#include "sm5_log.h"

#include <stdlib.h>

/* Engine struct invariant offsets (verified in IDA + live CE) */
#define SCENE_OFF_OPLW_FLAG   0x27FC0u
#define SCENE_OFF_CLOUD       0x28298u
#define SCENE_OFF_ARENAS      0x274F0u
#define SCENE_OFF_DCUR        0x27FC4u
#define SCENE_OFF_BANK        0x2B570u

#define SHMGR_OFF_CBLOCK      0x30u
#define CBLOCK_OFF_DIRTY0     0x00u
#define CBLOCK_OFF_C29_VAL    0x784u
#define CBLOCK_OFF_C29_VEC4   0x7A0u

#define CAM_SLOT_BASE         0x38u
#define CAM_SLOT_STRIDE       0x280u

#define FPS_MAX_FX_CONTS       512u
#define FPS_MAX_RIBBONS        35u
#define FPS_MAX_RIBBON_ROWS    18u
#define FPS_MAX_WEATHER_PARTS  2048u
#define FPS_MAX_SDYN_SCAN      8192u
#define FPS_SDYN_HASH_SIZE     16384u
#define FPS_SDYN_HASH_MASK     (FPS_SDYN_HASH_SIZE - 1u)
#define FPS_MAX_SDYN_JOBS      256u
#define FPS_MAX_SDYN_SNAP_VEC4 4096u

typedef struct {
    void    *obj_slot;
    void    *inner;
    float   *live_mat;
    uint32_t cont_idx;
    uint16_t prev_idx;
    uint16_t interp_ok;
} fps_fx_cont_t;

typedef struct {
    uint8_t *sub;
    float   *hist_ptr;
    uint32_t rows;
    uint32_t interp_ok;
    float    cur_l0[FPS_MAX_RIBBON_ROWS][3];
    float    prev_l1[FPS_MAX_RIBBON_ROWS][3];
} fps_ribbon_slot_t;

typedef struct {
    float   *live_pos;
    float    age;
    uint16_t prev_idx;
    uint16_t interp_ok;
} fps_weather_part_t;

typedef struct {
    void    *p_md;
    void    *p_mt;
    uint32_t off;
    uint16_t bytes;
    uint8_t  view;
    uint8_t  pad;
} fps_sdyn_entry_t;

typedef struct {
    uint32_t cur_off;
    uint32_t prev_off;
    uint32_t snap_vec4;
    uint16_t vec4_cnt;
    uint8_t  view;
    uint8_t  pad;
} fps_sdyn_job_t;

/* Live render-rate dt for BattleHeap effects (referenced by patched mulss @ va_fx_dt_disp32) */
static float g_effect_dt = 0.016666668f;

/* FadeTimer30 & FeedbackBlur state */
static uint32_t g_fade30_last_sim_seq = 0xFFFFFFFFu;
static float    g_fbblur_border_acc   = 0.0f;

/* Env shader time (c29, PTShimmer, cloud backdrop yaw) */
static uint8_t *g_c29_block_ptr = NULL;
static float    g_c29_prev[4], g_c29_cur[4];
static int      g_c29_cur_valid = 0, g_c29_interp_ok = 0, g_c29_dirty = 0;

static float   *g_shimmer_ptr = NULL;
static float    g_shimmer_prev = 0.0f, g_shimmer_cur = 0.0f;
static int      g_shimmer_cur_valid = 0, g_shimmer_interp_ok = 0, g_shimmer_dirty = 0;

static uint8_t *g_cloud_ptr = NULL;
static float    g_cloud_yaw_prev = 0.0f, g_cloud_yaw_cur = 0.0f;
static float    g_cloud_mat_cur[16];
static int      g_cloud_cur_valid = 0, g_cloud_interp_ok = 0, g_cloud_dirty = 0;

/* M4 BattleHeap CEffectContainer buffers */
static fps_fx_cont_t *g_fx_prev_slots = NULL;
static fps_fx_cont_t *g_fx_cur_slots  = NULL;
static float         *g_fx_prev_mats  = NULL;
static float         *g_fx_cur_mats   = NULL;
static uint32_t       g_fx_prev_count = 0, g_fx_cur_count = 0;
static int            g_fx_cont_dirty = 0;

/* M4 35 CLocusEffect ribbons */
static fps_ribbon_slot_t g_ribbon_slots[FPS_MAX_RIBBONS];
static uint32_t          g_ribbon_count = 0;
static int               g_ribbon_dirty = 0;

/* M4 CWeatherEffectManager particles */
static fps_weather_part_t *g_weather_prev_slots = NULL;
static fps_weather_part_t *g_weather_cur_slots  = NULL;
static float              *g_weather_prev_pos   = NULL;
static float              *g_weather_cur_pos    = NULL;
static uint32_t            g_weather_prev_count = 0, g_weather_cur_count = 0;
static int                 g_weather_dirty      = 0;

/* M4 p_scene dynamic stage objects */
static fps_sdyn_entry_t *g_sdyn_prev_entries = NULL;
static fps_sdyn_entry_t *g_sdyn_cur_entries  = NULL;
static uint32_t          g_sdyn_prev_count   = 0, g_sdyn_cur_count = 0;
static int32_t          *g_sdyn_prev_hash    = NULL;
static fps_sdyn_job_t   *g_sdyn_jobs         = NULL;
static uint32_t          g_sdyn_job_count    = 0;
static float            *g_sdyn_cur_snap     = NULL;
static uint32_t          g_sdyn_snap_used    = 0;
static uint8_t          *g_sdyn_scene        = NULL;
static int               g_sdyn_cur_bank     = -1;
static int               g_sdyn_old_bank     = -1;
static uint8_t          *g_sdyn_prev_arena_base[2] = { NULL, NULL };
static uint32_t          g_sdyn_prev_arena_cur[2]  = { 0, 0 };
static uint8_t          *g_sdyn_cur_arena_base[2]  = { NULL, NULL };
static uint32_t          g_sdyn_cur_arena_cur[2]   = { 0, 0 };
static int               g_sdyn_jobs_valid   = 0;
static int               g_sdyn_dirty        = 0;

/* Dynamic VA globals for asm stubs */
static uint32_t __attribute__((used)) g_va_fn_fx_render_dl   = 0;
static uint32_t __attribute__((used)) g_va_fn_ribbon_bezier  = 0;

/* ---- Deferment predicates ---- */

static inline int fps_fx_defer_active(void)
{
    return (g_fps_state.battle_active &&
            g_fps_cfg.interp_enable &&
            g_fps_cfg.fx_render_rate &&
            ((uint32_t)g_fps_cfg.interp_flags & FPS_IFLAG_EFFECTS));
}

static inline int fps_ribbon_defer_active(void)
{
    return (g_fps_state.battle_active &&
            g_fps_cfg.interp_enable &&
            ((uint32_t)g_fps_cfg.interp_flags & FPS_IFLAG_RIBBONS));
}

static inline int fps_custompt_defer_active(void)
{
    return (g_fps_state.battle_active &&
            g_fps_cfg.interp_enable &&
            ((uint32_t)g_fps_cfg.interp_flags & FPS_IFLAG_STAGE_DYN));
}

/* ---- Register-ABI helper for RG_BattleHeap_UpdateBezierSubObject_R129 (eax=p_sub) ---- */

static void fps_call_update_bezier(void *p_sub)
{
    uint32_t fn = g_va_fn_ribbon_bezier;
    if (!fn) return;
    __asm__ __volatile__ (
        "call %[fn]\n"
        :
        : "a"(p_sub), [fn]"r"(fn)
        : "ecx", "edx", "memory", "cc",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7"
    );
}

/* ---- Env pointer helpers ---- */

static inline uint8_t *fps_get_c29_block(uint8_t *scene)
{
    uint8_t *sh_mgr;
    if (!sm5_is_valid_ptr(scene) || *(const uint8_t *)(scene + SCENE_OFF_OPLW_FLAG) == 0)
        return NULL;
    if (!g_va.fps.dat_shmgr_ptr) return NULL;
    sh_mgr = *(uint8_t * const *)(uintptr_t)g_va.fps.dat_shmgr_ptr;
    if (!sm5_is_valid_ptr(sh_mgr)) return NULL;
    return *(uint8_t * const *)(sh_mgr + SHMGR_OFF_CBLOCK);
}

static inline float *fps_get_shimmer_time_ptr(void)
{
    uint8_t *bh, *sub, *slot_obj;
    uint32_t idx;
    if (!g_va.fps.dat_battle_heap_ptr || !g_va.fps.dat_subobj_tbl_ptr) return NULL;
    bh  = *(uint8_t * const *)(uintptr_t)g_va.fps.dat_battle_heap_ptr;
    sub = *(uint8_t * const *)(uintptr_t)g_va.fps.dat_subobj_tbl_ptr;
    if (!sm5_is_valid_ptr(bh) || !sm5_is_valid_ptr(sub)) return NULL;
    idx = *(const uint32_t *)(bh + 0x48u);
    if (idx >= 4096u) return NULL;
    slot_obj = *(uint8_t * const *)(sub + 0x108u + idx * 4u);
    if (!sm5_is_valid_ptr(slot_obj)) return NULL;
    return (float *)((slot_obj - 8u) + 0x950u);
}

static inline uint8_t *fps_get_cloud_backdrop(uint8_t *scene)
{
    if (!sm5_is_valid_ptr(scene)) return NULL;
    return *(uint8_t * const *)(scene + SCENE_OFF_CLOUD);
}

static inline uint32_t fps_hash_sdyn(const void *p_md, const void *p_mt)
{
    uint32_t x = (uint32_t)(uintptr_t)p_mt ^ ((uint32_t)(uintptr_t)p_md * 0x9E3779B1u);
    x ^= x >> 16;
    x *= 0x45D9F3Bu;
    x ^= x >> 16;
    return x & FPS_SDYN_HASH_MASK;
}

/* ---- Scanners ---- */

static uint32_t fps_scan_fx_containers(fps_fx_cont_t *out_slots, float *out_mats, uint32_t max_slots)
{
    uint8_t *bh, *p_tbl;
    uint32_t r, sc = 0;

    if (!g_va.fps.dat_battle_heap_ptr) return 0;
    bh = *(uint8_t * const *)(uintptr_t)g_va.fps.dat_battle_heap_ptr;
    if (!sm5_is_valid_ptr(bh)) return 0;
    p_tbl = *(uint8_t * const *)(bh + 0xE24u);
    if (!sm5_is_valid_ptr(p_tbl)) return 0;

    for (r = 0; r < 0x123u && sc < max_slots; r++) {
        uint32_t cnt = *(const uint32_t *)(p_tbl + r * 8u);
        uint8_t **arr;
        uint32_t j;
        if (cnt == 0 || cnt > 256u) continue;
        arr = *(uint8_t ** const *)(bh + 0x500u + r * 4u);
        if (!sm5_is_valid_ptr(arr)) continue;
        for (j = 0; j < cnt && sc < max_slots; j++) {
            uint8_t *obj = arr[j];
            uint8_t *inner;
            uint32_t nc, c;
            if (!sm5_is_valid_ptr(obj)) continue;
            if ((*(const uint8_t *)(obj + 8u) & 1u) == 0) continue;
            inner = *(uint8_t * const *)(obj + 20u);
            if (!sm5_is_valid_ptr(inner)) continue;
            nc = *(const uint32_t *)(inner + 24u);
            if (nc == 0 || nc > 32u) continue;
            for (c = 0; c < nc && sc < max_slots; c++) {
                float *mat = (float *)(inner + 64u + c * 160u);
                fps_fx_cont_t *s = &out_slots[sc];
                s->obj_slot  = obj;
                s->inner     = inner;
                s->live_mat  = mat;
                s->cont_idx  = c;
                s->prev_idx  = 0;
                s->interp_ok = 0;
                memcpy(&out_mats[sc * 16u], mat, 64u);
                sc++;
            }
        }
    }
    return sc;
}

static void fps_scan_ribbons(void)
{
    uint8_t *bh;
    uint32_t sc = 0, i;

    g_ribbon_count = 0;
    if (!g_va.fps.dat_battle_heap_ptr) return;
    bh = *(uint8_t * const *)(uintptr_t)g_va.fps.dat_battle_heap_ptr;
    if (!sm5_is_valid_ptr(bh)) return;

    for (i = 0; i < FPS_MAX_RIBBONS; i++) {
        uint8_t *sub = (i < 30u)
            ? (bh + 0x16A8u + 3364u + i * 84u)
            : (bh + 0x16A8u + 5884u + (i - 30u) * 96u);
        if (*(const uint32_t *)(sub + 48u) != 0) {
            uint32_t rows_m1 = *(const uint32_t *)(sub + 8u);
            float *hist  = *(float * const *)(sub + 36u);
            void *coeffs = *(void * const *)(sub + 32u);
            if (rows_m1 < FPS_MAX_RIBBON_ROWS && sm5_is_valid_ptr(hist) && sm5_is_valid_ptr(coeffs)) {
                uint32_t rows = rows_m1 + 1u, r;
                fps_ribbon_slot_t *s = &g_ribbon_slots[sc];
                float dx = hist[0]  - hist[1];
                float dy = hist[8]  - hist[9];
                float dz = hist[16] - hist[17];
                s->sub      = sub;
                s->hist_ptr = hist;
                s->rows     = rows;
                for (r = 0; r < rows; r++) {
                    const float *row = hist + r * 24u;
                    s->cur_l0[r][0]  = row[0];
                    s->cur_l0[r][1]  = row[8];
                    s->cur_l0[r][2]  = row[16];
                    s->prev_l1[r][0] = row[1];
                    s->prev_l1[r][1] = row[9];
                    s->prev_l1[r][2] = row[17];
                }
                s->interp_ok = ((dx * dx + dy * dy + dz * dz) <= (300.0f * 300.0f)) ? 1u : 0u;
                sc++;
            }
        }
    }
    g_ribbon_count = sc;
}

static uint32_t fps_scan_weather_particles(int nviews, fps_weather_part_t *out_slots,
                                           float *out_pos, uint32_t max_parts)
{
    uint8_t *bh, *wm;
    int v;
    uint32_t sc = 0;

    if (!g_va.fps.dat_battle_heap_ptr) return 0;
    bh = *(uint8_t * const *)(uintptr_t)g_va.fps.dat_battle_heap_ptr;
    if (!sm5_is_valid_ptr(bh)) return 0;
    wm = bh + 0x62C8u;

    for (v = 0; v < nviews && v < 2 && sc < max_parts; v++) {
        uint32_t l;
        for (l = 0; l < 9u && sc < max_parts; l++) {
            uint8_t *lp = *(uint8_t * const *)(wm + 4u * ((uint32_t)v * 9u + 1206u + l));
            uint32_t nch, j;
            if (!sm5_is_valid_ptr(lp)) continue;
            nch = *(const uint32_t *)(lp + 44u);
            if (nch == 0 || nch > 16u) continue;
            for (j = 0; j < nch && sc < max_parts; j++) {
                uint8_t *ch = *(uint8_t * const *)(lp + 4u + j * 20u);
                uint32_t flags, max_p, k;
                uint8_t *arr;
                if (!sm5_is_valid_ptr(ch)) continue;
                flags = *(const uint32_t *)(ch + 108u);
                if ((flags & 1u) == 0) continue;
                max_p = *(const uint32_t *)(ch + 8u);
                arr   = *(uint8_t * const *)(ch + 12u);
                if (max_p == 0 || max_p > 1024u || !sm5_is_valid_ptr(arr)) continue;
                for (k = 0; k < max_p && sc < max_parts; k++) {
                    uint8_t *p = arr + k * 64u;
                    float age  = *(const float *)(p + 44u);
                    float life = *(const float *)(p + 48u);
                    if (life > age) {
                        fps_weather_part_t *s = &out_slots[sc];
                        s->live_pos  = (float *)(p + 4u);
                        s->age       = age;
                        s->prev_idx  = 0;
                        s->interp_ok = 0;
                        memcpy(&out_pos[sc * 4u], p + 4u, 16u);
                        sc++;
                    }
                }
            }
        }
    }
    return sc;
}

static uint32_t fps_scan_scene_dyn_entries(uint8_t *scene, int bank, int nviews,
                                           fps_sdyn_entry_t *out, uint32_t max_entries)
{
    int32_t disp;
    uint8_t *slot_base;
    uint32_t dcur, i, count = 0;
    const fps_bank_desc_t *a0, *a1;
    uintptr_t a0_s = 0, a0_e = 0, a1_s = 0, a1_e = 0;

    if (!sm5_is_valid_ptr(scene) || (bank != 0 && bank != 1) || !g_va.fps.va_scene_slots_disp32)
        return 0;
    disp = *(const int32_t *)(uintptr_t)g_va.fps.va_scene_slots_disp32;
    slot_base = (uint8_t *)((uintptr_t)scene + (uintptr_t)(intptr_t)disp);
    if (!sm5_is_valid_ptr(slot_base)) return 0;

    dcur = *(const uint32_t *)(scene + SCENE_OFF_DCUR);
    if (dcur == 0 || dcur > 40960u) return 0;

    a0 = (const fps_bank_desc_t *)(scene + SCENE_OFF_ARENAS + (uint32_t)bank * 24u);
    if (sm5_is_valid_ptr(a0->base) && a0->cursor > 0 && a0->cursor <= a0->capacity) {
        a0_s = (uintptr_t)a0->base;
        a0_e = a0_s + (uintptr_t)a0->cursor;
    }
    if (nviews > 1) {
        a1 = (const fps_bank_desc_t *)(scene + SCENE_OFF_ARENAS + (uint32_t)bank * 24u + 12u);
        if (sm5_is_valid_ptr(a1->base) && a1->cursor > 0 && a1->cursor <= a1->capacity) {
            a1_s = (uintptr_t)a1->base;
            a1_e = a1_s + (uintptr_t)a1->cursor;
        }
    }
    if (a0_s == 0 && a1_s == 0) return 0;

    for (i = 0; i < dcur && count < max_entries; i++) {
        const uint8_t *sl = slot_base + i * 68u;
        uint8_t *p_md = *(uint8_t * const *)(sl + 12u);
        void    *p_mt = *(void * const *)(sl + 16u);
        uintptr_t p_m = *(const uintptr_t *)(sl + 40u);
        uint8_t v;
        uintptr_t b_s, b_e;

        if (!sm5_is_valid_ptr(p_md) || !p_mt || p_m == 0) continue;
        if (a0_s && p_m >= a0_s && p_m < a0_e)      { v = 0u; b_s = a0_s; b_e = a0_e; }
        else if (a1_s && p_m >= a1_s && p_m < a1_e) { v = 1u; b_s = a1_s; b_e = a1_e; }
        else continue;

        {
            uint8_t *t1 = *(uint8_t * const *)(p_md + 48u);
            uint8_t *t2 = sm5_is_valid_ptr(t1) ? *(uint8_t * const *)(t1 + 12u) : NULL;
            uint8_t *t3 = sm5_is_valid_ptr(t2) ? *(uint8_t * const *)(t2) : NULL;
            if (!sm5_is_valid_ptr(t3)) continue;
            {
                uint32_t n_mats = *(const uint32_t *)(t3 + 16u);
                uint32_t bytes;
                if (n_mats == 0 || n_mats > 16u) continue;
                bytes = n_mats * 48u;
                if (p_m + bytes > b_e) continue;
                {
                    fps_sdyn_entry_t *e = &out[count++];
                    e->p_md  = p_md;
                    e->p_mt  = p_mt;
                    e->off   = (uint32_t)(p_m - b_s);
                    e->bytes = (uint16_t)bytes;
                    e->view  = v;
                    e->pad   = 0;
                }
            }
        }
    }
    return count;
}

/* ---- Hook Handlers ---- */

/* 1) FadeTimer30 @ 0x590200 (__thiscall int32_t(uint8_t *p_cmd_line)) */
static int32_t __fastcall __attribute__((noinline, force_align_arg_pointer))
fps_on_fade_timer30(uint8_t *p_cmd_line, void *edx_unused)
{
    int32_t *p_tick;
    int32_t tick;
    float t, f_alpha;
    (void)edx_unused;

    if (!g_fps_state.battle_active || !((uint32_t)g_fps_cfg.interp_flags & FPS_IFLAG_FADE30)) {
        typedef int32_t (__thiscall *pfn_fade30_t)(void *);
        return ((pfn_fade30_t)(uintptr_t)g_va.fps.fn_fade_timer30)(p_cmd_line);
    }
    if (!sm5_is_valid_ptr(p_cmd_line))
        return -1;

    p_tick = (int32_t *)(p_cmd_line + 0x54u);
    tick = *p_tick;
    if (tick < 0)
        return tick;

    if (g_fps_state.cur_sim_ticks > 0 && g_fade30_last_sim_seq != g_fps_state.sim_tick_seq) {
        int32_t step = g_fps_state.cur_sim_ticks;
        int32_t next_tick = tick + step;
        g_fade30_last_sim_seq = g_fps_state.sim_tick_seq;
        if (next_tick >= 30) {
            *p_tick = -1;
            return -1;
        }
        *p_tick = next_tick;
        tick = next_tick;
    } else if (tick >= 30) {
        *p_tick = -1;
        return -1;
    }

    t = (float)(tick > 0 ? (tick - 1) : 0) + (g_fps_cfg.interp_enable ? g_fps_cfg.alpha_last : 0.0f);
    if (t < 0.0f) t = 0.0f;
    if (t >= 30.0f) return tick;
    if (t < 10.0f)      f_alpha = t * 0.04f;
    else if (t < 20.0f) f_alpha = 0.4f;
    else                f_alpha = (1.0f - (t - 20.0f) * 0.1f) * 0.4f;

    *(float *)(p_cmd_line + 0x28u)   = f_alpha;
    *(uint8_t *)(p_cmd_line + 0x31u) = 1u;
    return tick;
}

/* 2) FeedBackBlur_Composite @ 0x5902FF (__thiscall char(void *pFB, float fPow, int32_t nBorder, uint32_t bRst)) */
static char __fastcall __attribute__((noinline, force_align_arg_pointer))
fps_on_fbblur_composite(void *p_fb, void *edx_unused, float f_pow, int32_t n_border, uint32_t b_rst)
{
    typedef char (__thiscall *pfn_fbblur_t)(void *, float, int32_t, uint32_t);
    (void)edx_unused;

    if (g_fps_state.battle_active && ((uint32_t)g_fps_cfg.interp_flags & FPS_IFLAG_FBBLUR)) {
        float fps = g_fps_cfg.fps_render_ema;
        if (fps < 55.0f && g_fps_cfg.target_fps > 60)
            fps = (float)g_fps_cfg.target_fps;
        if (fps >= 63.0f) {
            float scale = fps / 60.0f;
            f_pow *= scale;
            if (n_border > 0) {
                float exact = (float)n_border / scale + g_fbblur_border_acc;
                int32_t emit = (int32_t)exact;
                g_fbblur_border_acc = exact - (float)emit;
                n_border = emit;
            }
        }
    }
    return ((pfn_fbblur_t)(uintptr_t)g_va.fps.fn_fbblur_comp)(p_fb, f_pow, n_border, b_rst);
}

/* 3) M4 Sim-pass deferment hooks (standard __stdcall, zero asm needed!) */
static void __stdcall __attribute__((noinline, force_align_arg_pointer))
fps_hook_fx_slot_update(void *bh)
{
    typedef void (__stdcall *pfn_fx_upd_t)(void *);
    if (fps_fx_defer_active())
        return;
    ((pfn_fx_upd_t)(uintptr_t)g_va.fps.fn_fx_slot_update)(bh);
}

static char __stdcall __attribute__((noinline, force_align_arg_pointer))
fps_hook_fx_build_dl(void *bh, int view_idx)
{
    typedef char (__stdcall *pfn_fx_bld_t)(void *, int);
    if (fps_fx_defer_active())
        return 1;
    return ((pfn_fx_bld_t)(uintptr_t)g_va.fps.fn_fx_build_dl)(bh, view_idx);
}

static char __stdcall __attribute__((noinline, force_align_arg_pointer))
fps_hook_ribbon_update35(void *bh)
{
    typedef char (__stdcall *pfn_rib_t)(void *);
    if (fps_ribbon_defer_active())
        return 1;
    return ((pfn_rib_t)(uintptr_t)g_va.fps.fn_ribbon_update35)(bh);
}

static char __stdcall __attribute__((noinline, force_align_arg_pointer))
fps_hook_custompt_build(void *ent, int view_idx)
{
    typedef char (__stdcall *pfn_cpt_t)(void *, int);
    if (fps_custompt_defer_active())
        return 1;
    return ((pfn_cpt_t)(uintptr_t)g_va.fps.fn_custompt_build)(ent, view_idx);
}

/* 4) M4 Fallback safety hook @ 0x5852B1 (syncs FX display-list camera if EFFECTS=0 while CAM=1) */
static void __cdecl __attribute__((used, noinline, force_align_arg_pointer))
fps_sync_fx_dl_camera_c(uint8_t *p_dl, uint8_t *p_bh)
{
    uint32_t flags = (uint32_t)g_fps_cfg.interp_flags;
    uint8_t *view_ctx, *cam, *arr, *p_job;
    uint32_t cur_idx, nslots;
    int view_idx;

    if (!g_fps_state.battle_active || !g_fps_cfg.interp_enable) return;
    if ((flags & FPS_IFLAG_CAM) == 0 || (flags & FPS_IFLAG_EFFECTS) != 0) return;
    if (!sm5_is_valid_ptr(p_dl) || !sm5_is_valid_ptr(p_bh) || !g_va.fps.dat_view_ctx_ptr) return;

    view_ctx = *(uint8_t * const *)(uintptr_t)g_va.fps.dat_view_ctx_ptr;
    if (!sm5_is_valid_ptr(view_ctx)) return;

    view_idx = (*(uint8_t * const *)(p_bh + 0x24u) == p_dl) ? 1 : 0;
    nslots   = *(const uint32_t *)(p_dl + 0x24u);
    cur_idx  = *(const uint32_t *)(p_dl + 0x28u);
    arr      = *(uint8_t * const *)(p_dl + 0x2Cu);
    if (nslots == 0 || cur_idx >= nslots || !sm5_is_valid_ptr(arr)) return;

    p_job = arr + cur_idx * 624u;
    while (*(const volatile uint32_t *)(p_job + 12u) == 1u)
        Sleep(0);

    cam = view_ctx + CAM_SLOT_BASE + (uint32_t)view_idx * CAM_SLOT_STRIDE;
    memcpy(p_job + 0xE0u, cam + 0x04u, 0x150u);
}

static void __attribute__((naked)) fps_stub_fx_render_dl(void)
{
    __asm__ __volatile__ (
        "push ecx\n"
        "push edx\n"
        "push edi\n"
        "push dword ptr [esp + 16]\n"
        "call _fps_sync_fx_dl_camera_c\n"
        "add  esp, 8\n"
        "pop  edx\n"
        "pop  ecx\n"
        "jmp  dword ptr [_g_va_fn_fx_render_dl]\n"
    );
}

/* ---- Snapshot / Apply / Async Dispatch / Restore / Invalidate ---- */

int fps_fx_is_dirty(void)
{
    return (g_c29_dirty || g_shimmer_dirty || g_cloud_dirty ||
            g_fx_cont_dirty || g_ribbon_dirty || g_weather_dirty || g_sdyn_dirty);
}

static void fps_fx_restore_env_live(uint8_t *scene)
{
    if (g_c29_dirty) {
        uint8_t *blk = fps_get_c29_block(scene);
        if (blk && blk == g_c29_block_ptr) {
            memcpy(blk + CBLOCK_OFF_C29_VEC4, g_c29_cur, 16u);
            *(uint8_t *)(blk + CBLOCK_OFF_C29_VAL) = 1u;
            *(uint32_t *)(blk + CBLOCK_OFF_DIRTY0) |= (1u << 29);
        }
        g_c29_dirty = 0;
    }
    if (g_shimmer_dirty) {
        float *p_sh = fps_get_shimmer_time_ptr();
        if (p_sh && p_sh == g_shimmer_ptr) *p_sh = g_shimmer_cur;
        g_shimmer_dirty = 0;
    }
    if (g_cloud_dirty) {
        uint8_t *cld = fps_get_cloud_backdrop(scene);
        if (cld && cld == g_cloud_ptr) {
            *(float *)(cld + 0x30u) = g_cloud_yaw_cur;
            memcpy(cld + 0x38u, g_cloud_mat_cur, 64u);
        }
        g_cloud_dirty = 0;
    }
}

static void fps_fx_restore_cont_live(void)
{
    if (g_fx_cont_dirty) {
        uint32_t k;
        for (k = 0; k < g_fx_cur_count; k++) {
            const fps_fx_cont_t *s = &g_fx_cur_slots[k];
            if (s->interp_ok && s->obj_slot && s->inner && s->live_mat) {
                const uint8_t *obj = (const uint8_t *)s->obj_slot;
                if ((*(const uint8_t *)(obj + 8u) & 1u) != 0 &&
                    *(void * const *)(obj + 20u) == s->inner &&
                    *(const uint32_t *)((const uint8_t *)s->inner + 24u) > s->cont_idx)
                    memcpy(s->live_mat, &g_fx_cur_mats[k * 16u], 64u);
            }
        }
        g_fx_cont_dirty = 0;
    }
}

static void fps_fx_restore_ribbon_live(void)
{
    if (g_ribbon_dirty) {
        uint32_t k;
        for (k = 0; k < g_ribbon_count; k++) {
            const fps_ribbon_slot_t *s = &g_ribbon_slots[k];
            if (s->interp_ok && s->sub && s->hist_ptr &&
                *(const uint32_t *)(s->sub + 48u) != 0 &&
                *(float * const *)(s->sub + 36u) == s->hist_ptr) {
                uint32_t r;
                for (r = 0; r < s->rows; r++) {
                    float *row = s->hist_ptr + r * 24u;
                    row[0]  = s->cur_l0[r][0];
                    row[8]  = s->cur_l0[r][1];
                    row[16] = s->cur_l0[r][2];
                }
            }
        }
        g_ribbon_dirty = 0;
    }
}

static void fps_fx_restore_weather_live(void)
{
    if (g_weather_dirty) {
        uint32_t k;
        for (k = 0; k < g_weather_cur_count; k++) {
            const fps_weather_part_t *s = &g_weather_cur_slots[k];
            if (s->interp_ok && s->live_pos)
                memcpy(s->live_pos, &g_weather_cur_pos[k * 4u], 16u);
        }
        g_weather_dirty = 0;
    }
}

static void fps_fx_restore_sdyn_live(uint8_t *scene)
{
    if (g_sdyn_dirty) {
        if (scene && scene == g_sdyn_scene && g_sdyn_cur_bank >= 0) {
            uint32_t j;
            for (j = 0; j < g_sdyn_job_count; j++) {
                const fps_sdyn_job_t *job = &g_sdyn_jobs[j];
                uint8_t v = job->view;
                const fps_bank_desc_t *ca = (const fps_bank_desc_t *)(
                    scene + SCENE_OFF_ARENAS + (uint32_t)g_sdyn_cur_bank * 24u + (uint32_t)v * 12u);
                uint32_t bytes = (uint32_t)job->vec4_cnt * 16u;
                if (ca->base == g_sdyn_cur_arena_base[v] &&
                    ca->cursor == g_sdyn_cur_arena_cur[v] &&
                    job->cur_off + bytes <= ca->cursor)
                    memcpy(ca->base + job->cur_off, &g_sdyn_cur_snap[job->snap_vec4 * 4u], bytes);
            }
        }
        g_sdyn_dirty = 0;
    }
}

void fps_fx_restore_live(void)
{
    uint8_t *scene = g_va.fps.dat_scene_ptr
        ? *(uint8_t * const *)(uintptr_t)g_va.fps.dat_scene_ptr : NULL;

    fps_fx_restore_env_live(scene);
    fps_fx_restore_cont_live();
    fps_fx_restore_ribbon_live();
    fps_fx_restore_weather_live();
    fps_fx_restore_sdyn_live(scene);
}

void fps_fx_invalidate(int restore_live)
{
    if (restore_live && fps_fx_is_dirty())
        fps_fx_restore_live();
    g_effect_dt = 0.016666668f;
    g_fade30_last_sim_seq = 0xFFFFFFFFu;
    g_fbblur_border_acc = 0.0f;
    g_c29_block_ptr = NULL; g_c29_cur_valid = 0; g_c29_interp_ok = 0; g_c29_dirty = 0;
    g_shimmer_ptr = NULL; g_shimmer_cur_valid = 0; g_shimmer_interp_ok = 0; g_shimmer_dirty = 0;
    g_cloud_ptr = NULL; g_cloud_cur_valid = 0; g_cloud_interp_ok = 0; g_cloud_dirty = 0;
    g_fx_prev_count = 0; g_fx_cur_count = 0; g_fx_cont_dirty = 0;
    g_ribbon_count = 0; g_ribbon_dirty = 0;
    g_weather_prev_count = 0; g_weather_cur_count = 0; g_weather_dirty = 0;
    g_sdyn_prev_count = 0; g_sdyn_cur_count = 0; g_sdyn_job_count = 0; g_sdyn_snap_used = 0;
    g_sdyn_scene = NULL; g_sdyn_cur_bank = -1; g_sdyn_old_bank = -1; g_sdyn_jobs_valid = 0; g_sdyn_dirty = 0;
    g_fps_cfg.fx_conts_last = 0;
    g_fps_cfg.ribbon_active_last = 0;
    g_fps_cfg.weather_parts_last = 0;
    g_fps_cfg.stage_dyn_last = 0;
}

void fps_fx_capture_after_sim(int sim_ticks, int nviews)
{
    uint32_t flags = (uint32_t)g_fps_cfg.interp_flags;
    uint8_t *scene = g_va.fps.dat_scene_ptr
        ? *(uint8_t * const *)(uintptr_t)g_va.fps.dat_scene_ptr : NULL;

    /* 1) Env shader time: c29 wind/water + PTShimmer + cloud backdrop yaw */
    g_c29_interp_ok = 0;
    g_shimmer_interp_ok = 0;
    g_cloud_interp_ok = 0;
    if (flags & FPS_IFLAG_ENV_TIME) {
        uint8_t *blk = fps_get_c29_block(scene);
        if (sm5_is_valid_ptr(blk) && *(const uint8_t *)(blk + CBLOCK_OFF_C29_VAL) != 0) {
            int had_prev = (sim_ticks == 1 && g_c29_cur_valid && g_c29_block_ptr == blk);
            if (had_prev) memcpy(g_c29_prev, g_c29_cur, 16u);
            memcpy(g_c29_cur, blk + CBLOCK_OFF_C29_VEC4, 16u);
            g_c29_block_ptr = blk;
            g_c29_cur_valid = 1;
            if (had_prev && fabsf(g_c29_cur[0] - g_c29_prev[0]) < 10.0f)
                g_c29_interp_ok = 1;
        } else {
            g_c29_cur_valid = 0;
        }

        {
            float *p_sh = fps_get_shimmer_time_ptr();
            if (sm5_is_valid_ptr(p_sh)) {
                int had_prev = (sim_ticks == 1 && g_shimmer_cur_valid && g_shimmer_ptr == p_sh);
                if (had_prev) g_shimmer_prev = g_shimmer_cur;
                g_shimmer_cur = *p_sh;
                g_shimmer_ptr = p_sh;
                g_shimmer_cur_valid = 1;
                if (had_prev && fabsf(g_shimmer_cur - g_shimmer_prev) < 10.0f)
                    g_shimmer_interp_ok = 1;
            } else {
                g_shimmer_cur_valid = 0;
            }
        }

        {
            uint8_t *cld = fps_get_cloud_backdrop(scene);
            if (sm5_is_valid_ptr(cld)) {
                int had_prev = (sim_ticks == 1 && g_cloud_cur_valid && g_cloud_ptr == cld);
                if (had_prev) g_cloud_yaw_prev = g_cloud_yaw_cur;
                g_cloud_yaw_cur = *(const float *)(cld + 0x30u);
                memcpy(g_cloud_mat_cur, cld + 0x38u, 64u);
                g_cloud_ptr = cld;
                g_cloud_cur_valid = 1;
                if (had_prev && fabsf(g_cloud_yaw_cur - g_cloud_yaw_prev) < 0.5f)
                    g_cloud_interp_ok = 1;
            } else {
                g_cloud_cur_valid = 0;
            }
        }
    }

    /* 2) BattleHeap CEffectContainer matrices */
    {
        uint32_t fx_matched = 0;
        if ((flags & FPS_IFLAG_EFFECTS) && g_fx_prev_slots && g_fx_cur_slots && g_fx_prev_mats && g_fx_cur_mats) {
            fps_fx_cont_t *ts = g_fx_prev_slots; float *tm = g_fx_prev_mats;
            g_fx_prev_slots = g_fx_cur_slots; g_fx_cur_slots = ts;
            g_fx_prev_mats  = g_fx_cur_mats;  g_fx_cur_mats  = tm;
            g_fx_prev_count = g_fx_cur_count;

            g_fx_cur_count = fps_scan_fx_containers(g_fx_cur_slots, g_fx_cur_mats, FPS_MAX_FX_CONTS);
            if (sim_ticks == 1 && g_fx_cur_count > 0 && g_fx_prev_count > 0) {
                uint32_t ci;
                for (ci = 0; ci < g_fx_cur_count; ci++) {
                    fps_fx_cont_t *cs = &g_fx_cur_slots[ci];
                    uint32_t pi = ci;
                    int found = 0;
                    if (pi < g_fx_prev_count && g_fx_prev_slots[pi].live_mat == cs->live_mat &&
                        g_fx_prev_slots[pi].inner == cs->inner) {
                        found = 1;
                    } else {
                        for (pi = 0; pi < g_fx_prev_count; pi++) {
                            if (g_fx_prev_slots[pi].live_mat == cs->live_mat &&
                                g_fx_prev_slots[pi].inner == cs->inner) {
                                found = 1;
                                break;
                            }
                        }
                    }
                    if (found) {
                        const float *cm = &g_fx_cur_mats[ci * 16u];
                        const float *pm = &g_fx_prev_mats[pi * 16u];
                        if (memcmp(cm, pm, 64u) != 0) {
                            float dx = cm[12] - pm[12], dy = cm[13] - pm[13], dz = cm[14] - pm[14];
                            float dot_r0 = cm[0] * pm[0] + cm[1] * pm[1] + cm[2] * pm[2];
                            if ((dx * dx + dy * dy + dz * dz) <= (180.0f * 180.0f) && dot_r0 >= -0.25f) {
                                cs->prev_idx = (uint16_t)pi;
                                cs->interp_ok = 1u;
                                fx_matched++;
                            }
                        }
                    }
                }
            }
        } else {
            g_fx_cur_count = 0;
        }
        g_fps_cfg.fx_conts_last = (int)fx_matched;
    }

    /* 3) 35 CLocusEffect ribbons */
    if (flags & FPS_IFLAG_RIBBONS) fps_scan_ribbons();
    else                           g_ribbon_count = 0;

    /* 4) CWeatherEffectManager particles */
    {
        uint32_t w_matched = 0;
        if ((flags & FPS_IFLAG_WEATHER) && g_weather_prev_slots && g_weather_cur_slots &&
            g_weather_prev_pos && g_weather_cur_pos) {
            fps_weather_part_t *ts = g_weather_prev_slots; float *tp = g_weather_prev_pos;
            g_weather_prev_slots = g_weather_cur_slots; g_weather_cur_slots = ts;
            g_weather_prev_pos   = g_weather_cur_pos;   g_weather_cur_pos   = tp;
            g_weather_prev_count = g_weather_cur_count;

            g_weather_cur_count = fps_scan_weather_particles(nviews, g_weather_cur_slots,
                                                             g_weather_cur_pos, FPS_MAX_WEATHER_PARTS);
            if (sim_ticks == 1 && g_weather_cur_count > 0 && g_weather_prev_count > 0) {
                uint32_t ci;
                for (ci = 0; ci < g_weather_cur_count; ci++) {
                    fps_weather_part_t *cs = &g_weather_cur_slots[ci];
                    uint32_t pi = ci;
                    int found = 0;
                    if (pi < g_weather_prev_count && g_weather_prev_slots[pi].live_pos == cs->live_pos) {
                        found = 1;
                    } else {
                        uint32_t lo = (ci > 8u) ? (ci - 8u) : 0u;
                        uint32_t hi = (ci + 9u < g_weather_prev_count) ? (ci + 9u) : g_weather_prev_count;
                        for (pi = lo; pi < hi; pi++) {
                            if (g_weather_prev_slots[pi].live_pos == cs->live_pos) { found = 1; break; }
                        }
                    }
                    if (found && cs->age > g_weather_prev_slots[pi].age) {
                        const float *cp = &g_weather_cur_pos[ci * 4u];
                        const float *pp = &g_weather_prev_pos[pi * 4u];
                        float dx = cp[0] - pp[0], dy = cp[1] - pp[1], dz = cp[2] - pp[2];
                        if ((dx * dx + dy * dy + dz * dz) <= (150.0f * 150.0f)) {
                            cs->prev_idx = (uint16_t)pi;
                            cs->interp_ok = 1u;
                            w_matched++;
                        }
                    }
                }
            }
        } else {
            g_weather_cur_count = 0;
        }
        g_fps_cfg.weather_parts_last = (int)w_matched;
    }

    /* 5) p_scene dynamic stage objects */
    g_sdyn_jobs_valid = 0;
    g_sdyn_job_count  = 0;
    g_sdyn_snap_used  = 0;
    if ((flags & FPS_IFLAG_STAGE_DYN) && sm5_is_valid_ptr(scene) &&
        g_sdyn_prev_entries && g_sdyn_cur_entries && g_sdyn_prev_hash && g_sdyn_jobs && g_sdyn_cur_snap) {
        int new_b = *(const int32_t *)(scene + SCENE_OFF_BANK);
        if (new_b == 0 || new_b == 1) {
            int prev_b = new_b ^ 1, v;
            {
                fps_sdyn_entry_t *te = g_sdyn_prev_entries;
                g_sdyn_prev_entries = g_sdyn_cur_entries;
                g_sdyn_cur_entries  = te;
                g_sdyn_prev_count   = g_sdyn_cur_count;
                g_sdyn_old_bank     = g_sdyn_cur_bank;
                for (v = 0; v < 2; v++) {
                    g_sdyn_prev_arena_base[v] = g_sdyn_cur_arena_base[v];
                    g_sdyn_prev_arena_cur[v]  = g_sdyn_cur_arena_cur[v];
                }
            }
            g_sdyn_scene    = scene;
            g_sdyn_cur_bank = new_b;
            for (v = 0; v < 2; v++) {
                const fps_bank_desc_t *ca = (const fps_bank_desc_t *)(
                    scene + SCENE_OFF_ARENAS + (uint32_t)new_b * 24u + (uint32_t)v * 12u);
                g_sdyn_cur_arena_base[v] = ca->base;
                g_sdyn_cur_arena_cur[v]  = ca->cursor;
            }
            g_sdyn_cur_count = fps_scan_scene_dyn_entries(scene, new_b, nviews,
                                                          g_sdyn_cur_entries, FPS_MAX_SDYN_SCAN);
            if (sim_ticks == 1 && g_sdyn_old_bank >= 0 && new_b != g_sdyn_old_bank &&
                g_sdyn_cur_count > 0 && g_sdyn_prev_count > 0) {
                const fps_bank_desc_t *pa0 = (const fps_bank_desc_t *)(scene + SCENE_OFF_ARENAS + (uint32_t)prev_b * 24u);
                const fps_bank_desc_t *pa1 = (const fps_bank_desc_t *)(scene + SCENE_OFF_ARENAS + (uint32_t)prev_b * 24u + 12u);
                if (pa0->base == g_sdyn_prev_arena_base[0] && pa0->cursor == g_sdyn_prev_arena_cur[0] &&
                    (nviews == 1 || (pa1->base == g_sdyn_prev_arena_base[1] && pa1->cursor == g_sdyn_prev_arena_cur[1]))) {
                    uint32_t i;
                    int order_exact = (g_sdyn_cur_count == g_sdyn_prev_count);
                    if (order_exact) {
                        for (i = 0; i < g_sdyn_cur_count; i++) {
                            if (g_sdyn_cur_entries[i].p_mt != g_sdyn_prev_entries[i].p_mt ||
                                g_sdyn_cur_entries[i].p_md != g_sdyn_prev_entries[i].p_md) {
                                order_exact = 0;
                                break;
                            }
                        }
                    }
                    if (!order_exact) {
                        memset(g_sdyn_prev_hash, 0xFF, FPS_SDYN_HASH_SIZE * sizeof(int32_t));
                        for (i = 0; i < g_sdyn_prev_count; i++) {
                            uint32_t h = fps_hash_sdyn(g_sdyn_prev_entries[i].p_md, g_sdyn_prev_entries[i].p_mt);
                            while (g_sdyn_prev_hash[h] != -1)
                                h = (h + 1u) & FPS_SDYN_HASH_MASK;
                            g_sdyn_prev_hash[h] = (int32_t)i;
                        }
                    }
                    for (i = 0; i < g_sdyn_cur_count && g_sdyn_job_count < FPS_MAX_SDYN_JOBS; i++) {
                        const fps_sdyn_entry_t *ce = &g_sdyn_cur_entries[i];
                        const fps_sdyn_entry_t *pe = NULL;
                        const float *cm, *pm;
                        uint32_t v4;
                        if (order_exact) {
                            pe = &g_sdyn_prev_entries[i];
                        } else if (i < g_sdyn_prev_count &&
                                   g_sdyn_prev_entries[i].p_mt == ce->p_mt &&
                                   g_sdyn_prev_entries[i].p_md == ce->p_md &&
                                   g_sdyn_prev_entries[i].view == ce->view) {
                            pe = &g_sdyn_prev_entries[i];
                        } else {
                            uint32_t h = fps_hash_sdyn(ce->p_md, ce->p_mt);
                            while (g_sdyn_prev_hash[h] != -1) {
                                int32_t idx = g_sdyn_prev_hash[h];
                                if (g_sdyn_prev_entries[idx].p_mt == ce->p_mt &&
                                    g_sdyn_prev_entries[idx].p_md == ce->p_md &&
                                    g_sdyn_prev_entries[idx].view == ce->view) {
                                    pe = &g_sdyn_prev_entries[idx];
                                    break;
                                }
                                h = (h + 1u) & FPS_SDYN_HASH_MASK;
                            }
                        }
                        if (!pe || pe->bytes != ce->bytes) continue;
                        cm = (const float *)(g_sdyn_cur_arena_base[ce->view] + ce->off);
                        pm = (const float *)(g_sdyn_prev_arena_base[ce->view] + pe->off);
                        if (memcmp(cm, pm, ce->bytes) == 0) continue;
                        {
                            float dx = cm[3] - pm[3], dy = cm[7] - pm[7], dz = cm[11] - pm[11];
                            float dot_r0 = cm[0] * pm[0] + cm[1] * pm[1] + cm[2] * pm[2];
                            if ((dx * dx + dy * dy + dz * dz) > (180.0f * 180.0f) || dot_r0 < -0.25f)
                                continue;
                        }
                        v4 = (uint32_t)ce->bytes >> 4;
                        if (g_sdyn_snap_used + v4 > FPS_MAX_SDYN_SNAP_VEC4) break;
                        memcpy(&g_sdyn_cur_snap[g_sdyn_snap_used * 4u], cm, ce->bytes);
                        {
                            fps_sdyn_job_t *job = &g_sdyn_jobs[g_sdyn_job_count++];
                            job->cur_off   = ce->off;
                            job->prev_off  = pe->off;
                            job->snap_vec4 = g_sdyn_snap_used;
                            job->vec4_cnt  = (uint16_t)v4;
                            job->view      = ce->view;
                            job->pad       = 0;
                            g_sdyn_snap_used += v4;
                        }
                    }
                    g_sdyn_jobs_valid = (g_sdyn_job_count > 0) ? 1 : 0;
                }
            }
        }
    }
    g_fps_cfg.stage_dyn_last = (int)g_sdyn_job_count;
}

int fps_fx_apply_before_draw(float alpha, uint32_t flags)
{
    int did_any = 0;
    uint8_t *scene = g_va.fps.dat_scene_ptr
        ? *(uint8_t * const *)(uintptr_t)g_va.fps.dat_scene_ptr : NULL;

    /* 1) Env shader time */
    if (flags & FPS_IFLAG_ENV_TIME) {
        if (g_c29_interp_ok) {
            uint8_t *blk = fps_get_c29_block(scene);
            if (blk && blk == g_c29_block_ptr) {
                float out_v[4];
                float lim = g_c29_cur[2];
                out_v[2] = lim;
                out_v[3] = g_c29_cur[3];
                if (g_c29_cur[1] > g_c29_prev[1] && lim > 1e-4f) {
                    float un = g_c29_prev[0] + ((g_c29_cur[0] + lim) - g_c29_prev[0]) * alpha;
                    if (un >= lim) { out_v[0] = un - lim; out_v[1] = g_c29_cur[1]; }
                    else           { out_v[0] = un;       out_v[1] = g_c29_prev[1]; }
                } else {
                    out_v[0] = g_c29_prev[0] + (g_c29_cur[0] - g_c29_prev[0]) * alpha;
                    out_v[1] = g_c29_cur[1];
                }
                memcpy(blk + CBLOCK_OFF_C29_VEC4, out_v, 16u);
                *(uint8_t *)(blk + CBLOCK_OFF_C29_VAL) = 1u;
                *(uint32_t *)(blk + CBLOCK_OFF_DIRTY0) |= (1u << 29);
                g_c29_dirty = 1;
                did_any = 1;
            }
        }
        if (g_shimmer_interp_ok) {
            float *p_sh = fps_get_shimmer_time_ptr();
            if (p_sh && p_sh == g_shimmer_ptr) {
                *p_sh = g_shimmer_prev + (g_shimmer_cur - g_shimmer_prev) * alpha;
                g_shimmer_dirty = 1;
                did_any = 1;
            }
        }
        if (g_cloud_interp_ok) {
            uint8_t *cld = fps_get_cloud_backdrop(scene);
            if (cld && cld == g_cloud_ptr) {
                float iyaw = fps_lerp_angle(g_cloud_yaw_prev, g_cloud_yaw_cur, alpha);
                float cy = cosf(iyaw), sy = sinf(iyaw);
                float *mat = (float *)(cld + 0x38u);
                *(float *)(cld + 0x30u) = iyaw;
                mat[0] = cy; mat[2] = -sy; mat[8] = sy; mat[10] = cy;
                g_cloud_dirty = 1;
                did_any = 1;
            }
        }
    } else if (g_c29_dirty || g_shimmer_dirty || g_cloud_dirty) {
        fps_fx_restore_env_live(scene);
    }

    /* 2) BattleHeap CEffectContainer matrices */
    if ((flags & FPS_IFLAG_EFFECTS) && g_fx_cur_count > 0) {
        uint32_t k;
        for (k = 0; k < g_fx_cur_count; k++) {
            const fps_fx_cont_t *s = &g_fx_cur_slots[k];
            const uint8_t *obj;
            if (!s->interp_ok || !s->obj_slot || !s->inner || !s->live_mat) continue;
            obj = (const uint8_t *)s->obj_slot;
            if ((*(const uint8_t *)(obj + 8u) & 1u) == 0 ||
                *(void * const *)(obj + 20u) != s->inner ||
                *(const uint32_t *)((const uint8_t *)s->inner + 24u) <= s->cont_idx)
                continue;
            fps_lerp_vec4_sse2(s->live_mat,
                               &g_fx_prev_mats[(uint32_t)s->prev_idx * 16u],
                               &g_fx_cur_mats[k * 16u], 4u, alpha);
            g_fx_cont_dirty = 1;
            did_any = 1;
        }
    } else if (g_fx_cont_dirty) {
        fps_fx_restore_cont_live();
    }

    /* 3) 35 CLocusEffect ribbons */
    if (flags & FPS_IFLAG_RIBBONS) {
        typedef char (__stdcall *pfn_rib_xform_t)(void *p_sub);
        uint32_t k, active_ribs = 0;
        for (k = 0; k < g_ribbon_count; k++) {
            const fps_ribbon_slot_t *s = &g_ribbon_slots[k];
            if (!s->sub || !s->hist_ptr) continue;
            if (*(const uint32_t *)(s->sub + 48u) == 0 ||
                *(float * const *)(s->sub + 36u) != s->hist_ptr)
                continue;
            if (s->interp_ok) {
                uint32_t r;
                for (r = 0; r < s->rows; r++) {
                    float *row = s->hist_ptr + r * 24u;
                    row[0]  = s->prev_l1[r][0] + (s->cur_l0[r][0] - s->prev_l1[r][0]) * alpha;
                    row[8]  = s->prev_l1[r][1] + (s->cur_l0[r][1] - s->prev_l1[r][1]) * alpha;
                    row[16] = s->prev_l1[r][2] + (s->cur_l0[r][2] - s->prev_l1[r][2]) * alpha;
                }
                if (g_va.fps.fn_ribbon_transform)
                    ((pfn_rib_xform_t)(uintptr_t)g_va.fps.fn_ribbon_transform)(s->sub);
                g_ribbon_dirty = 1;
            }
            fps_call_update_bezier(s->sub);
            active_ribs++;
            did_any = 1;
        }
        g_fps_cfg.ribbon_active_last = (int)active_ribs;
    } else {
        if (g_ribbon_dirty) fps_fx_restore_ribbon_live();
        g_fps_cfg.ribbon_active_last = 0;
    }

    /* 4) CWeatherEffectManager particles */
    if ((flags & FPS_IFLAG_WEATHER) && g_weather_cur_count > 0) {
        uint32_t k;
        __m128 va = _mm_set1_ps(alpha);
        for (k = 0; k < g_weather_cur_count; k++) {
            const fps_weather_part_t *s = &g_weather_cur_slots[k];
            if (!s->interp_ok || !s->live_pos) continue;
            {
                __m128 p0 = _mm_loadu_ps(&g_weather_prev_pos[(uint32_t)s->prev_idx * 4u]);
                __m128 c0 = _mm_loadu_ps(&g_weather_cur_pos[k * 4u]);
                _mm_storeu_ps(s->live_pos, _mm_add_ps(p0, _mm_mul_ps(_mm_sub_ps(c0, p0), va)));
            }
            g_weather_dirty = 1;
            did_any = 1;
        }
    } else if (g_weather_dirty) {
        fps_fx_restore_weather_live();
    }

    /* 5) p_scene dynamic stage objects + CCustomParticleManager */
    if (flags & FPS_IFLAG_STAGE_DYN) {
        if (g_sdyn_jobs_valid && g_sdyn_cur_bank >= 0 && scene && scene == g_sdyn_scene) {
            int prev_b = g_sdyn_cur_bank ^ 1;
            uint32_t j;
            for (j = 0; j < g_sdyn_job_count; j++) {
                const fps_sdyn_job_t *job = &g_sdyn_jobs[j];
                uint8_t v = job->view;
                const fps_bank_desc_t *ca = (const fps_bank_desc_t *)(
                    scene + SCENE_OFF_ARENAS + (uint32_t)g_sdyn_cur_bank * 24u + (uint32_t)v * 12u);
                const fps_bank_desc_t *pa = (const fps_bank_desc_t *)(
                    scene + SCENE_OFF_ARENAS + (uint32_t)prev_b * 24u + (uint32_t)v * 12u);
                uint32_t bytes = (uint32_t)job->vec4_cnt * 16u;
                if (ca->base == g_sdyn_cur_arena_base[v] && ca->cursor == g_sdyn_cur_arena_cur[v] &&
                    pa->base == g_sdyn_prev_arena_base[v] && pa->cursor == g_sdyn_prev_arena_cur[v] &&
                    job->cur_off + bytes <= ca->cursor && job->prev_off + bytes <= pa->cursor) {
                    fps_lerp_vec4_sse2((float *)(ca->base + job->cur_off),
                                       (const float *)(pa->base + job->prev_off),
                                       &g_sdyn_cur_snap[job->snap_vec4 * 4u],
                                       job->vec4_cnt, alpha);
                    g_sdyn_dirty = 1;
                    did_any = 1;
                }
            }
        }
        if (g_va.fps.dat_battle_heap_ptr && g_va.fps.fn_custompt_build) {
            uint8_t *bh = *(uint8_t * const *)(uintptr_t)g_va.fps.dat_battle_heap_ptr;
            if (sm5_is_valid_ptr(bh)) {
                uint8_t *ent = bh + 0x75F0u;
                if (*(const uint8_t *)(ent + 164u + 40u) != 0 ||
                    *(const uint8_t *)(ent + 164u + 44u + 40u) != 0) {
                    typedef char (__stdcall *pfn_cpt_t)(void *, int);
                    int v, nviews = (g_fps_state.cam_num_views > 0) ? g_fps_state.cam_num_views : fps_get_num_views();
                    for (v = 0; v < nviews && v < 2; v++)
                        ((pfn_cpt_t)(uintptr_t)g_va.fps.fn_custompt_build)(ent, v);
                    did_any = 1;
                }
            }
        }
    } else if (g_sdyn_dirty) {
        fps_fx_restore_sdyn_live(scene);
    }

    return did_any;
}

void fps_fx_dispatch_async_for_draw(void)
{
    typedef void (__stdcall *pfn_fx_upd_t)(void *);
    typedef char (__stdcall *pfn_fx_bld_t)(void *, int);
    uint8_t *bh;
    float dt_sec;
    int v, nviews;

    if (!fps_fx_defer_active()) {
        g_effect_dt = 0.016666668f;
        return;
    }
    if (g_va.fixes.dat_video_rebuilt_flag &&
        *(const volatile uint8_t *)(uintptr_t)g_va.fixes.dat_video_rebuilt_flag != 0)
        return;
    if (!g_va.fps.dat_battle_heap_ptr || !g_va.fps.fn_fx_slot_update || !g_va.fps.fn_fx_build_dl)
        return;

    bh = *(uint8_t * const *)(uintptr_t)g_va.fps.dat_battle_heap_ptr;
    if (!sm5_is_valid_ptr(bh)) return;

    dt_sec = (g_fps_state.last_dt_use_qpc > 0)
        ? (float)((double)g_fps_state.last_dt_use_qpc * g_fps_state.inv_qpc_freq)
        : 0.016666668f;
    if (dt_sec < 0.0005f) dt_sec = 0.0005f;
    if (dt_sec > 0.05f)   dt_sec = 0.05f;
    g_effect_dt = dt_sec;

    *(uint32_t *)bh |= 0x10u;
    ((pfn_fx_upd_t)(uintptr_t)g_va.fps.fn_fx_slot_update)(bh);
    *(uint32_t *)bh &= ~0x10u;

    nviews = (g_fps_state.cam_num_views > 0) ? g_fps_state.cam_num_views : fps_get_num_views();
    for (v = 0; v < nviews && v < 2; v++)
        ((pfn_fx_bld_t)(uintptr_t)g_va.fps.fn_fx_build_dl)(bh, v);
}

/* ---- Install / Shutdown ---- */

int fps_fx_install(void)
{
    int hooks_ok = 0;

    g_fx_prev_slots      = (fps_fx_cont_t *)calloc(FPS_MAX_FX_CONTS, sizeof(fps_fx_cont_t));
    g_fx_cur_slots       = (fps_fx_cont_t *)calloc(FPS_MAX_FX_CONTS, sizeof(fps_fx_cont_t));
    g_fx_prev_mats       = (float *)malloc(FPS_MAX_FX_CONTS * 16u * sizeof(float));
    g_fx_cur_mats        = (float *)malloc(FPS_MAX_FX_CONTS * 16u * sizeof(float));
    g_weather_prev_slots = (fps_weather_part_t *)calloc(FPS_MAX_WEATHER_PARTS, sizeof(fps_weather_part_t));
    g_weather_cur_slots  = (fps_weather_part_t *)calloc(FPS_MAX_WEATHER_PARTS, sizeof(fps_weather_part_t));
    g_weather_prev_pos   = (float *)malloc(FPS_MAX_WEATHER_PARTS * 4u * sizeof(float));
    g_weather_cur_pos    = (float *)malloc(FPS_MAX_WEATHER_PARTS * 4u * sizeof(float));
    g_sdyn_prev_entries  = (fps_sdyn_entry_t *)calloc(FPS_MAX_SDYN_SCAN, sizeof(fps_sdyn_entry_t));
    g_sdyn_cur_entries   = (fps_sdyn_entry_t *)calloc(FPS_MAX_SDYN_SCAN, sizeof(fps_sdyn_entry_t));
    g_sdyn_prev_hash     = (int32_t *)malloc(FPS_SDYN_HASH_SIZE * sizeof(int32_t));
    g_sdyn_jobs          = (fps_sdyn_job_t *)calloc(FPS_MAX_SDYN_JOBS, sizeof(fps_sdyn_job_t));
    g_sdyn_cur_snap      = (float *)malloc(FPS_MAX_SDYN_SNAP_VEC4 * 4u * sizeof(float));

    g_va_fn_fx_render_dl  = (uint32_t)g_va.fps.fn_fx_render_dl;
    g_va_fn_ribbon_bezier = (uint32_t)g_va.fps.fn_ribbon_bezier;

    if (g_va.fps.va_fade_timer30_call && g_va.fps.fn_fade_timer30 &&
        sm5_hook_patch_rel_call(g_va.fps.va_fade_timer30_call,
                                (void *)fps_on_fade_timer30,
                                g_va.fps.fn_fade_timer30, NULL,
                                "fps.fade_timer30"))
        hooks_ok++;
    if (g_va.fps.va_fbblur_comp_call && g_va.fps.fn_fbblur_comp &&
        sm5_hook_patch_rel_call(g_va.fps.va_fbblur_comp_call,
                                (void *)fps_on_fbblur_composite,
                                g_va.fps.fn_fbblur_comp, NULL,
                                "fps.fbblur_comp"))
        hooks_ok++;
    if (g_va.fps.va_fx_slot_update_call && g_va.fps.fn_fx_slot_update &&
        sm5_hook_patch_rel_call(g_va.fps.va_fx_slot_update_call,
                                (void *)fps_hook_fx_slot_update,
                                g_va.fps.fn_fx_slot_update, NULL,
                                "fps.fx_slot_update"))
        hooks_ok++;
    if (g_va.fps.va_fx_dt_disp32 && g_va.fps.dat_inv60_float) {
        uint32_t exp_va = (uint32_t)g_va.fps.dat_inv60_float;
        uint32_t new_va = (uint32_t)(uintptr_t)&g_effect_dt;
        if (sm5_hook_patch_masked(g_va.fps.va_fx_dt_disp32,
                                  (const uint8_t *)&exp_va, NULL,
                                  (const uint8_t *)&new_va, 4u,
                                  "fps.fx_dt_disp32"))
            hooks_ok++;
    }
    if (g_va.fps.va_fx_build_1p_call && g_va.fps.fn_fx_build_dl &&
        sm5_hook_patch_rel_call(g_va.fps.va_fx_build_1p_call,
                                (void *)fps_hook_fx_build_dl,
                                g_va.fps.fn_fx_build_dl, NULL,
                                "fps.fx_build_1p"))
        hooks_ok++;
    if (g_va.fps.va_fx_build_2p_call && g_va.fps.fn_fx_build_dl &&
        sm5_hook_patch_rel_call(g_va.fps.va_fx_build_2p_call,
                                (void *)fps_hook_fx_build_dl,
                                g_va.fps.fn_fx_build_dl, NULL,
                                "fps.fx_build_2p"))
        hooks_ok++;
    if (g_va.fps.va_fx_render_dl_call && g_va.fps.fn_fx_render_dl &&
        sm5_hook_patch_rel_call(g_va.fps.va_fx_render_dl_call,
                                (void *)fps_stub_fx_render_dl,
                                g_va.fps.fn_fx_render_dl, NULL,
                                "fps.fx_render_dl"))
        hooks_ok++;
    if (g_va.fps.va_ribbon_1p_call && g_va.fps.fn_ribbon_update35 &&
        sm5_hook_patch_rel_call(g_va.fps.va_ribbon_1p_call,
                                (void *)fps_hook_ribbon_update35,
                                g_va.fps.fn_ribbon_update35, NULL,
                                "fps.ribbon_1p"))
        hooks_ok++;
    if (g_va.fps.va_ribbon_2p_call && g_va.fps.fn_ribbon_update35 &&
        sm5_hook_patch_rel_call(g_va.fps.va_ribbon_2p_call,
                                (void *)fps_hook_ribbon_update35,
                                g_va.fps.fn_ribbon_update35, NULL,
                                "fps.ribbon_2p"))
        hooks_ok++;
    if (g_va.fps.va_custompt_1p_call && g_va.fps.fn_custompt_build &&
        sm5_hook_patch_rel_call(g_va.fps.va_custompt_1p_call,
                                (void *)fps_hook_custompt_build,
                                g_va.fps.fn_custompt_build, NULL,
                                "fps.custompt_1p"))
        hooks_ok++;
    if (g_va.fps.va_custompt_2p_call && g_va.fps.fn_custompt_build &&
        sm5_hook_patch_rel_call(g_va.fps.va_custompt_2p_call,
                                (void *)fps_hook_custompt_build,
                                g_va.fps.fn_custompt_build, NULL,
                                "fps.custompt_2p"))
        hooks_ok++;

    SM5_LOGI("fps", "FX/Env/Ribbon/Weather/StageDyn module armed (%d hooks)", hooks_ok);
    return 1;
}

void fps_fx_shutdown(int process_terminating)
{
    /* Never restore live game pointers during process termination: the game
     * has already freed its effect/weather/stage heaps before DLL_PROCESS_DETACH. */
    fps_fx_invalidate(process_terminating ? 0 : 1);
    if (process_terminating) return;
    free(g_fx_prev_slots);      g_fx_prev_slots      = NULL;
    free(g_fx_cur_slots);       g_fx_cur_slots       = NULL;
    free(g_fx_prev_mats);       g_fx_prev_mats       = NULL;
    free(g_fx_cur_mats);        g_fx_cur_mats        = NULL;
    free(g_weather_prev_slots); g_weather_prev_slots = NULL;
    free(g_weather_cur_slots);  g_weather_cur_slots  = NULL;
    free(g_weather_prev_pos);   g_weather_prev_pos   = NULL;
    free(g_weather_cur_pos);    g_weather_cur_pos    = NULL;
    free(g_sdyn_prev_entries);  g_sdyn_prev_entries  = NULL;
    free(g_sdyn_cur_entries);   g_sdyn_cur_entries   = NULL;
    free(g_sdyn_prev_hash);     g_sdyn_prev_hash     = NULL;
    free(g_sdyn_jobs);          g_sdyn_jobs          = NULL;
    free(g_sdyn_cur_snap);      g_sdyn_cur_snap      = NULL;
}
