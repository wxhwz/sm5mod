/* ============================================================================
 * atmo_fog.c - Atmospheric Scattering & Fog Control (Sky/World Separation)
 *
 * Verified Engine Architecture (IDA SM5_clean_fix7.exe):
 *   - World VS shaders compute Rayleigh+Mie scattering from `fog` (slot 1)
 *     and `Scat[0..3]` (mgr+0x20C0).
 *   - `CSkyPlane::Draw` (vtable[1]) renders the sky dome purely from
 *     `Scat[0..3]` + `g_vSkyPos` without reading `fog`.
 *   - Wrapping `CSkyPlane::Draw` with a dirty-flag flip (`mgr+0x81 = 1`)
 *     cleanly separates world `Scat[0..3]` from sky-dome `Scat[0..3]`.
 *   - Hooks 4 rel32 call sites + 1 vtable slot (0 trampolines, <3 us/frame).
 * ============================================================================ */
#include "atmo_fog.h"
#include "stage_profile.h"
#include "sm5_va.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"

#include <math.h>
#include <string.h>

/* CShaderStateManager field offsets (verified in IDA) */
#define FOG_MGR_OFF_DIRTY         0x81u     /* uint8_t b_color_const_dirty */
#define FOG_MGR_OFF_COLOR_CONST   0x8Cu     /* RSG_KsgColorConst (64 B)    */
#define FOG_MGR_OFF_SCAT          0x20C0u   /* float Scat[4][4] (64 B)     */

#define FOG_MIN_SPAN              100.0f
#define FOG_MAX_SPAN              1.0e9f
#define FOG_GATE_TICK_MAX         32u

/* Exact 64-byte RSG_KsgColorConst layout */
typedef struct {
    float   cfog[4];      /* +0x00: mode 1..3 fog color; cfog[3] -> Scat[2].w */
    int32_t n_fog_en;     /* +0x10: 0=off, 1=linear, 2=exp, 3=exp2, 4=scat    */
    float   f_fog_start;  /* +0x14: fog start distance                        */
    float   f_fog_end;    /* +0x18: fog end distance                          */
    float   f_amb_scale;  /* +0x1C: ambient inscatter scale                   */
    float   a_beta_r[3];  /* +0x20: Rayleigh beta RGB                         */
    float   f_sun_energy; /* +0x2C: sun energy                                */
    float   a_beta_m[3];  /* +0x30: Mie beta RGB                              */
    float   f_phase_g;    /* +0x3C: Mie phase g                               */
} fog_color_const_t;

_Static_assert(sizeof(fog_color_const_t) == 64, "RSG_KsgColorConst must be 64B");

/* Master configuration (bound to sm5_param for INI / Overlay / CE) */
typedef struct {
    int   enable;
    int   mode;             /* 0=vanilla passthrough, 1=custom, 2=world fog OFF */
    int   affect_sky;       /* 0=sky independent, 1=sky inherits world Scat     */
    int   clarity_preset;   /* 1=clarity fog suite, 0=classic                   */
    float dist_scale;
    float density;
    float near_clear_dist;
    float start_override;
    float end_override;
    float start_offset;
    int   sync_lndb;
    int   sync_mode13;
    float brightness;
    float sun_scale;
    float amb_scale;
    float rayleigh_scale;
    float mie_scale;
    float mie_cap;
    float mie_peak_max;
    float floor_scale;
    float phase_g_override;
    float tint_r;
    float tint_g;
    float tint_b;
    float color_weight;
    float color_r;
    float color_g;
    float color_b;
    float sky_bright;
    float sky_density;
} fog_cfg_t;

static fog_cfg_t g_fog_cfg = {
    .enable           = 1,
    .mode             = 1,
    .affect_sky       = 0,
    .clarity_preset   = 0,
    .dist_scale       = 1.80f,
    .density          = 1.00f,
    .near_clear_dist  = 3500.0f,
    .start_override   = -1.0f,
    .end_override     = -1.0f,
    .start_offset     = 0.0f,
    .sync_lndb        = 1,
    .sync_mode13      = 1,
    .brightness       = 1.00f,
    .sun_scale        = 1.00f,
    .amb_scale        = 1.00f,
    .rayleigh_scale   = 1.00f,
    .mie_scale        = 0.40f,
    .mie_cap          = 0.55f,
    .mie_peak_max     = 0.35f,
    .floor_scale      = 0.58f,
    .phase_g_override = -2.0f,
    .tint_r           = 1.00f,
    .tint_g           = 1.00f,
    .tint_b           = 1.00f,
    .color_weight     = 0.00f,
    .color_r          = 0.55f,
    .color_g          = 0.65f,
    .color_b          = 0.80f,
    .sky_bright       = 1.00f,
    .sky_density      = 1.00f,
};

/* Effective (per-stage resolved) config used on hot paths */
static fog_cfg_t g_fog_eff;

/* Live read-only telemetry */
static struct {
    int32_t stock_fog_en;
    float   stock_start;
    float   stock_end;
    float   eff_start;
    float   eff_end;
    float   stock_beta_r[3];
    float   stock_beta_m[3];
    float   eff_scat2[3];
    float   clarity_f;
    float   mie_peak_raw;
    int32_t stage_gated;
} g_fog_stat;

