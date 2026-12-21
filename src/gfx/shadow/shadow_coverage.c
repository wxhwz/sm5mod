/* ============================================================================
 * shadow_coverage.c - Shadow Distance, Fade & Cascade Frustum Bounds
 *
 * Capacity ownership (object reference table + shadow point pool) belongs
 * strictly to slot_pools.c; this module queries gfx_slot_pools_get_ref_tables()
 * directly and never duplicates capacity ownership.
 * ============================================================================ */
#include "shadow_coverage.h"
#include "slot_pools.h"
#include "sm5_va.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"

#include <string.h>

#define SHCOV_O_REF_OBJ   0x27520u /* stock ref obj table (stride 0x400/view) */
#define SHCOV_O_REF_CULL  0x27D20u /* stock ref cull byte (stride 0x100/view) */
#define SHCOV_O_REF_CNT   0x27FF4u /* per-view ref count                      */

/* Parameters (matched 1:1 to shipping defaults) */
static int   p_cov_enable     = 1;
static int   p_dist_enable    = 1;
static float p_far_dist       = 150000.0f;
static float p_expand_dist    = 60000.0f;
static float p_fade_start     = 30000.0f;
static float p_fade_end       = 100000.0f;
static int   p_no_fade        = 1;
static float p_ref_dist       = 60000.0f;
static float p_oplw_dist      = 150000.0f;
static float p_clamp_deg      = 1.8f;
static int   p_full_bounds    = 1;
static int   p_accum_onscreen = 1;

/* Patched instruction targets (live-readable by game movss/fld) */
static volatile float  g_eff_far       = 150000.0f;
static volatile float  g_eff_expand    = 60000.0f;
static volatile float  g_eff_fade0     = 1.0f;
static volatile float  g_eff_fade1     = 1.0f;
static volatile float  g_eff_ref_dist  = 60000.0f;
static volatile float  g_eff_oplw_dist = 150000.0f;
static volatile double g_eff_clamp_rad = 0.03141592815518379; /* pi/100 rad */

static int g_cov_active = 0;

typedef int (__attribute__((thiscall)) *shcov_accum_fn)(void *mapper, const float *p_box);

static inline float shcov_absf(float x)
{
    return x < 0.0f ? -x : x;
}

static inline int shcov_finite_ok(float x)
{
    return (x == x) && (x > -1.0e20f) && (x < 1.0e20f);
}

static void shcov_sync_live_targets(const sm5_param_t *p)
{
    double deg;
    (void)p;

    g_eff_far       = p_far_dist;
    g_eff_expand    = p_expand_dist;
    g_eff_fade0     = p_no_fade ? 1.0f : p_fade_start;
    g_eff_fade1     = p_no_fade ? 1.0f : p_fade_end;
    g_eff_ref_dist  = p_ref_dist;
    g_eff_oplw_dist = p_oplw_dist;

    deg = (double)p_clamp_deg;
    if (deg < 1.8)  deg = 1.8;
    if (deg > 45.0) deg = 45.0;
    g_eff_clamp_rad = deg * 3.14159265358979323846 / 180.0;
}