/* Runtime state */
static int      g_fog_active           = 0;
static int      g_fog_in_sky           = 0;
static float    g_fog_last_ray_comp[3] = { 1.0f, 1.0f, 1.0f };
static int      g_fog_gate_stage       = -2;
static uint32_t g_fog_gate_sp_gen      = 0u;
static uint32_t g_fog_gate_tick        = FOG_GATE_TICK_MAX;

/* Original engine functions (MSVC __thiscall) */
typedef int  (__attribute__((thiscall)) *fog_vf8_apply_fn)(void *mgr, const fog_color_const_t *cc);
typedef int  (__attribute__((thiscall)) *fog_compute_scat_fn)(void *mgr);
typedef char (__attribute__((thiscall)) *fog_skyplane_draw_fn)(void *sky, void *scene);

static fog_vf8_apply_fn     g_orig_vf8_apply     = NULL;
static fog_compute_scat_fn  g_orig_compute_scat  = NULL;
static fog_skyplane_draw_fn g_orig_skyplane_draw = NULL;

/* ---- NaN-safe helpers ---- */
static inline float fog_clampf(float x, float lo, float hi)
{
    if (!(x >= lo)) return lo;
    if (x > hi)     return hi;
    return x;
}

static inline float fog_finite_or(float x, float dflt)
{
    return isfinite(x) ? x : dflt;
}

static inline float fog_max3f(float a, float b, float c)
{
    float m = (a > b) ? a : b;
    return (c > m) ? c : m;
}

static float fog_calc_mie_peak(const float scat[16])
{
    float g     = -0.5f * fog_finite_or(scat[3], 0.0f);
    float om_g  = fog_clampf(1.0f - g, 0.04f, 2.0f);
    float m_max = fog_max3f(fog_finite_or(scat[4], 0.0f),
                            fog_finite_or(scat[5], 0.0f),
                            fog_finite_or(scat[6], 0.0f));
    if (m_max <= 0.0f)
        return 0.0f;
    return m_max / (om_g * om_g * om_g);
}

/* ---- Parameter live-change callback & lock-free snapshot generation ---- */
static volatile LONG g_fog_cfg_gen = 0;

static void fog_on_param_change(const sm5_param_t *p)
{
    (void)p;
    InterlockedIncrement(&g_fog_cfg_gen);
    g_fog_gate_stage = -2;
    g_fog_gate_tick  = FOG_GATE_TICK_MAX;
    if (g_fog_active && g_va.fixes.dat_shmgr_ptr) {
        char *mgr = *(char *const *)(uintptr_t)g_va.fixes.dat_shmgr_ptr;
        if (sm5_is_valid_ptr(mgr))
            *(uint8_t *)(mgr + FOG_MGR_OFF_DIRTY) = 1u;
    }
}

void gfx_fog_invalidate_stage_cache(void)
{
    fog_on_param_change(NULL);
}

/* ---- Per-stage fog gate (sunny vs. non-sunny routing via stage_profile) ---- */
static void fog_stage_gate(void)
{
    const gfx_stage_rec_t *r;
    int sid, master_mode;
    uint32_t sp_gen;
    LONG g0, g1;
    fog_cfg_t snap;

    if (!g_fog_active)
        return;

    sid    = gfx_stage_prof_id();
    sp_gen = gfx_stage_prof_gen();
    if (sid == g_fog_gate_stage && sp_gen == g_fog_gate_sp_gen && g_fog_gate_tick < FOG_GATE_TICK_MAX) {
        g_fog_gate_tick++;
        return;
    }
    if (sp_gen != g_fog_gate_sp_gen && g_va.fixes.dat_shmgr_ptr) {
        char *mgr = *(char *const *)(uintptr_t)g_va.fixes.dat_shmgr_ptr;
        if (sm5_is_valid_ptr(mgr))
            *(uint8_t *)(mgr + FOG_MGR_OFF_DIRTY) = 1u;
    }
    g_fog_gate_tick   = 0u;
    g_fog_gate_stage  = sid;
    g_fog_gate_sp_gen = sp_gen;

    /* Snapshot g_fog_cfg consistently against concurrent UI param updates */
    do {
        g0 = InterlockedCompareExchange(&g_fog_cfg_gen, 0, 0);
        snap = g_fog_cfg;
        g1 = InterlockedCompareExchange(&g_fog_cfg_gen, 0, 0);
    } while (g0 != g1);

    master_mode = snap.mode;
    if (master_mode < 0 || master_mode > 2)
        master_mode = 1;

    g_fog_eff = snap;

    r = gfx_stage_prof_cur();
    if (gfx_stage_prof_is_active() && (!r || r->fog_mode == 0)) {
        g_fog_eff.mode         = 0; /* non-sunny: vanilla passthrough */
        g_fog_stat.stage_gated = 1;
        return;
    }

    g_fog_stat.stage_gated = 0;
    g_fog_eff.mode         = master_mode;
    if (r && r->clarity_preset >= 0)
        g_fog_eff.clarity_preset = r->clarity_preset;
}