/* ---- L1e: pre-vf4 full clip_box coverage + on-screen A-object accum ---- */
void __attribute__((used, noinline, force_align_arg_pointer))
shcov_l1e_fix_bounds_c(void *mapper_p, uint32_t view_index)
{
    char *m = (char *)mapper_p;
    float dir_dot, dir_min;
    int is_clsp;
    uint32_t i;

    if (!sm5_is_valid_ptr(m))
        return;
    /* Only directional shadow mode (n_accum_type == 1) */
    if (*(const uint32_t *)(m + 0x104u) != 1u)
        return;

    dir_dot = *(const float *)(m + 0x4BCu);
    dir_min = *(const float *)(m + 0x4C0u);
    is_clsp = (shcov_absf(dir_dot) < dir_min) ? 1 : 0;

    /* 1) Accumulate on-screen (a_culled == 0) A-objects without culling them */
    if (p_accum_onscreen && view_index <= 1u) {
        shcov_accum_fn accum_fn = *(shcov_accum_fn *)(m + 0xD8u);
        void *scene = g_va.gfx.dat_scene_ptr
                    ? *(void *const *)(uintptr_t)g_va.gfx.dat_scene_ptr
                    : NULL;

        if (sm5_is_valid_ptr((const void *)(uintptr_t)accum_fn) && sm5_is_valid_ptr(scene)) {
            void **objs = NULL;
            uint8_t *culls = NULL;
            uint32_t max_n = 0u;
            uint32_t n_ref = *(const uint32_t *)((const char *)scene + SHCOV_O_REF_CNT + view_index * 4u);

            if (!gfx_slot_pools_get_ref_tables(view_index, &objs, &culls, &max_n)) {
                objs  = (void **)((char *)scene + SHCOV_O_REF_OBJ  + view_index * 0x400u);
                culls = (uint8_t *)((char *)scene + SHCOV_O_REF_CULL + view_index * 0x100u);
                max_n = 256u;
            }
            if (n_ref > max_n)
                n_ref = max_n;

            for (i = 0u; i < n_ref; i++) {
                void *obj = objs[i];
                float box[12];

                if (!sm5_is_valid_ptr(obj) || culls[i] != 0u)
                    continue;
                if (is_clsp) {
                    void *p_pts    = *(void **)(m + 0x5B4u);
                    uint32_t n_pts = *(const uint32_t *)(m + 0x5B8u);
                    uint32_t cap   = *(const uint32_t *)(m + 0x5BCu);
                    /* Keep >= 24 verts for this box + 8 verts for clip_box corners */
                    if (!sm5_is_valid_ptr(p_pts) || n_pts + 32u > cap)
                        break;
                }
                memcpy(box, (const char *)obj + 0x60u, 32u);
                memset(box + 8, 0, 16u);
                (void)accum_fn(mapper_p, box);
            }
        }
    }

    /* 2) Union clip_box (+0x2F8) into proj_bounds (+0x318) and CLSP points */
    if (p_full_bounds) {
        const float *clip_min = (const float *)(m + 0x2F8u);
        const float *clip_max = (const float *)(m + 0x308u);

        if (shcov_finite_ok(clip_min[0]) && shcov_finite_ok(clip_min[1]) && shcov_finite_ok(clip_min[2]) &&
            shcov_finite_ok(clip_max[0]) && shcov_finite_ok(clip_max[1]) && shcov_finite_ok(clip_max[2]) &&
            clip_min[0] < clip_max[0] && clip_min[1] < clip_max[1] && clip_min[2] <= clip_max[2]) {
            float *proj_min = (float *)(m + 0x318u);
            float *proj_max = (float *)(m + 0x328u);

            if (is_clsp) {
                float *p_pts   = *(float **)(m + 0x5B4u);
                uint32_t n_pts = *(const uint32_t *)(m + 0x5B8u);
                uint32_t cap   = *(const uint32_t *)(m + 0x5BCu);
                const float *corners = (const float *)(m + 0x4C8u);

                if (sm5_is_valid_ptr(p_pts) && n_pts + 8u <= cap) {
                    int corners_ok = 1;
                    for (i = 0u; i < 8u; i++) {
                        const float *c = corners + i * 4u;
                        if (!shcov_finite_ok(c[0]) || !shcov_finite_ok(c[1]) ||
                            !shcov_finite_ok(c[2]) || c[2] <= 0.0f) {
                            corners_ok = 0;
                            break;
                        }
                    }
                    if (corners_ok) {
                        memcpy(p_pts + n_pts * 4u, corners, 8u * 16u);
                        *(uint32_t *)(m + 0x5B8u) = n_pts + 8u;
                    }
                }
            }

            for (i = 0u; i < 3u; i++) {
                if (!shcov_finite_ok(proj_min[i]) || clip_min[i] < proj_min[i])
                    proj_min[i] = clip_min[i];
                if (!shcov_finite_ok(proj_max[i]) || clip_max[i] > proj_max[i])
                    proj_max[i] = clip_max[i];
            }
            proj_min[3] = 1.0f;
            proj_max[3] = 1.0f;
        }
    }
}

extern void shcov_pre_vf4_stub(void);

/* IDA XMM liveness: 0 XMM instructions after call at va_shcov_pre_vf4 (0x4103FF). */
__asm__(
".globl _shcov_pre_vf4_stub\n"
"_shcov_pre_vf4_stub:\n"
"    push edx\n"
"    push ebx\n"
"    call _shcov_l1e_fix_bounds_c\n"
"    add  esp, 8\n"
"    mov  edx, dword ptr [ebx]\n"
"    mov  eax, dword ptr [edx+0x10]\n"
"    mov  ecx, ebx\n"
"    jmp  eax\n"
);

/* ---- Patch helpers ---- */
static int shcov_redir_movss_masked(uintptr_t va, const uint8_t exp[8],
                                    const uint8_t *mask, const void *dst,
                                    const char *tag)
{
    uint8_t pat[8];
    uint32_t a = (uint32_t)(uintptr_t)dst;

    if (!va || !sm5_is_user_ptr(a))
        return 0;
    memcpy(pat, exp, 8);
    pat[3] = (uint8_t)(0x05u | (((exp[3] >> 3) & 7u) << 3));
    memcpy(pat + 4, &a, 4);
    return sm5_hook_patch_masked(va, exp, mask, pat, 8, tag);
}

static int shcov_redir_fld_masked(uintptr_t va, const void *dst, const char *tag)
{
    static const uint8_t exp[6]  = { 0xDD, 0x05, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t mask[6] = { 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
    uint8_t pat[6];
    uint32_t a = (uint32_t)(uintptr_t)dst;

    if (!va || !sm5_is_user_ptr(a))
        return 0;
    pat[0] = 0xDDu;
    pat[1] = 0x05u;
    memcpy(pat + 2, &a, 4);
    return sm5_hook_patch_masked(va, exp, mask, pat, 6, tag);
}

/* ---- Sub-layers ---- */
static int shcov_install_l1(void)
{
    static const uint8_t exp_movss0[8]  = { 0xF3, 0x0F, 0x10, 0x05, 0, 0, 0, 0 };
    static const uint8_t mask_movss0[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0 };
    uint32_t mark;
    int want = 0, ok = 0;

    if (!p_dist_enable)
        return 0;

    if (!g_va.gfx.va_shcov_far || !g_va.gfx.va_shcov_expand ||
        !g_va.gfx.va_shcov_fade_start || !g_va.gfx.va_shcov_fade_end)
        return 0;

    mark = sm5_hook_region_mark();
    if (g_eff_far > 0.0f) {
        want++;
        ok += shcov_redir_movss_masked(g_va.gfx.va_shcov_far, exp_movss0, mask_movss0,
                                       (const void *)&g_eff_far, "shcov_l1_far");
    }
    if (g_eff_expand > 0.0f) {
        want++;
        ok += shcov_redir_movss_masked(g_va.gfx.va_shcov_expand, exp_movss0, mask_movss0,
                                       (const void *)&g_eff_expand, "shcov_l1_expand");
    }
    if (g_eff_fade0 > 0.0f) {
        want++;
        ok += shcov_redir_movss_masked(g_va.gfx.va_shcov_fade_start, exp_movss0, mask_movss0,
                                       (const void *)&g_eff_fade0, "shcov_l1_fade0");
    }
    if (g_eff_fade1 > 0.0f) {
        want++;
        ok += shcov_redir_movss_masked(g_va.gfx.va_shcov_fade_end, exp_movss0, mask_movss0,
                                       (const void *)&g_eff_fade1, "shcov_l1_fade1");
    }
    if (ok != want) {
        sm5_hook_rollback_regions(mark);
        return 0;
    }
    return (want > 0) ? 1 : 0;
}

static int shcov_install_l1b(int ref_ok)
{
    static const uint8_t exp_a[8] = { 0xF3, 0x0F, 0x10, 0x90, 0x10, 0xB5, 0x02, 0x00 };
    static const uint8_t exp_b[8] = { 0xF3, 0x0F, 0x10, 0x98, 0x10, 0xB5, 0x02, 0x00 };
    static const uint8_t exp_c[8] = { 0xF3, 0x0F, 0x10, 0x95, 0x10, 0xB5, 0x02, 0x00 };
    uint32_t mark;

    if (!ref_ok)
        return 0;
    if (!g_va.gfx.va_shcov_ref_dist[0] || !g_va.gfx.va_shcov_ref_dist[1] ||
        !g_va.gfx.va_shcov_ref_dist[2])
        return 0;

    mark = sm5_hook_region_mark();
    if (!shcov_redir_movss_masked(g_va.gfx.va_shcov_ref_dist[0], exp_a, NULL,
                                  (const void *)&g_eff_ref_dist, "shcov_l1b_decide1") ||
        !shcov_redir_movss_masked(g_va.gfx.va_shcov_ref_dist[1], exp_b, NULL,
                                  (const void *)&g_eff_ref_dist, "shcov_l1b_decide2") ||
        !shcov_redir_movss_masked(g_va.gfx.va_shcov_ref_dist[2], exp_c, NULL,
                                  (const void *)&g_eff_ref_dist, "shcov_l1b_buildslotB")) {
        sm5_hook_rollback_regions(mark);
        return 0;
    }
    return 1;
}

static int shcov_install_l1c(int ref_ok)
{
    static const uint8_t exp_a[8] = { 0xF3, 0x0F, 0x10, 0x85, 0x14, 0xB5, 0x02, 0x00 };
    static const uint8_t exp_b[8] = { 0xF3, 0x0F, 0x10, 0x95, 0x14, 0xB5, 0x02, 0x00 };
    uint32_t mark;

    if (!ref_ok)
        return 0;
    if (!g_va.gfx.va_shcov_oplw_dist[0] || !g_va.gfx.va_shcov_oplw_dist[1])
        return 0;

    mark = sm5_hook_region_mark();
    if (!shcov_redir_movss_masked(g_va.gfx.va_shcov_oplw_dist[0], exp_a, NULL,
                                  (const void *)&g_eff_oplw_dist, "shcov_l1c_oplw1") ||
        !shcov_redir_movss_masked(g_va.gfx.va_shcov_oplw_dist[1], exp_b, NULL,
                                  (const void *)&g_eff_oplw_dist, "shcov_l1c_oplw2")) {
        sm5_hook_rollback_regions(mark);
        return 0;
    }
    return 1;
}

static int shcov_install_l1d(void)
{
    uint32_t mark;

    if ((double)p_clamp_deg <= 1.81)
        return 0;
    if (!g_va.gfx.va_shcov_clamp_vf4 || !g_va.gfx.va_shcov_clamp_vf3)
        return 0;

    mark = sm5_hook_region_mark();
    if (!shcov_redir_fld_masked(g_va.gfx.va_shcov_clamp_vf4,
                                (const void *)&g_eff_clamp_rad, "shcov_l1d_vf4") ||
        !shcov_redir_fld_masked(g_va.gfx.va_shcov_clamp_vf3,
                                (const void *)&g_eff_clamp_rad, "shcov_l1d_vf3")) {
        sm5_hook_rollback_regions(mark);
        return 0;
    }
    return 1;
}

static int shcov_install_l1e(void)
{
    static const uint8_t exp[12] = {
        0x8B, 0x5B, 0x14,
        0x8B, 0x13,
        0x8B, 0x42, 0x10,
        0x8B, 0xCB,
        0xFF, 0xD0
    };
    uint8_t pat[12];
    int32_t rel;

    if (!p_full_bounds && !p_accum_onscreen)
        return 0;
    if (!g_va.gfx.va_shcov_pre_vf4)
        return 0;

    pat[0] = 0x8Bu; pat[1] = 0x5Bu; pat[2] = 0x14u;
    pat[3] = 0x8Bu; pat[4] = 0x55u; pat[5] = 0x0Cu;
    pat[6] = 0xE8u;
    rel = (int32_t)((uintptr_t)shcov_pre_vf4_stub - (g_va.gfx.va_shcov_pre_vf4 + 6u + 5u));
    memcpy(pat + 7, &rel, 4);
    pat[11] = 0x90u;

    return sm5_hook_patch_masked(g_va.gfx.va_shcov_pre_vf4, exp, NULL,
                                 pat, 12, "shcov_l1e_pre_vf4");
}

/* ---- Public query ---- */
int gfx_shadow_cov_is_active(void)
{
    return g_cov_active;
}

float gfx_shadow_cov_get_ref_dist(void)
{
    return g_eff_ref_dist;
}

/* ---- Parameters ---- */
static const sm5_param_t k_shcov_params[] = {
    { "Shadow", "CoverageEnable", "SM5GFX_SHADOWCOV",
      "Enable Shadow Coverage", "Master switch for far shadow distance & frustum bounds",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE,
      &p_cov_enable, 0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Shadow", "DistEnable", "SM5GFX_SHADOW_DIST_ON",
      "Shadow Distance Override", "Override shadow far, expand and fade distances",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE,
      &p_dist_enable, 0, 1, 0, 1, 1, NULL, NULL, 0,
      "Shadow.CoverageEnable", NULL, NULL },
    { "Shadow", "FarDist", "SM5GFX_SHADOW_FAR",
      "Shadow Far Distance", "Shadow projection far distance (vanilla 7500)",
      SM5_PARAM_FLOAT, SM5_APPLY_STAGE_RELOAD, SM5_PF_NONE,
      &p_far_dist, 0, 150000.0, 0.0, 500000.0, 5000.0, NULL, NULL, 0,
      "Shadow.CoverageEnable", NULL, shcov_sync_live_targets },
    { "Shadow", "ExpandDist", "SM5GFX_SHADOW_EXPAND",
      "Shadow Expand Distance", "Attachment shadow expand distance (vanilla 5000)",
      SM5_PARAM_FLOAT, SM5_APPLY_STAGE_RELOAD, SM5_PF_ADVANCED,
      &p_expand_dist, 0, 60000.0, 0.0, 300000.0, 5000.0, NULL, NULL, 0,
      "Shadow.CoverageEnable", NULL, shcov_sync_live_targets },
    { "Shadow", "FadeStart", "SM5GFX_SHADOW_FADE_START",
      "Shadow Fade Start", "Distance where receiver shadow fade begins (ignored if NoFade=1)",
      SM5_PARAM_FLOAT, SM5_APPLY_STAGE_RELOAD, SM5_PF_ADVANCED,
      &p_fade_start, 0, 30000.0, 0.0, 300000.0, 2000.0, NULL, NULL, 0,
      "Shadow.CoverageEnable", NULL, shcov_sync_live_targets },
    { "Shadow", "FadeEnd", "SM5GFX_SHADOW_FADE_END",
      "Shadow Fade End", "Distance where receiver shadow fade completes (ignored if NoFade=1)",
      SM5_PARAM_FLOAT, SM5_APPLY_STAGE_RELOAD, SM5_PF_ADVANCED,
      &p_fade_end, 0, 100000.0, 0.0, 500000.0, 5000.0, NULL, NULL, 0,
      "Shadow.CoverageEnable", NULL, shcov_sync_live_targets },
    { "Shadow", "NoFade", "SM5GFX_SHADOW_NOFADE",
      "Disable Shadow Fade", "Eliminate receiver-side shadow distance fade completely",
      SM5_PARAM_BOOL, SM5_APPLY_STAGE_RELOAD, SM5_PF_NONE,
      &p_no_fade, 0, 1, 0, 1, 1, NULL, NULL, 0,
      "Shadow.CoverageEnable", NULL, shcov_sync_live_targets },
    { "Shadow", "RefDist", "SM5GFX_SHADOW_REFDIST",
      "Scene Object Ref Distance", "Distance gate for static shadow casters (requires slot_pools)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE,
      &p_ref_dist, 0, 60000.0, 8000.0, 300000.0, 2000.0, NULL, NULL, 0,
      "Shadow.CoverageEnable", NULL, shcov_sync_live_targets },
    { "Shadow", "OplwDist", "SM5GFX_SHADOW_OPLWDIST",
      "Oplw Shadow Distance", "Distance gate for Oplw pass casters (requires slot_pools)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &p_oplw_dist, 0, 150000.0, 15000.0, 300000.0, 5000.0, NULL, NULL, 0,
      "Shadow.CoverageEnable", NULL, shcov_sync_live_targets },
    { "Shadow", "ClampDeg", "SM5GFX_SHADOW_CLAMP_DEG",
      "Vertical Clamp Degrees", "Shadow projection vertical tan() clamp (vanilla 1.8 deg)",
      SM5_PARAM_FLOAT, SM5_APPLY_RESTART, SM5_PF_ADVANCED,
      &p_clamp_deg, 0, 1.8, 1.8, 45.0, 0.5, NULL, NULL, 0,
      "Shadow.CoverageEnable", NULL, shcov_sync_live_targets },
    { "Shadow", "FullBounds", "SM5GFX_SHADOW_FULLBOUNDS",
      "Full Clip-Box Coverage", "Prevent CLSP/ortho shadow frustum shrinking below clip_box",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE,
      &p_full_bounds, 0, 1, 0, 1, 1, NULL, NULL, 0,
      "Shadow.CoverageEnable", NULL, NULL },
    { "Shadow", "AccumOnScreen", "SM5GFX_SHADOW_ACCUM_ONSCREEN",
      "Accumulate On-Screen Casters", "Include on-screen A-objects in shadow frustum bounds",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &p_accum_onscreen, 0, 1, 0, 1, 1, NULL, NULL, 0,
      "Shadow.CoverageEnable", NULL, NULL },
};

void gfx_shadow_cov_register_params(void)
{
    sm5_param_register_list(k_shcov_params, SM5_ARRAY_LEN(k_shcov_params));
}

int gfx_shadow_cov_install(void)
{
    void **dummy_obj = NULL;
    uint8_t *dummy_cull = NULL;
    uint32_t dummy_cap = 0u;
    int ref_ok, l1, l1b, l1c, l1d, l1e;

    if (!p_cov_enable) {
        SM5_LOGI("shcov", "disabled");
        return 0;
    }

    shcov_sync_live_targets(NULL);
    ref_ok = gfx_slot_pools_get_ref_tables(0u, &dummy_obj, &dummy_cull, &dummy_cap);

    l1b = shcov_install_l1b(ref_ok);
    l1c = shcov_install_l1c(ref_ok);
    l1d = shcov_install_l1d();
    l1  = shcov_install_l1();
    l1e = shcov_install_l1e();

    g_cov_active = (l1 || l1b || l1c || l1d || l1e) ? 1 : 0;
    SM5_LOGI("shcov", "L1=%d L1b=%d L1c=%d L1d=%d L1e=%d (ref_ok=%d far=%.0f ref=%.0f nofade=%d)",
             l1, l1b, l1c, l1d, l1e, ref_ok,
             (double)g_eff_far, (double)g_eff_ref_dist, p_no_fade);
    return g_cov_active;
}

void gfx_shadow_cov_shutdown(void)
{
    g_cov_active = 0;
}