/* ---- Live clarity_f in [0, 1] at d_ref = 12000u ---- */
static void fog_recompute_clarity_f(void)
{
    int mode = g_fog_eff.mode;
    int fen  = g_fog_stat.stock_fog_en;
    float cf = 0.0f;

    if (!g_fog_active || mode == 0 || fen == 0) {
        g_fog_stat.clarity_f = 0.0f;
        return;
    }
    if (mode == 2 || !(g_fog_eff.density > 1.0e-5f)) {
        g_fog_stat.clarity_f = 1.0f;
        return;
    }

    {
        const float d_ref = 12000.0f;
        float s0    = fog_finite_or(g_fog_stat.stock_start, 0.0f);
        float e0    = fog_finite_or(g_fog_stat.stock_end, 40000.0f);
        float se    = fog_finite_or(g_fog_stat.eff_start, s0);
        float ee    = fog_finite_or(g_fog_stat.eff_end, e0);
        float span0 = e0 - s0;
        float spane = ee - se;

        if (span0 >= FOG_MIN_SPAN && spane >= FOG_MIN_SPAN) {
            float dn0 = fog_clampf((d_ref - s0) / span0, 0.0f, 1.0f);
            float dne = fog_clampf((d_ref - se) / spane, 0.0f, 1.0f);

            if (fen == 4) {
                float s2_stock = -(
                    (g_fog_stat.stock_beta_r[0] + g_fog_stat.stock_beta_m[0]) +
                    (g_fog_stat.stock_beta_r[1] + g_fog_stat.stock_beta_m[1]) +
                    (g_fog_stat.stock_beta_r[2] + g_fog_stat.stock_beta_m[2])) * (1.0f / 3.0f);
                float s2_eff = (g_fog_stat.eff_scat2[0] +
                                g_fog_stat.eff_scat2[1] +
                                g_fog_stat.eff_scat2[2]) * (1.0f / 3.0f);
                if (s2_stock < -1.0e-4f && isfinite(s2_eff)) {
                    float t_stock = expf(dn0 * s2_stock);
                    float t_eff   = (s2_eff < 0.0f) ? expf(dne * s2_eff) : 1.0f;
                    float denom   = 1.0f - t_stock;
                    if (denom < 0.08f) denom = 0.08f;
                    cf = fog_clampf((t_eff - t_stock) / denom, 0.0f, 1.0f);
                }
            } else if (fen == 1) {
                float t_stock = 1.0f - dn0;
                float t_eff   = 1.0f - dne;
                float denom   = 1.0f - t_stock;
                if (denom < 0.08f) denom = 0.08f;
                cf = fog_clampf((t_eff - t_stock) / denom, 0.0f, 1.0f);
            }
        }
    }

    g_fog_stat.clarity_f = cf;
}

/* ---- Core Fog Range/Mode Transform (shared by Vf8ApplyImpl & LNDB) ---- */
static void fog_transform_range_and_cfog(int *io_fog_en,
                                         float *io_start,
                                         float *io_end,
                                         float io_cfog[4],
                                         int record_stats)
{
    int mode = g_fog_eff.mode;
    int fen  = *io_fog_en;
    float s0 = fog_finite_or(*io_start, 0.0f);
    float e0 = fog_finite_or(*io_end, 45000.0f);
    float eff_s, eff_e, base_span, eff_span;
    float dist_scale, density;

    if (record_stats) {
        g_fog_stat.stock_fog_en = fen;
        g_fog_stat.stock_start  = s0;
        g_fog_stat.stock_end    = e0;
    }

    if (mode == 0 || fen == 0) {
        if (record_stats) {
            g_fog_stat.eff_start = s0;
            g_fog_stat.eff_end   = e0;
            fog_recompute_clarity_f();
        }
        return;
    }

    if (fen != 4 && !g_fog_eff.sync_mode13) {
        if (record_stats) {
            g_fog_stat.eff_start = s0;
            g_fog_stat.eff_end   = e0;
            fog_recompute_clarity_f();
        }
        return;
    }

    /* Mode 2 = Master World Fog OFF */
    density = fog_clampf(g_fog_eff.density, 0.0f, 100.0f);
    if (mode == 2 || density <= 1.0e-5f) {
        *io_fog_en = 0;
        if (record_stats) {
            g_fog_stat.eff_start = s0;
            g_fog_stat.eff_end   = FOG_MAX_SPAN;
            fog_recompute_clarity_f();
        }
        return;
    }

    /* Effective start distance */
    if (isfinite(g_fog_eff.start_override) && g_fog_eff.start_override >= 0.0f) {
        eff_s = fog_clampf(g_fog_eff.start_override, 0.0f, 1.0e7f);
    } else {
        float off = fog_clampf(g_fog_eff.start_offset, -1.0e6f, 1.0e7f);
        eff_s = s0 + off;
        if (eff_s < 0.0f) eff_s = 0.0f;
        if (g_fog_eff.clarity_preset) {
            float ncd = fog_clampf(g_fog_eff.near_clear_dist, 0.0f, 1.0e7f);
            if (eff_s < ncd) eff_s = ncd;
        }
    }

    /* Base span before density */
    dist_scale = fog_clampf(g_fog_eff.dist_scale, 0.01f, 1000.0f);
    if (isfinite(g_fog_eff.end_override) && g_fog_eff.end_override > 0.0f) {
        base_span = g_fog_eff.end_override - eff_s;
    } else {
        float stock_span = e0 - s0;
        if (stock_span < FOG_MIN_SPAN) stock_span = FOG_MIN_SPAN;
        base_span = stock_span * dist_scale;
    }
    if (base_span < FOG_MIN_SPAN) base_span = FOG_MIN_SPAN;

    eff_span = fog_clampf(base_span / density, FOG_MIN_SPAN, FOG_MAX_SPAN);
    eff_e    = eff_s + eff_span;

    *io_start = eff_s;
    *io_end   = eff_e;
    if (record_stats) {
        g_fog_stat.eff_start = eff_s;
        g_fog_stat.eff_end   = eff_e;
        fog_recompute_clarity_f();
    }

    /* For mode 1..3 (linear/exp/exp2), apply brightness/tint/custom color to cfog.rgb */
    if (fen >= 1 && fen <= 3 && io_cfog) {
        float br     = fog_clampf(g_fog_eff.brightness, 0.0f, 10.0f);
        float tr     = fog_clampf(g_fog_eff.tint_r, 0.0f, 10.0f);
        float tg     = fog_clampf(g_fog_eff.tint_g, 0.0f, 10.0f);
        float tb     = fog_clampf(g_fog_eff.tint_b, 0.0f, 10.0f);
        float cw     = fog_clampf(g_fog_eff.color_weight, 0.0f, 1.0f);
        float cr     = fog_clampf(g_fog_eff.color_r, 0.0f, 10.0f);
        float cg     = fog_clampf(g_fog_eff.color_g, 0.0f, 10.0f);
        float cb     = fog_clampf(g_fog_eff.color_b, 0.0f, 10.0f);
        float inv_cw = 1.0f - cw;

        io_cfog[0] = (io_cfog[0] * inv_cw + cr * cw) * br * tr;
        io_cfog[1] = (io_cfog[1] * inv_cw + cg * cw) * br * tg;
        io_cfog[2] = (io_cfog[2] * inv_cw + cb * cw) * br * tb;
    }
}

/* ---- Core Scattering Input Adjust ---- */
static void fog_adjust_scat_inputs_impl(float *io_amb_scale,
                                        float io_beta_r[3],
                                        float *io_esun,
                                        float io_beta_m[3],
                                        float *io_g,
                                        int record_stats)
{
    float rs, ms, ss, as, g_ov;
    int ch;

    g_fog_last_ray_comp[0] = 1.0f;
    g_fog_last_ray_comp[1] = 1.0f;
    g_fog_last_ray_comp[2] = 1.0f;

    if (record_stats) {
        g_fog_stat.stock_beta_r[0] = io_beta_r[0];
        g_fog_stat.stock_beta_r[1] = io_beta_r[1];
        g_fog_stat.stock_beta_r[2] = io_beta_r[2];
        g_fog_stat.stock_beta_m[0] = io_beta_m[0];
        g_fog_stat.stock_beta_m[1] = io_beta_m[1];
        g_fog_stat.stock_beta_m[2] = io_beta_m[2];
    }

    if (g_fog_eff.mode != 1)
        return;

    rs = fog_clampf(g_fog_eff.rayleigh_scale, 0.0f, 20.0f);
    ms = fog_clampf(g_fog_eff.mie_scale, 0.0f, 20.0f);
    ss = fog_clampf(g_fog_eff.sun_scale, 0.0f, 20.0f);
    as = fog_clampf(g_fog_eff.amb_scale, 0.0f, 20.0f);

    if (g_fog_eff.clarity_preset) {
        float mcap  = fog_clampf(g_fog_eff.mie_cap, 0.01f, 99.0f);
        int use_cap = (mcap < 90.0f) ? 1 : 0;

        for (ch = 0; ch < 3; ch++) {
            float br_eff = io_beta_r[ch] * rs;
            float bm0    = io_beta_m[ch];
            float bm_lin = bm0 * ms;
            float bm_eff = (use_cap && bm_lin > 0.0f)
                         ? (bm_lin / (1.0f + bm_lin / mcap))
                         : bm_lin;

            io_beta_r[ch] = br_eff;
            io_beta_m[ch] = bm_eff;

            /* Preserve authentic Rayleigh amplitude when Mie is reduced/compressed */
            if (bm_eff < bm0) {
                float den_stock = br_eff + bm0;
                float den_eff   = br_eff + bm_eff;
                if (den_stock > 1.0e-5f && den_eff > 1.0e-5f)
                    g_fog_last_ray_comp[ch] = fog_clampf(den_eff / den_stock, 0.08f, 1.0f);
            }
        }
    } else {
        for (ch = 0; ch < 3; ch++) {
            io_beta_r[ch] *= rs;
            io_beta_m[ch] *= ms;
        }
    }

    *io_esun      *= ss;
    *io_amb_scale *= as;

    g_ov = g_fog_eff.phase_g_override;
    if (isfinite(g_ov) && g_ov >= -0.99f)
        *io_g = fog_clampf(g_ov, -0.95f, 0.98f);
}

/* ---- Core Post-Scat Transform ---- */
static void fog_post_scat_world(float scat[16], int record_stats)
{
    if (g_fog_eff.mode == 1) {
        float peak_raw = fog_calc_mie_peak(scat);
        if (record_stats)
            g_fog_stat.mie_peak_raw = peak_raw;

        if (g_fog_eff.clarity_preset) {
            float mpeak = fog_clampf(g_fog_eff.mie_peak_max, 0.01f, 99.0f);
            float fl    = fog_clampf(g_fog_eff.floor_scale, 0.0f, 4.0f);

            /* 1) Rayleigh decoupling amplitude preservation */
            scat[0] *= g_fog_last_ray_comp[0];
            scat[1] *= g_fog_last_ray_comp[1];
            scat[2] *= g_fog_last_ray_comp[2];

            /* 2) Hue-preserving forward-scatter Mie peak soft clamp */
            if (mpeak < 90.0f && peak_raw > mpeak && peak_raw > 1.0e-5f) {
                float k = mpeak / peak_raw;
                scat[4] *= k;
                scat[5] *= k;
                scat[6] *= k;
            }

            /* 3) World-only Scat[3] haze floor scaling */
            scat[12] *= fl;
            scat[13] *= fl;
            scat[14] *= fl;
        }

        {
            float br     = fog_clampf(g_fog_eff.brightness, 0.0f, 10.0f);
            float tr     = fog_clampf(g_fog_eff.tint_r, 0.0f, 10.0f);
            float tg     = fog_clampf(g_fog_eff.tint_g, 0.0f, 10.0f);
            float tb     = fog_clampf(g_fog_eff.tint_b, 0.0f, 10.0f);
            float cw     = fog_clampf(g_fog_eff.color_weight, 0.0f, 1.0f);
            float cr     = fog_clampf(g_fog_eff.color_r, 0.0f, 10.0f);
            float cg     = fog_clampf(g_fog_eff.color_g, 0.0f, 10.0f);
            float cb     = fog_clampf(g_fog_eff.color_b, 0.0f, 10.0f);
            float inv_cw = 1.0f - cw;
            float mr     = br * tr;
            float mg     = br * tg;
            float mb     = br * tb;

            scat[0]  *= inv_cw * mr;
            scat[1]  *= inv_cw * mg;
            scat[2]  *= inv_cw * mb;

            scat[4]  *= inv_cw * mr;
            scat[5]  *= inv_cw * mg;
            scat[6]  *= inv_cw * mb;

            scat[12]  = (scat[12] * inv_cw + cr * cw) * mr;
            scat[13]  = (scat[13] * inv_cw + cg * cw) * mg;
            scat[14]  = (scat[14] * inv_cw + cb * cw) * mb;
        }
    }

    if (record_stats) {
        g_fog_stat.eff_scat2[0] = scat[8];
        g_fog_stat.eff_scat2[1] = scat[9];
        g_fog_stat.eff_scat2[2] = scat[10];
        fog_recompute_clarity_f();
    }
}

/* ---- Independent Sky Dome Post-Scat Transform (affect_sky == 0) ---- */
static void fog_post_scat_sky_only(float scat[16])
{
    float sb = fog_clampf(g_fog_eff.sky_bright, 0.0f, 10.0f);
    float sd = fog_clampf(g_fog_eff.sky_density, 0.01f, 20.0f);

    if (sb != 1.0f) {
        scat[0]  *= sb; scat[1]  *= sb; scat[2]  *= sb;
        scat[4]  *= sb; scat[5]  *= sb; scat[6]  *= sb;
        scat[12] *= sb; scat[13] *= sb; scat[14] *= sb;
    }
    if (sd != 1.0f) {
        scat[8]  *= sd;
        scat[9]  *= sd;
        scat[10] *= sd;
    }
}

/* ---- Hook 1..3: KsgCShader_vf8_ApplyImpl (thiscall) ---- */
static int __attribute__((thiscall, noinline, force_align_arg_pointer))
fog_hook_vf8_apply(void *p_state_mgr, const fog_color_const_t *p_color_const)
{
    fog_color_const_t tmp;

    fog_stage_gate();

    if (!p_color_const)
        return g_orig_vf8_apply(p_state_mgr, p_color_const);

    if (g_fog_eff.mode == 0) {
        g_fog_stat.stock_fog_en = p_color_const->n_fog_en;
        g_fog_stat.stock_start  = p_color_const->f_fog_start;
        g_fog_stat.stock_end    = p_color_const->f_fog_end;
        g_fog_stat.eff_start    = p_color_const->f_fog_start;
        g_fog_stat.eff_end      = p_color_const->f_fog_end;
        g_fog_stat.clarity_f    = 0.0f;
        return g_orig_vf8_apply(p_state_mgr, p_color_const);
    }

    /* Only transform +0x00..+0x1B so mgr->a_color_const preserves authentic
     * stage optics (+0x1C..+0x3F) for independent SkyPlane rendering. */
    memcpy(&tmp, p_color_const, sizeof(tmp));
    fog_transform_range_and_cfog(&tmp.n_fog_en, &tmp.f_fog_start,
                                 &tmp.f_fog_end, tmp.cfog, 1);

    return g_orig_vf8_apply(p_state_mgr, &tmp);
}

/* ---- Hook 4: KsgCShaderStateManager_ComputeScattering (thiscall) ---- */
static int __attribute__((thiscall, noinline, force_align_arg_pointer))
fog_hook_compute_scat(void *p_state_mgr)
{
    fog_color_const_t *cc;
    float *scat;
    int ret;

    fog_stage_gate();

    if (!p_state_mgr)
        return g_orig_compute_scat(p_state_mgr);

    cc   = (fog_color_const_t *)((char *)p_state_mgr + FOG_MGR_OFF_COLOR_CONST);
    scat = (float *)((char *)p_state_mgr + FOG_MGR_OFF_SCAT);

    if (g_fog_eff.mode == 0) {
        ret = g_orig_compute_scat(p_state_mgr);
        g_fog_stat.stock_beta_r[0] = cc->a_beta_r[0];
        g_fog_stat.stock_beta_r[1] = cc->a_beta_r[1];
        g_fog_stat.stock_beta_r[2] = cc->a_beta_r[2];
        g_fog_stat.stock_beta_m[0] = cc->a_beta_m[0];
        g_fog_stat.stock_beta_m[1] = cc->a_beta_m[1];
        g_fog_stat.stock_beta_m[2] = cc->a_beta_m[2];
        g_fog_stat.eff_scat2[0]    = scat[8];
        g_fog_stat.eff_scat2[1]    = scat[9];
        g_fog_stat.eff_scat2[2]    = scat[10];
        g_fog_stat.clarity_f       = 0.0f;
        g_fog_stat.mie_peak_raw    = fog_calc_mie_peak(scat);
        return ret;
    }

    if (g_fog_in_sky && !g_fog_eff.affect_sky) {
        ret = g_orig_compute_scat(p_state_mgr);
        if (g_fog_eff.mode == 1)
            fog_post_scat_sky_only(scat);
        return ret;
    }

    {
        uint8_t saved_optics[36];
        memcpy(saved_optics, &cc->f_amb_scale, 36);

        fog_adjust_scat_inputs_impl(&cc->f_amb_scale, cc->a_beta_r,
                                    &cc->f_sun_energy, cc->a_beta_m,
                                    &cc->f_phase_g, !g_fog_in_sky);

        ret = g_orig_compute_scat(p_state_mgr);

        /* Always restore vanilla optics into mgr->a_color_const */
        memcpy(&cc->f_amb_scale, saved_optics, 36);

        fog_post_scat_world(scat, !g_fog_in_sky);
    }

    return ret;
}

/* ---- Hook 5: CSkyPlane::Draw (vtable[1], thiscall) ---- */
static char __attribute__((thiscall, noinline, force_align_arg_pointer))
fog_hook_skyplane_draw(void *p_sky_plane, void *p_scene)
{
    char *mgr;
    char ret;
    int need_sep;

    fog_stage_gate();

    if (g_fog_eff.mode == 0)
        return g_orig_skyplane_draw(p_sky_plane, p_scene);

    mgr = g_va.fixes.dat_shmgr_ptr
        ? *(char *const *)(uintptr_t)g_va.fixes.dat_shmgr_ptr
        : NULL;

    need_sep = sm5_is_valid_ptr(mgr) &&
               (!g_fog_eff.affect_sky || g_fog_eff.mode == 2 ||
                !(g_fog_eff.density > 1.0e-5f));

    g_fog_in_sky = 1;
    if (need_sep)
        *(uint8_t *)(mgr + FOG_MGR_OFF_DIRTY) = 1u;

    ret = g_orig_skyplane_draw(p_sky_plane, p_scene);

    g_fog_in_sky = 0;
    if (need_sep)
        *(uint8_t *)(mgr + FOG_MGR_OFF_DIRTY) = 1u;

    return ret;
}

/* ---- Public query & LNDB sync helpers ---- */
int gfx_fog_is_active(void)
{
    return g_fog_active;
}

float gfx_fog_get_clarity_factor(void)
{
    fog_stage_gate();
    if (!g_fog_active || g_fog_eff.mode == 0)
        return 0.0f;
    if (g_fog_eff.mode == 2 || !(g_fog_eff.density > 1.0e-5f))
        return 1.0f;
    return fog_clampf(g_fog_stat.clarity_f, 0.0f, 1.0f);
}

void gfx_fog_sync_lndb_range(int *io_fog_en, float *io_start,
                             float *io_end, float io_cfog[4])
{
    fog_stage_gate();
    if (!g_fog_active || !g_fog_eff.sync_lndb || g_fog_eff.mode == 0)
        return;
    fog_transform_range_and_cfog(io_fog_en, io_start, io_end, io_cfog, 0);
}

void gfx_fog_sync_lndb_scat_inputs(float *io_amb_scale, float io_beta_r[3],
                                   float *io_esun, float io_beta_m[3],
                                   float *io_g)
{
    fog_stage_gate();
    if (!g_fog_active || !g_fog_eff.sync_lndb || g_fog_eff.mode != 1)
        return;
    fog_adjust_scat_inputs_impl(io_amb_scale, io_beta_r,
                                io_esun, io_beta_m, io_g, 0);
}

void gfx_fog_sync_lndb_scat_post(float io_scat[16])
{
    fog_stage_gate();
    if (!g_fog_active || !g_fog_eff.sync_lndb || g_fog_eff.mode != 1)
        return;
    fog_post_scat_world(io_scat, 0);
}

/* ---- Parameters ---- */
static const char *const k_fog_mode_names[] = { "Vanilla", "Custom", "Off" };

static const sm5_param_t k_fog_params[] = {
    { "Fog", "Enable", "SM5GFX_FOG_MOD",
      "Enable Custom Fog", "Master atmospheric fog & clarity hook",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE,
      &g_fog_cfg.enable, 0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Fog", "Mode", "SM5GFX_FOG_MODE",
      "Fog Mode", "0=Vanilla passthrough, 1=Custom scattering, 2=World fog off",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_NONE,
      &g_fog_cfg.mode, 0, 1, 0, 2, 1, NULL, k_fog_mode_names, 3,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "AffectSky", "SM5GFX_FOG_SKY",
      "Affect Sky Dome", "0=Keep sky dome independent, 1=Inherit world scattering",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE,
      &g_fog_cfg.affect_sky, 0, 0, 0, 1, 1, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "ClarityPreset", "SM5GFX_FOG_CLARITY",
      "Clarity Fog Suite", "Enable near-clear zone, Mie soft-cap and haze floor scaling",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE,
      &g_fog_cfg.clarity_preset, 0, 0, 0, 1, 1, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "DistScale", "SM5GFX_FOG_DIST",
      "Fog Distance Scale", "Multiplier on stage fog span (>1 farther)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE,
      &g_fog_cfg.dist_scale, 0, 1.80, 0.01, 1000.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "Density", "SM5GFX_FOG_DENSITY",
      "Fog Density", "Extinction density multiplier (0=off, 1=stock)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE,
      &g_fog_cfg.density, 0, 1.00, 0.0, 100.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "NearClearDist", "SM5GFX_FOG_NEAR_CLEAR",
      "Near Clear Distance", "Minimum fog start floor when ClarityPreset is enabled",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE,
      &g_fog_cfg.near_clear_dist, 0, 3500.0, 0.0, 10000000.0, 100.0, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "StartOverride", "SM5GFX_FOG_START",
      "Fog Start Override", "<0 uses stage stock + offset; >=0 sets absolute fog start",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.start_override, 0, -1.0, -1.0, 10000000.0, 100.0, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "EndOverride", "SM5GFX_FOG_END",
      "Fog End Override", "<=0 uses stage span * DistScale; >0 sets absolute fog end",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.end_override, 0, -1.0, -1.0, 10000000.0, 500.0, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "StartOffset", "SM5GFX_FOG_START_OFFSET",
      "Fog Start Offset", "Additive offset to stock fog start when StartOverride < 0",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.start_offset, 0, 0.0, -1000000.0, 10000000.0, 100.0, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "SyncLndb", "SM5GFX_FOG_SYNC_LNDB",
      "Sync Terrain Shadow Fog", "Synchronize terrain shadow overlay fog with world fog",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.sync_lndb, 0, 1, 0, 1, 1, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "SyncMode13", "SM5GFX_FOG_SYNC_MODE13",
      "Sync Linear/Exp Fog", "Also transform non-scattering fog modes 1..3",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.sync_mode13, 0, 1, 0, 1, 1, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "Brightness", "SM5GFX_FOG_BRIGHT",
      "Fog Brightness", "Master inscatter brightness multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE,
      &g_fog_cfg.brightness, 0, 1.00, 0.0, 10.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "SunScale", "SM5GFX_FOG_SUN",
      "Sun Scatter Scale", "Sun scatter energy multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.sun_scale, 0, 1.00, 0.0, 20.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "AmbScale", "SM5GFX_FOG_AMB",
      "Ambient Haze Scale", "Ambient sky haze multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.amb_scale, 0, 1.00, 0.0, 20.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "RayleighScale", "SM5GFX_FOG_RAYLEIGH",
      "Rayleigh Scale", "Rayleigh beta_r multiplier (blue atmospheric scatter)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.rayleigh_scale, 0, 1.00, 0.0, 20.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "MieScale", "SM5GFX_FOG_MIE",
      "Mie Haze Scale", "Mie beta_m multiplier (white/grey haze)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE,
      &g_fog_cfg.mie_scale, 0, 0.40, 0.0, 20.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "MieCap", "SM5GFX_FOG_MIE_CAP",
      "Mie Soft Cap", "Hyperbolic soft-cap on effective Mie beta (>=90 disables)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.mie_cap, 0, 0.55, 0.01, 99.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "MiePeakMax", "SM5GFX_FOG_MIE_PEAK",
      "Mie Forward Peak Max", "Max toward-sun Mie forward scatter peak (>=90 disables)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.mie_peak_max, 0, 0.35, 0.01, 99.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "FloorScale", "SM5GFX_FOG_FLOOR",
      "Haze Floor Scale", "World-only Scat[3] haze floor multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.floor_scale, 0, 0.58, 0.0, 4.0, 0.02, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "PhaseGOverride", "SM5GFX_FOG_PHASE_G",
      "Mie Phase G Override", "<-1 uses stage stock; -0.95..+0.98 overrides Mie g",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.phase_g_override, 0, -2.0, -2.0, 0.98, 0.02, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "TintR", "SM5GFX_FOG_TINT_R",
      "Fog Tint R", "Inscatter red tint multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.tint_r, 0, 1.00, 0.0, 10.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "TintG", "SM5GFX_FOG_TINT_G",
      "Fog Tint G", "Inscatter green tint multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.tint_g, 0, 1.00, 0.0, 10.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "TintB", "SM5GFX_FOG_TINT_B",
      "Fog Tint B", "Inscatter blue tint multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.tint_b, 0, 1.00, 0.0, 10.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "ColorWeight", "SM5GFX_FOG_COLOR_WEIGHT",
      "Custom Color Weight", "0=physical scatter, 1=pure custom solid fog color",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.color_weight, 0, 0.00, 0.0, 1.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "ColorR", "SM5GFX_FOG_COLOR_R",
      "Custom Fog Color R", "Custom fog color red channel",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.color_r, 0, 0.55, 0.0, 10.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "ColorG", "SM5GFX_FOG_COLOR_G",
      "Custom Fog Color G", "Custom fog color green channel",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.color_g, 0, 0.65, 0.0, 10.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "ColorB", "SM5GFX_FOG_COLOR_B",
      "Custom Fog Color B", "Custom fog color blue channel",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.color_b, 0, 0.80, 0.0, 10.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "SkyBright", "SM5GFX_FOG_SKY_BRIGHT",
      "Sky Dome Brightness", "Independent sky brightness when AffectSky=0",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.sky_bright, 0, 1.00, 0.0, 10.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
    { "Fog", "SkyDensity", "SM5GFX_FOG_SKY_DENSITY",
      "Sky Dome Density", "Independent sky extinction when AffectSky=0",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &g_fog_cfg.sky_density, 0, 1.00, 0.01, 20.0, 0.05, NULL, NULL, 0,
      "Fog.Enable", NULL, fog_on_param_change },
};

void gfx_fog_register_params(void)
{
    sm5_param_register_list(k_fog_params, SM5_ARRAY_LEN(k_fog_params));
}

int gfx_fog_install(void)
{
    uint32_t mark;
    uint8_t exp_vft[4], pat_vft[4];
    uint32_t orig_sky_va, hook_sky_va;

    if (!g_fog_cfg.enable) {
        SM5_LOGI("fog", "disabled");
        return 0;
    }

    if (!g_va.gfx.fn_vf8_apply_impl || !g_va.gfx.fn_compute_scat ||
        !g_va.gfx.fn_skyplane_draw || !g_va.gfx.va_fog_vf8_cloth ||
        !g_va.gfx.va_fog_vf8_apply || !g_va.gfx.va_fog_vf8_params ||
        !g_va.gfx.va_fog_compute_scat || !g_va.gfx.vft_skyplane_draw) {
        SM5_LOGW("fog", "required VAs unavailable; skipped");
        return 0;
    }

    g_orig_vf8_apply     = (fog_vf8_apply_fn)(uintptr_t)g_va.gfx.fn_vf8_apply_impl;
    g_orig_compute_scat  = (fog_compute_scat_fn)(uintptr_t)g_va.gfx.fn_compute_scat;
    g_orig_skyplane_draw = (fog_skyplane_draw_fn)(uintptr_t)g_va.gfx.fn_skyplane_draw;

    orig_sky_va = (uint32_t)g_va.gfx.fn_skyplane_draw;
    hook_sky_va = (uint32_t)(uintptr_t)fog_hook_skyplane_draw;
    memcpy(exp_vft, &orig_sky_va, 4);
    memcpy(pat_vft, &hook_sky_va, 4);

    /* Atomic pre-flight verification of all 5 sites before writing any patch */
    if (!sm5_hook_verify_rel32_target(g_va.gfx.va_fog_vf8_cloth, 0xE8u, g_va.gfx.fn_vf8_apply_impl) ||
        !sm5_hook_verify_rel32_target(g_va.gfx.va_fog_vf8_apply, 0xE8u, g_va.gfx.fn_vf8_apply_impl) ||
        !sm5_hook_verify_rel32_target(g_va.gfx.va_fog_vf8_params, 0xE8u, g_va.gfx.fn_vf8_apply_impl) ||
        !sm5_hook_verify_rel32_target(g_va.gfx.va_fog_compute_scat, 0xE8u, g_va.gfx.fn_compute_scat) ||
        !sm5_hook_verify_masked(g_va.gfx.vft_skyplane_draw, exp_vft, NULL, 4)) {
        SM5_LOGW("fog", "pre-flight site verification failed; skipped cleanly");
        return 0;
    }

    mark = sm5_hook_region_mark();
    if (!sm5_hook_patch_rel_call(g_va.gfx.va_fog_vf8_cloth, (void *)fog_hook_vf8_apply,
                                 g_va.gfx.fn_vf8_apply_impl, NULL, "fog_vf8_cloth") ||
        !sm5_hook_patch_rel_call(g_va.gfx.va_fog_vf8_apply, (void *)fog_hook_vf8_apply,
                                 g_va.gfx.fn_vf8_apply_impl, NULL, "fog_vf8_apply") ||
        !sm5_hook_patch_rel_call(g_va.gfx.va_fog_vf8_params, (void *)fog_hook_vf8_apply,
                                 g_va.gfx.fn_vf8_apply_impl, NULL, "fog_vf8_params") ||
        !sm5_hook_patch_rel_call(g_va.gfx.va_fog_compute_scat, (void *)fog_hook_compute_scat,
                                 g_va.gfx.fn_compute_scat, NULL, "fog_compute_scat") ||
        !sm5_hook_patch_masked(g_va.gfx.vft_skyplane_draw, exp_vft, NULL,
                               pat_vft, 4, "fog_skyplane_vtbl")) {
        sm5_hook_rollback_regions(mark);
        SM5_LOGW("fog", "hook install failed; rolled back");
        return 0;
    }

    g_fog_eff        = g_fog_cfg;
    g_fog_gate_stage = -2;
    g_fog_gate_tick  = FOG_GATE_TICK_MAX;
    g_fog_active     = 1;

    SM5_LOGI("fog", "active (5 hooks; mode=%d clarity=%d sky=%d dist=%.2f mie=%.2f near=%.0f stage_prof=%d)",
             g_fog_cfg.mode, g_fog_cfg.clarity_preset, g_fog_cfg.affect_sky,
             (double)g_fog_cfg.dist_scale, (double)g_fog_cfg.mie_scale,
             (double)g_fog_cfg.near_clear_dist, gfx_stage_prof_is_active());
    return 1;
}

void gfx_fog_shutdown(void)
{
    g_fog_active = 0;
    g_fog_in_sky = 0;
}
