/* ============================================================================
 * pbr_material.c - Per-Pixel GGX PBR + Hemisphere Sky/Ground Ambient +
 *                  Analytical Specular IBL + Companion BC5 Normal Mapping
 *
 * Architecture:
 *   - Keeps all stock game shader handles (vs_2_0 / ps_2_b) untouched so MSAA
 *     alpha-Z stripping, velocity classification, shadow passes, and backdrop
 *     tree handling stay 100% compatible.
 *   - Lazily compiles and caches companion vs_3_0 / ps_3_0 shader objects
 *     (40 VS + 11 PS from shaders/compiled/p3_pbr_shaders.h) per D3D9 device,
 *     mapping orig_handle -> { pbr_handle, family } in an O(1) pointer hash
 *     table with 1-entry MRU fast path.
 *   - Registers a matched-pair resolver on d3d_hub SetVS/SetPS: binds
 *     (pbr_vs_30, pbr_ps_30) only when BOTH VS and PS belong to the same
 *     enabled PBR family, eliminating vs_2_0+ps_3_0 mismatch hazards.
 *   - Uploads scene lighting & PBR constants (c32..c44, 13 float4 regs) on
 *     view begin and light-set switches (Set 0 <-> Set 1).
 *   - Provides a native lock-free Seqlock companion BC5 normal map registry
 *     for src/hd/hd_tex.c (zero legacy DLL bridge).
 * ============================================================================ */
#include "gfx/render/pbr_material.h"
#include "gfx/render/atmo_fog.h"
#include "gfx/render/postfx_hdr.h"
#include "gfx/shadow/shadow_cascade.h"
#include "gfx/stage_profile.h"
#include "d3d/d3d_hub.h"
#include "d3d/d3d_scene_pipe.h"
#include "addr/sm5_va.h"
#include "addr/sm5_offsets.h"
#include "core/sm5_log.h"
#include "core/sm5_param.h"
#include "compiled/p3_pbr_shaders.h"

#include <d3d9.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Pointer hash table capacity (power of 2; live battle has ~92 VS + ~91 PS) */
#define PBR_MAP_CAP          512u
#define PBR_MAP_MASK         (PBR_MAP_CAP - 1u)

/* Companion BC5 normal map hash table (power of 2; ~600-1500 battle textures) */
#define PBR_NRM_MAP_CAP      4096u
#define PBR_NRM_MAP_MASK     (PBR_NRM_MAP_CAP - 1u)

#define PBR_HW_UNKNOWN       ((void *)(uintptr_t)1u)
#define PBR_DEBUG_COUNT      8

/* ---- Runtime Configuration & Read-Only Telemetry ---- */
typedef struct pbr_cfg_s {
    int32_t  boot_enable;
    int32_t  live_enable;
    int32_t  char_enable;
    int32_t  stage_enable;
    int32_t  foliage_enable;
    int32_t  terrain_enable;
    int32_t  debug_view;
    int32_t  nrm_enable;

    /* Hemisphere sky/ground ambient */
    float    hemi_strength;
    float    hemi_sky_lift;
    float    hemi_gnd_drop;
    float    hemi_gnd_warmth;
    float    hemi_sun_bounce;

    /* GGX microfacet PBR & IBL */
    float    rough_min;
    float    rough_max;
    float    spec_scale;
    float    ibl_spec_scale;
    float    char_metal_max;
    float    stage_metal_max;
    float    metal_diff_keep;
    float    char_rim_scale;
    float    char_diff_wrap;
    float    foliage_wrap;
    float    terrain_spec_scale;
    float    terrain_rough_min;
    float    spec_clamp_sdr;

    /* Companion BC5 normal map controls */
    float    char_nrm_str;
    float    stage_nrm_str;
    float    terrain_nrm_str;
    float    foliage_nrm_str;
    float    nrm_rough_couple;
    float    nrm_fade_dist;
    float    nrm_lod_bias;
    float    nrm_sign_y;
    float    nrm_amb_relief;
    float    nrm_micro_ao;

    /* Light-set sync & stage anti-solar fill */
    int32_t  lightset_sync;
    int32_t  char_l1_spec;
    float    stage_fill_str;
    float    fog_fill_boost;
    float    fog_amb_comp;

    /* Read-only live telemetry */
    uint32_t stat_vs_mapped;
    uint32_t stat_ps_mapped;
    uint32_t stat_vs_compiled;
    uint32_t stat_ps_compiled;
    uint32_t stat_pbr_binds;
    uint32_t stat_fallback_binds;
    uint32_t stat_const_uploads;
    uint32_t stat_views;
    int32_t  stat_last_hr;
    float    stat_l0_y;
    float    stat_l1_y;
    float    stat_amb_luma;
    uint32_t stat_nrm_registered;
    uint32_t stat_nrm_binds;
    uint32_t stat_nrm_flat_binds;
    uint32_t stat_set0_uploads;
    float    stat_set0_l1_y;
    float    stat_set0_l1_luma;
    uint32_t stat_stage_fill_uploads;
    float    stat_stage_fill_luma;
} pbr_cfg_t;

/* Built-in defaults aligned 1:1 with shipping profile */
static pbr_cfg_t g_pbr = {
    1,          /* boot_enable */
    1,          /* live_enable */
    1,          /* char_enable */
    1,          /* stage_enable */
    1,          /* foliage_enable */
    1,          /* terrain_enable */
    0,          /* debug_view */
    1,          /* nrm_enable */

    0.75f,      /* hemi_strength */
    0.36f,      /* hemi_sky_lift */
    0.28f,      /* hemi_gnd_drop */
    0.75f,      /* hemi_gnd_warmth */
    0.09f,      /* hemi_sun_bounce */

    0.22f,      /* rough_min */
    0.88f,      /* rough_max */
    0.55f,      /* spec_scale */
    0.50f,      /* ibl_spec_scale */
    0.60f,      /* char_metal_max */
    0.25f,      /* stage_metal_max */
    0.58f,      /* metal_diff_keep */
    1.00f,      /* char_rim_scale */
    0.04f,      /* char_diff_wrap */
    0.22f,      /* foliage_wrap */
    0.45f,      /* terrain_spec_scale */
    0.42f,      /* terrain_rough_min */
    1.35f,      /* spec_clamp_sdr */

    1.00f,      /* char_nrm_str */
    1.15f,      /* stage_nrm_str */
    1.10f,      /* terrain_nrm_str */
    0.45f,      /* foliage_nrm_str */
    0.18f,      /* nrm_rough_couple */
    15000.0f,   /* nrm_fade_dist */
    0.00f,      /* nrm_lod_bias (shipping default: 0.00) */
    1.00f,      /* nrm_sign_y */
    0.78f,      /* nrm_amb_relief */
    0.30f,      /* nrm_micro_ao */

    1,          /* lightset_sync */
    1,          /* char_l1_spec */
    0.55f,      /* stage_fill_str */
    0.30f,      /* fog_fill_boost */
    0.16f,      /* fog_amb_comp */

    0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0,
    0.0f, 0.0f, 0.0f,
    0u, 0u, 0u,
    0u, 0.0f, 0.0f,
    0u, 0.0f
};

static const char *const k_pbr_debug_names[PBR_DEBUG_COUNT] = {
    "final", "normal", "rough", "metal", "spec", "hemi", "shadow", "ts_normal"
};

/* ---- Handle Mapping Table (orig D3D9 shader -> companion SM3.0 shader) ---- */
typedef struct pbr_map_ent_s {
    void    *orig_sh;
    void    *pbr_sh;
    uint8_t  family;
    uint8_t  is_shadowed;
    uint8_t  used;
    uint8_t  _pad;
} pbr_map_ent_t;

static int   g_pbr_booted = 0;
static void *g_pbr_dev    = NULL;

/* Cached compiled companion shaders per descriptor index on current device */
static void *g_pbr_vs_objs[GFX_PBR_VS_COUNT];
static void *g_pbr_ps_objs[GFX_PBR_PS_COUNT];

/* Open-addressed hash maps: orig_handle -> companion entry */
static pbr_map_ent_t g_vs_map[PBR_MAP_CAP];
static pbr_map_ent_t g_ps_map[PBR_MAP_CAP];

/* 1-entry MRU fast lookup caches */
static void                *g_vs_mru_key = NULL;
static const pbr_map_ent_t *g_vs_mru_val = NULL;
static void                *g_ps_mru_key = NULL;
static const pbr_map_ent_t *g_ps_mru_val = NULL;

/* Live bound PBR resolver state */
static const pbr_map_ent_t *g_cur_vs_ent = NULL;
static const pbr_map_ent_t *g_cur_ps_ent = NULL;

static int g_consts_dirty      = 1;
static int g_logged_first_pair = 0;
static int g_logged_first_nrm  = 0;

/* Render thread identity for safe D3D9 unbind gating */
static uint32_t g_render_tid      = 0u;
static int      g_nrm_need_unbind = 0;

/* Optional super-resolution mip-bias provider (Phase 5I DLSS/DLAA) */
static gfx_pbr_sr_mipbias_cb_t g_sr_mipbias_cb = NULL;

/* Lightweight live BattleLight Set 0/Set 1 signature (~2 ns L1-cached check) */
typedef struct pbr_light_sig_s {
    const void *ctx;
    const void *p_dir;
    uint32_t    ndir;
    uint32_t    amb_r;
    uint32_t    l0_r;
    uint32_t    l1_r;
    uint32_t    mix_gb;
    uint8_t     is_char_fam;
} pbr_light_sig_t;

static pbr_light_sig_t g_last_light_sig;
static int             g_last_sig_valid = 0;
static int             g_last_sp_sid    = -2;
static uint32_t        g_last_sp_gen    = 0u;

/* ---- Lock-Free Seqlock Companion Normal Map Registry (albedo -> normal) ---- */
typedef struct pbr_nrm_ent_s {
    void    *albedo_tex;
    void    *nrm_tex;
    uint8_t  used;      /* 0=empty, 1=live, 2=tombstone */
    uint8_t  _pad[3];
} pbr_nrm_ent_t;

static pbr_nrm_ent_t     g_nrm_map[PBR_NRM_MAP_CAP];
static pbr_nrm_ent_t     g_nrm_rehash_tmp[PBR_NRM_MAP_CAP];
static CRITICAL_SECTION  g_nrm_write_cs;
static int               g_nrm_cs_ready = 0;
static uint32_t          g_nrm_seq      = 0u; /* seqlock: odd = write in progress */
static uint32_t          g_nrm_gen      = 1u; /* invalidates per-stage MRU cache */
static uint32_t          g_nrm_live     = 0u;
static uint32_t          g_nrm_tombs    = 0u; /* guarded by g_nrm_write_cs */

/* Per-stage render-thread state (s0..s2 -> companion s8..s10) */
static void    *g_game_tex[3]    = { NULL, NULL, NULL };
static void    *g_hw_nrm[3]      = { PBR_HW_UNKNOWN, PBR_HW_UNKNOWN, PBR_HW_UNKNOWN };
static uint8_t  g_stage_dirty[3] = { 1u, 1u, 1u };
static void    *g_mru_alb[3]     = { NULL, NULL, NULL };
static void    *g_mru_nrm[3]     = { NULL, NULL, NULL };
static uint32_t g_mru_gen[3]     = { 0u, 0u, 0u };
static int      g_in_pbr_pair    = 0;
static uint8_t  g_cur_pbr_fam    = 0u;

/* 4x4 Flat Normal Placeholder (128, 128, 255, 255) */
static IDirect3DTexture9 *g_flat_nrm_tex    = NULL;
static int                g_s8_10_ss_dirty  = 1;

/* ---- Utilities ---- */
static inline float pbr_clampf(float x, float lo, float hi)
{
    if (!(x >= lo)) return lo;
    if (x > hi)     return hi;
    return x;
}

static inline int pbr_finite3(const float *p)
{
    return (isfinite(p[0]) && isfinite(p[1]) && isfinite(p[2])) ? 1 : 0;
}

static inline uint32_t pbr_hash_u32(const void *p, uint32_t mask)
{
    uint32_t x = (uint32_t)(uintptr_t)p;
    x ^= x >> 16;
    x *= 0x85EBCA6Bu;
    x ^= x >> 13;
    return x & mask;
}

static inline uint32_t pbr_f32_bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

static void pbr_on_param_changed(const sm5_param_t *p)
{
    (void)p;
    __atomic_store_n(&g_consts_dirty, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_s8_10_ss_dirty, 1, __ATOMIC_RELEASE);
}

/* ---- Lock-Free Seqlock Companion Normal Map Operations ---- */
static void pbr_nrm_unbind_hw_stages(void)
{
    void *rawdev = d3d_hub_rawdev();
    const d3d_hub_orig_t *o = d3d_hub_orig();
    if (sm5_is_valid_ptr(rawdev) && o && o->SetTex) {
        o->SetTex(rawdev, 8u,  NULL);
        o->SetTex(rawdev, 9u,  NULL);
        o->SetTex(rawdev, 10u, NULL);
    }
    g_hw_nrm[0] = g_hw_nrm[1] = g_hw_nrm[2] = PBR_HW_UNKNOWN;
    g_stage_dirty[0] = g_stage_dirty[1] = g_stage_dirty[2] = 1u;
}

static void pbr_nrm_rehash_locked(void)
{
    uint32_t i, k;
    memset(g_nrm_rehash_tmp, 0, sizeof(g_nrm_rehash_tmp));
    for (i = 0u; i < PBR_NRM_MAP_CAP; ++i) {
        if (g_nrm_map[i].used == 1u && g_nrm_map[i].albedo_tex) {
            uint32_t idx = pbr_hash_u32(g_nrm_map[i].albedo_tex, PBR_NRM_MAP_MASK);
            for (k = 0u; k < PBR_NRM_MAP_CAP; ++k) {
                uint32_t pos = (idx + k) & PBR_NRM_MAP_MASK;
                if (g_nrm_rehash_tmp[pos].used == 0u) {
                    g_nrm_rehash_tmp[pos] = g_nrm_map[i];
                    break;
                }
            }
        }
    }
    for (i = 0u; i < PBR_NRM_MAP_CAP; ++i) {
        __atomic_store_n(&g_nrm_map[i].albedo_tex, g_nrm_rehash_tmp[i].albedo_tex, __ATOMIC_RELAXED);
        __atomic_store_n(&g_nrm_map[i].nrm_tex,    g_nrm_rehash_tmp[i].nrm_tex,    __ATOMIC_RELAXED);
        __atomic_store_n(&g_nrm_map[i].used,       g_nrm_rehash_tmp[i].used,       __ATOMIC_RELAXED);
    }
    g_nrm_tombs = 0u;
}

static void pbr_nrm_upsert_locked(void *albedo_tex, void *normal_tex)
{
    uint32_t idx = pbr_hash_u32(albedo_tex, PBR_NRM_MAP_MASK);
    int first_tomb = -1;
    uint32_t prev_live = __atomic_load_n(&g_nrm_live, __ATOMIC_RELAXED);
    uint32_t new_live = prev_live;
    uint32_t k;

    __atomic_fetch_add(&g_nrm_seq, 1u, __ATOMIC_ACQ_REL);
    if (normal_tex) {
        int inserted = 0;
        if (prev_live + g_nrm_tombs > (PBR_NRM_MAP_CAP * 3u) / 4u && g_nrm_tombs > 0u)
            pbr_nrm_rehash_locked();
        for (k = 0u; k < PBR_NRM_MAP_CAP; ++k) {
            uint32_t pos = (idx + k) & PBR_NRM_MAP_MASK;
            pbr_nrm_ent_t *e = &g_nrm_map[pos];
            if (e->used == 1u && e->albedo_tex == albedo_tex) {
                __atomic_store_n(&e->nrm_tex, normal_tex, __ATOMIC_RELAXED);
                inserted = 1;
                break;
            }
            if (e->used == 2u && first_tomb < 0)
                first_tomb = (int)pos;
            if (e->used == 0u) {
                uint32_t dst = (first_tomb >= 0) ? (uint32_t)first_tomb : pos;
                if (first_tomb >= 0 && g_nrm_tombs > 0u)
                    g_nrm_tombs--;
                __atomic_store_n(&g_nrm_map[dst].albedo_tex, albedo_tex, __ATOMIC_RELAXED);
                __atomic_store_n(&g_nrm_map[dst].nrm_tex,    normal_tex, __ATOMIC_RELAXED);
                __atomic_store_n(&g_nrm_map[dst].used,       1u,         __ATOMIC_RELAXED);
                new_live++;
                inserted = 1;
                break;
            }
        }
        if (!inserted && first_tomb >= 0) {
            if (g_nrm_tombs > 0u)
                g_nrm_tombs--;
            __atomic_store_n(&g_nrm_map[first_tomb].albedo_tex, albedo_tex, __ATOMIC_RELAXED);
            __atomic_store_n(&g_nrm_map[first_tomb].nrm_tex,    normal_tex, __ATOMIC_RELAXED);
            __atomic_store_n(&g_nrm_map[first_tomb].used,       1u,         __ATOMIC_RELAXED);
            new_live++;
        }
    } else {
        for (k = 0u; k < PBR_NRM_MAP_CAP; ++k) {
            uint32_t pos = (idx + k) & PBR_NRM_MAP_MASK;
            pbr_nrm_ent_t *e = &g_nrm_map[pos];
            if (e->used == 0u)
                break;
            if (e->used == 1u && e->albedo_tex == albedo_tex) {
                __atomic_store_n(&e->used,       2u,   __ATOMIC_RELAXED);
                __atomic_store_n(&e->albedo_tex, NULL, __ATOMIC_RELAXED);
                __atomic_store_n(&e->nrm_tex,    NULL, __ATOMIC_RELAXED);
                g_nrm_tombs++;
                if (new_live > 0u)
                    new_live--;
                break;
            }
        }
        if (new_live + g_nrm_tombs > (PBR_NRM_MAP_CAP * 3u) / 4u && g_nrm_tombs > 0u)
            pbr_nrm_rehash_locked();
    }
    __atomic_store_n(&g_nrm_live, new_live, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_nrm_gen, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pbr.stat_nrm_registered, new_live, __ATOMIC_RELAXED);
    if ((prev_live == 0u) != (new_live == 0u))
        __atomic_store_n(&g_consts_dirty, 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_nrm_seq, 1u, __ATOMIC_RELEASE);
}

static void pbr_register_normal_internal(void *albedo_tex, void *normal_tex)
{
    if (!__atomic_load_n(&g_nrm_cs_ready, __ATOMIC_ACQUIRE) || !albedo_tex)
        return;
    EnterCriticalSection(&g_nrm_write_cs);
    pbr_nrm_upsert_locked(albedo_tex, normal_tex);
    LeaveCriticalSection(&g_nrm_write_cs);
}

void gfx_pbr_register_normal_map(void *albedo_tex, void *normal_tex)
{
    pbr_register_normal_internal(albedo_tex, normal_tex);
}

void gfx_pbr_unregister_normal_map(void *albedo_tex)
{
    pbr_register_normal_internal(albedo_tex, NULL);
}

void gfx_pbr_clear_normal_maps(void)
{
    uint32_t i, rtid;
    if (!__atomic_load_n(&g_nrm_cs_ready, __ATOMIC_ACQUIRE))
        return;
    EnterCriticalSection(&g_nrm_write_cs);
    __atomic_fetch_add(&g_nrm_seq, 1u, __ATOMIC_ACQ_REL);
    for (i = 0u; i < PBR_NRM_MAP_CAP; ++i) {
        __atomic_store_n(&g_nrm_map[i].albedo_tex, NULL, __ATOMIC_RELAXED);
        __atomic_store_n(&g_nrm_map[i].nrm_tex,    NULL, __ATOMIC_RELAXED);
        __atomic_store_n(&g_nrm_map[i].used,       0u,   __ATOMIC_RELAXED);
    }
    g_nrm_tombs = 0u;
    __atomic_store_n(&g_nrm_live, 0u, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_nrm_gen, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_pbr.stat_nrm_registered, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_consts_dirty, 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_nrm_seq, 1u, __ATOMIC_RELEASE);
    LeaveCriticalSection(&g_nrm_write_cs);

    rtid = __atomic_load_n(&g_render_tid, __ATOMIC_ACQUIRE);
    if (rtid != 0u && GetCurrentThreadId() == rtid) {
        __atomic_store_n(&g_nrm_need_unbind, 0, __ATOMIC_RELEASE);
        pbr_nrm_unbind_hw_stages();
    } else {
        __atomic_store_n(&g_nrm_need_unbind, 1, __ATOMIC_RELEASE);
    }
}

void gfx_pbr_set_sr_mipbias_cb(gfx_pbr_sr_mipbias_cb_t cb)
{
    g_sr_mipbias_cb = cb;
    __atomic_store_n(&g_s8_10_ss_dirty, 1, __ATOMIC_RELEASE);
}

static void *pbr_lookup_nrm_lockfree(void *albedo_tex)
{
    void *res = NULL;
    int tries;
    uint32_t k;

    if (!albedo_tex || __atomic_load_n(&g_nrm_live, __ATOMIC_ACQUIRE) == 0u)
        return NULL;

    for (tries = 0; tries < 8; ++tries) {
        uint32_t s1 = __atomic_load_n(&g_nrm_seq, __ATOMIC_ACQUIRE);
        uint32_t idx, s2;
        if (s1 & 1u) {
            YieldProcessor();
            continue;
        }
        idx = pbr_hash_u32(albedo_tex, PBR_NRM_MAP_MASK);
        res = NULL;
        for (k = 0u; k < PBR_NRM_MAP_CAP; ++k) {
            const pbr_nrm_ent_t *e = &g_nrm_map[(idx + k) & PBR_NRM_MAP_MASK];
            uint8_t u = __atomic_load_n(&e->used, __ATOMIC_RELAXED);
            if (u == 0u)
                break;
            if (u == 1u && __atomic_load_n(&e->albedo_tex, __ATOMIC_RELAXED) == albedo_tex) {
                res = __atomic_load_n(&e->nrm_tex, __ATOMIC_RELAXED);
                break;
            }
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        s2 = __atomic_load_n(&g_nrm_seq, __ATOMIC_ACQUIRE);
        if (s1 == s2)
            return res;
    }

    /* Ultra-rare fallback if concurrent writes keep spinning */
    if (!__atomic_load_n(&g_nrm_cs_ready, __ATOMIC_ACQUIRE))
        return NULL;
    EnterCriticalSection(&g_nrm_write_cs);
    {
        uint32_t idx = pbr_hash_u32(albedo_tex, PBR_NRM_MAP_MASK);
        res = NULL;
        for (k = 0u; k < PBR_NRM_MAP_CAP; ++k) {
            const pbr_nrm_ent_t *e = &g_nrm_map[(idx + k) & PBR_NRM_MAP_MASK];
            if (e->used == 0u)
                break;
            if (e->used == 1u && e->albedo_tex == albedo_tex) {
                res = e->nrm_tex;
                break;
            }
        }
    }
    LeaveCriticalSection(&g_nrm_write_cs);
    return res;
}

static IDirect3DTexture9 *pbr_ensure_flat_nrm_tex(void *rawdev)
{
    IDirect3DDevice9 *dev = (IDirect3DDevice9 *)rawdev;
    IDirect3DTexture9 *sys = NULL, *gpu = NULL;
    D3DLOCKED_RECT lr;
    HRESULT hr;

    if (g_flat_nrm_tex)
        return g_flat_nrm_tex;
    if (!sm5_is_valid_ptr(dev))
        return NULL;

    hr = dev->lpVtbl->CreateTexture(dev, 4u, 4u, 1u, 0u, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL);
    if (FAILED(hr) || !sys)
        return NULL;
    hr = sys->lpVtbl->LockRect(sys, 0u, &lr, NULL, 0u);
    if (FAILED(hr) || !lr.pBits) {
        sys->lpVtbl->Release(sys);
        return NULL;
    }
    {
        int y, x;
        for (y = 0; y < 4; ++y) {
            DWORD *row = (DWORD *)((char *)lr.pBits + y * lr.Pitch);
            for (x = 0; x < 4; ++x)
                row[x] = 0xFF8080FFu; /* A=255, R=128, G=128, B=255 -> .gr = (0.502, 0.502) */
        }
        sys->lpVtbl->UnlockRect(sys, 0u);
    }
    hr = dev->lpVtbl->CreateTexture(dev, 4u, 4u, 1u, 0u, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &gpu, NULL);
    if (SUCCEEDED(hr) && gpu) {
        if (SUCCEEDED(dev->lpVtbl->UpdateTexture(dev, (IDirect3DBaseTexture9 *)sys, (IDirect3DBaseTexture9 *)gpu))) {
            g_flat_nrm_tex = gpu;
        } else {
            gpu->lpVtbl->Release(gpu);
        }
    }
    sys->lpVtbl->Release(sys);
    return g_flat_nrm_tex;
}

static void pbr_configure_nrm_samplers(void *rawdev, const d3d_hub_orig_t *o)
{
    DWORD s;
    float sr_bias = g_sr_mipbias_cb ? g_sr_mipbias_cb() : 0.0f;
    union { float f; DWORD u; } bias;

    if (!rawdev || !o || !o->SetSS)
        return;
    bias.f = pbr_clampf(g_pbr.nrm_lod_bias + sr_bias, -3.0f, 2.0f);
    for (s = 8u; s <= 10u; ++s) {
        o->SetSS(rawdev, s, D3DSAMP_ADDRESSU,      D3DTADDRESS_WRAP);
        o->SetSS(rawdev, s, D3DSAMP_ADDRESSV,      D3DTADDRESS_WRAP);
        o->SetSS(rawdev, s, D3DSAMP_MINFILTER,     D3DTEXF_ANISOTROPIC);
        o->SetSS(rawdev, s, D3DSAMP_MAGFILTER,     D3DTEXF_LINEAR);
        o->SetSS(rawdev, s, D3DSAMP_MIPFILTER,     D3DTEXF_LINEAR);
        o->SetSS(rawdev, s, D3DSAMP_MAXANISOTROPY, 16u);
        o->SetSS(rawdev, s, D3DSAMP_MAXMIPLEVEL,   0u);
        o->SetSS(rawdev, s, D3DSAMP_MIPMAPLODBIAS, bias.u);
    }
    __atomic_store_n(&g_s8_10_ss_dirty, 0, __ATOMIC_RELEASE);
}

static inline void pbr_sync_nrm_stage(void *rawdev, const d3d_hub_orig_t *o, DWORD stage)
{
    void *alb = g_game_tex[stage];
    void *nrm = NULL;
    void *want;

    if (g_pbr.nrm_enable && alb && __atomic_load_n(&g_nrm_live, __ATOMIC_ACQUIRE) > 0u) {
        uint32_t cur_gen = __atomic_load_n(&g_nrm_gen, __ATOMIC_ACQUIRE);
        if (alb == g_mru_alb[stage] && g_mru_gen[stage] == cur_gen) {
            nrm = g_mru_nrm[stage];
        } else {
            nrm = pbr_lookup_nrm_lockfree(alb);
            g_mru_alb[stage] = alb;
            g_mru_nrm[stage] = nrm;
            g_mru_gen[stage] = cur_gen;
        }
    }

    want = nrm ? nrm : (void *)pbr_ensure_flat_nrm_tex(rawdev);
    g_stage_dirty[stage] = 0u;

    if (want != g_hw_nrm[stage] && o && o->SetTex) {
        o->SetTex(rawdev, 8u + stage, want);
        g_hw_nrm[stage] = want;
        if (nrm) {
            g_pbr.stat_nrm_binds++;
            if (!g_logged_first_nrm) {
                g_logged_first_nrm = 1;
                SM5_LOGI("pbr", "first companion BC5 normal map bound (stage=s%lu alb=%p -> nrm=%p, total_reg=%u)",
                         (unsigned long)(8u + stage), alb, nrm,
                         __atomic_load_n(&g_pbr.stat_nrm_registered, __ATOMIC_RELAXED));
            }
        } else {
            g_pbr.stat_nrm_flat_binds++;
        }
    }
}

static void pbr_on_set_tex(void *rawdev, DWORD stage, void *tex)
{
    if (stage > 2u)
        return;
    g_game_tex[stage] = tex;
    /* Fast path: when not currently executing a PBR shader pair, just mark dirty */
    if (!g_in_pbr_pair || !g_pbr.nrm_enable) {
        g_stage_dirty[stage] = 1u;
        return;
    }
    /* Non-terrain PBR shaders only read s8 (stage 0); fam 10 reads s8/s9; fam 8 reads s8..s10 */
    if ((stage == 1u && g_cur_pbr_fam != 8u && g_cur_pbr_fam != 10u) ||
        (stage == 2u && g_cur_pbr_fam != 8u)) {
        g_stage_dirty[stage] = 1u;
        return;
    }
    pbr_sync_nrm_stage(rawdev, d3d_hub_orig(), stage);
}

/* ---- Shader Handle Map Helpers ---- */
static const pbr_map_ent_t *pbr_map_find(const pbr_map_ent_t *tbl, void *orig_sh)
{
    uint32_t idx, step;
    if (!orig_sh)
        return NULL;
    idx = pbr_hash_u32(orig_sh, PBR_MAP_MASK);
    for (step = 0u; step < PBR_MAP_CAP; ++step) {
        const pbr_map_ent_t *e = &tbl[(idx + step) & PBR_MAP_MASK];
        if (!e->used)
            return NULL;
        if (e->orig_sh == orig_sh)
            return e->pbr_sh ? e : NULL;
    }
    return NULL;
}

static void pbr_map_upsert(pbr_map_ent_t *tbl, void *orig_sh, void *pbr_sh,
                           uint8_t family, uint8_t is_shadowed, uint32_t *counter)
{
    uint32_t idx, step;
    if (!orig_sh)
        return;
    idx = pbr_hash_u32(orig_sh, PBR_MAP_MASK);
    for (step = 0u; step < PBR_MAP_CAP; ++step) {
        pbr_map_ent_t *e = &tbl[(idx + step) & PBR_MAP_MASK];
        if (!e->used || e->orig_sh == orig_sh) {
            int was_valid = (e->used && e->pbr_sh != NULL) ? 1 : 0;
            int now_valid = (pbr_sh != NULL) ? 1 : 0;
            e->orig_sh     = orig_sh;
            e->pbr_sh      = pbr_sh;
            e->family      = family;
            e->is_shadowed = is_shadowed;
            e->used        = 1u;
            if (counter) {
                if (!was_valid && now_valid) (*counter)++;
                else if (was_valid && !now_valid && *counter > 0u) (*counter)--;
            }
            return;
        }
    }
}

static void pbr_release_all_shaders(const char *reason)
{
    int i, dropped = 0;

    if (g_flat_nrm_tex) {
        g_flat_nrm_tex->lpVtbl->Release(g_flat_nrm_tex);
        g_flat_nrm_tex = NULL;
    }
    g_hw_nrm[0] = g_hw_nrm[1] = g_hw_nrm[2] = PBR_HW_UNKNOWN;
    g_stage_dirty[0] = g_stage_dirty[1] = g_stage_dirty[2] = 1u;
    g_mru_alb[0] = g_mru_alb[1] = g_mru_alb[2] = NULL;
    g_mru_nrm[0] = g_mru_nrm[1] = g_mru_nrm[2] = NULL;
    g_mru_gen[0] = g_mru_gen[1] = g_mru_gen[2] = 0u;
    g_in_pbr_pair = 0;
    g_cur_pbr_fam = 0u;
    __atomic_store_n(&g_s8_10_ss_dirty, 1, __ATOMIC_RELEASE);

    for (i = 0; i < GFX_PBR_VS_COUNT; ++i) {
        if (g_pbr_vs_objs[i]) {
            IUnknown *u = (IUnknown *)g_pbr_vs_objs[i];
            g_pbr_vs_objs[i] = NULL;
            u->lpVtbl->Release(u);
            dropped++;
        }
    }
    for (i = 0; i < GFX_PBR_PS_COUNT; ++i) {
        if (g_pbr_ps_objs[i]) {
            IUnknown *u = (IUnknown *)g_pbr_ps_objs[i];
            g_pbr_ps_objs[i] = NULL;
            u->lpVtbl->Release(u);
            dropped++;
        }
    }
    memset(g_vs_map, 0, sizeof(g_vs_map));
    memset(g_ps_map, 0, sizeof(g_ps_map));
    g_vs_mru_key = NULL; g_vs_mru_val = NULL;
    g_ps_mru_key = NULL; g_ps_mru_val = NULL;
    g_cur_vs_ent = NULL; g_cur_ps_ent = NULL;
    __atomic_store_n(&g_consts_dirty, 1, __ATOMIC_RELEASE);
    g_last_sig_valid = 0;
    g_pbr.stat_vs_mapped   = 0u;
    g_pbr.stat_ps_mapped   = 0u;
    g_pbr.stat_vs_compiled = 0u;
    g_pbr.stat_ps_compiled = 0u;
    if (dropped > 0)
        SM5_LOGI("pbr", "released %d companion SM3.0 shaders (%s)", dropped, reason ? reason : "?");
}

static int pbr_find_vs_desc(DWORD crc)
{
    int i;
    for (i = 0; i < GFX_PBR_VS_COUNT; ++i) {
        if (k_pbr_vs_descs[i].crc == (uint32_t)crc)
            return i;
    }
    return -1;
}

static int pbr_find_ps_desc(DWORD crc)
{
    int i;
    for (i = 0; i < GFX_PBR_PS_COUNT; ++i) {
        if (k_pbr_ps_descs[i].crc == (uint32_t)crc)
            return i;
    }
    return -1;
}

static inline int pbr_family_enabled(uint8_t fam)
{
    if (fam <= 2u) return g_pbr.char_enable ? 1 : 0;
    if (fam <= 5u) return g_pbr.stage_enable ? 1 : 0;
    if (fam <= 7u) return g_pbr.foliage_enable ? 1 : 0;
    return g_pbr.terrain_enable ? 1 : 0;
}

/* ---- Live BattleLight Set 0/Set 1 Signature Reader ---- */
static inline void pbr_read_light_sig(uint8_t fam, pbr_light_sig_t *out)
{
    out->ctx         = NULL;
    out->p_dir       = NULL;
    out->ndir        = 0u;
    out->amb_r       = 0u;
    out->l0_r        = 0u;
    out->l1_r        = 0u;
    out->mix_gb      = 0u;
    out->is_char_fam = (fam <= 2u) ? 1u : 0u;

    if (!g_va.fixes.dat_shmgr_ptr)
        return;

    {
        char *mgr = *(char *const *)g_va.fixes.dat_shmgr_ptr;
        if (!sm5_is_valid_ptr(mgr))
            return;
        {
            char *ctx = *(char *const *)(mgr + SM5_OFF_SHMGR_VIEW_COLOR);
            if (!sm5_is_valid_ptr(ctx))
                return;
            {
                uint32_t ndir      = *(const uint32_t *)(ctx + SM5_OFF_VCS_DIR_COUNT);
                const float *p_dir = *(const float *const *)(ctx + SM5_OFF_VCS_DIR_LIGHTS);
                const float *p_amb = (const float *)(ctx + SM5_OFF_VCS_AMBIENT);
                uint32_t mix       = pbr_f32_bits(p_amb[1]) ^ pbr_f32_bits(p_amb[2]);

                out->ctx   = ctx;
                out->p_dir = p_dir;
                out->ndir  = ndir;
                out->amb_r = pbr_f32_bits(p_amb[0]);

                if (ndir >= 1u && sm5_is_valid_ptr(p_dir)) {
                    out->l0_r = pbr_f32_bits(p_dir[4]);
                    mix ^= pbr_f32_bits(p_dir[1]) ^ pbr_f32_bits(p_dir[5]) ^ pbr_f32_bits(p_dir[6]);
                    if (ndir >= 2u) {
                        out->l1_r = pbr_f32_bits(p_dir[12]);
                        mix ^= pbr_f32_bits(p_dir[9]) ^ pbr_f32_bits(p_dir[13]) ^ pbr_f32_bits(p_dir[14]);
                    }
                }
                out->mix_gb = mix;
            }
        }
    }
}

static inline int pbr_light_sig_eq(const pbr_light_sig_t *a, const pbr_light_sig_t *b)
{
    return (a->ctx == b->ctx &&
            a->p_dir == b->p_dir &&
            a->ndir == b->ndir &&
            a->amb_r == b->amb_r &&
            a->l0_r == b->l0_r &&
            a->l1_r == b->l1_r &&
            a->mix_gb == b->mix_gb &&
            a->is_char_fam == b->is_char_fam) ? 1 : 0;
}

/* ---- Upload Global Scene Lighting, PBR & Normal Map Constants (c32..c44) ---- */
static void pbr_upload_constants(void *rawdev, const d3d_hub_orig_t *o, uint8_t fam)
{
    float c[13 * 4];
    float l0_dir[4] = { 0.24f, 0.64f, 0.73f, 1.0f };
    float l0_col[4] = { 1.05f, 1.02f, 0.89f, 0.0f };
    float l1_dir[4] = { -0.17f, 0.87f, -0.47f, 0.0f };
    float l1_col[4] = { 0.00f, 0.00f, 0.00f, 0.0f };
    float amb[4]    = { 0.25f, 0.35f, 0.50f, 0.0f };
    int cascade_ready = 0, soft_sh_live = 0;
    int has_native_l1 = 0;
    float spec_clamp, fade_dist, char_wrap;
    float clarity_f = gfx_fog_get_clarity_factor();
    float h_str, h_sky, h_gnd, h_warm, gnd_sc, sky_mul, bnc_mul, amb_comp, gh_r, gh_g, gh_b;
    float hx, hz, hl, cx, cz, sx, sy, sz, sl;

    pbr_read_light_sig(fam, &g_last_light_sig);
    g_last_sig_valid = 1;
    g_last_sp_gen    = gfx_stage_prof_gen(); /* acquire barrier before reading overrides */
    g_last_sp_sid    = gfx_stage_prof_id();

    /* Read live directional lights & ambient from KsgCShaderStateManager -> ViewColorState */
    if (g_va.fixes.dat_shmgr_ptr) {
        char *mgr = *(char *const *)g_va.fixes.dat_shmgr_ptr;
        if (sm5_is_valid_ptr(mgr)) {
            char *ctx = *(char *const *)(mgr + SM5_OFF_SHMGR_VIEW_COLOR);
            if (sm5_is_valid_ptr(ctx)) {
                uint32_t ndir      = *(const uint32_t *)(ctx + SM5_OFF_VCS_DIR_COUNT);
                const float *p_dir = *(const float *const *)(ctx + SM5_OFF_VCS_DIR_LIGHTS);
                const float *p_amb = (const float *)(ctx + SM5_OFF_VCS_AMBIENT);

                if (ndir == 0u || !sm5_is_valid_ptr(p_dir)) {
                    l0_dir[3] = 0.0f; l0_col[0] = l0_col[1] = l0_col[2] = 0.0f;
                    l1_dir[3] = 0.0f; l1_col[0] = l1_col[1] = l1_col[2] = 0.0f;
                } else {
                    if (pbr_finite3(p_dir)) {
                        float lx = -p_dir[0], ly = -p_dir[1], lz = -p_dir[2];
                        float ll = sqrtf(lx * lx + ly * ly + lz * lz);
                        if (ll > 1e-4f) {
                            l0_dir[0] = lx / ll;
                            l0_dir[1] = ly / ll;
                            l0_dir[2] = lz / ll;
                            l0_dir[3] = 1.0f;
                        } else {
                            l0_dir[3] = 0.0f;
                        }
                    }
                    if (pbr_finite3(p_dir + 4)) {
                        l0_col[0] = pbr_clampf(p_dir[4], 0.0f, 4.0f);
                        l0_col[1] = pbr_clampf(p_dir[5], 0.0f, 4.0f);
                        l0_col[2] = pbr_clampf(p_dir[6], 0.0f, 4.0f);
                    }
                    if (l0_dir[3] < 0.5f || (l0_col[0] + l0_col[1] + l0_col[2]) < 1e-4f) {
                        l0_dir[3] = 0.0f;
                        l0_col[0] = l0_col[1] = l0_col[2] = 0.0f;
                    }
                    if (ndir >= 2u && pbr_finite3(p_dir + 8)) {
                        float lx = -p_dir[8], ly = -p_dir[9], lz = -p_dir[10];
                        float ll = sqrtf(lx * lx + ly * ly + lz * lz);
                        if (ll > 1e-4f) {
                            l1_dir[0] = lx / ll;
                            l1_dir[1] = ly / ll;
                            l1_dir[2] = lz / ll;
                            l1_dir[3] = 1.0f;
                        } else {
                            l1_dir[3] = 0.0f;
                        }
                        if (pbr_finite3(p_dir + 12)) {
                            l1_col[0] = pbr_clampf(p_dir[12], 0.0f, 4.0f);
                            l1_col[1] = pbr_clampf(p_dir[13], 0.0f, 4.0f);
                            l1_col[2] = pbr_clampf(p_dir[14], 0.0f, 4.0f);
                        }
                        if (l1_dir[3] < 0.5f || (l1_col[0] + l1_col[1] + l1_col[2]) < 1e-4f) {
                            l1_dir[3] = 0.0f;
                            l1_col[0] = l1_col[1] = l1_col[2] = 0.0f;
                        } else {
                            /* Native DirLight[1] active (Set 0 Characters/Officers/Soldiers/Horses) */
                            has_native_l1 = 1;
                            g_pbr.stat_set0_uploads++;
                            g_pbr.stat_set0_l1_y    = l1_dir[1];
                            g_pbr.stat_set0_l1_luma = 0.2126f * l1_col[0] + 0.7152f * l1_col[1] + 0.0722f * l1_col[2];
                            if (!g_pbr.char_l1_spec)
                                l1_dir[3] = 0.0f;
                        }
                    } else {
                        l1_dir[3] = 0.0f;
                        l1_col[0] = l1_col[1] = l1_col[2] = 0.0f;
                    }
                }

                if (pbr_finite3(p_amb)) {
                    amb[0] = pbr_clampf(p_amb[0], 0.0f, 2.5f);
                    amb[1] = pbr_clampf(p_amb[1], 0.0f, 2.5f);
                    amb[2] = pbr_clampf(p_amb[2], 0.0f, 2.5f);
                }
            }
        }
    }

    /* Sun horizontal unit direction (shared by Set 1 fill & c44 sky-dome key) */
    hx = l0_dir[0]; hz = l0_dir[2];
    hl = sqrtf(hx * hx + hz * hz);
    if (hl > 0.05f) { hx /= hl; hz /= hl; }
    else            { hx = 0.6f; hz = 0.8f; }

    /* Synthesize directional anti-solar sky-bounce fill for Set 1 (native L1 == 0).
     * l1_dir.w = 0.0f skips L1 GGX specular while driving diffuse + normal relief on backlit walls. */
    if (!has_native_l1 && l0_dir[3] > 0.5f) {
        float stg_fill_ov = gfx_stage_prof_pbr_stage_fill();
        float stg_fill = pbr_clampf((stg_fill_ov >= 0.0f) ? stg_fill_ov : g_pbr.stage_fill_str, 0.0f, 1.5f);
        if (stg_fill > 1e-4f) {
            float f_boost = pbr_clampf(g_pbr.fog_fill_boost, 0.0f, 1.5f);
            float f_str   = stg_fill * (1.0f + f_boost * clarity_f);
            float rx = (-hx) * 0.9510565f - (-hz) * 0.3090170f;
            float rz = (-hx) * 0.3090170f + (-hz) * 0.9510565f;
            l1_dir[0] = rx * 0.8660254f;
            l1_dir[1] = 0.5000000f;
            l1_dir[2] = rz * 0.8660254f;
            l1_dir[3] = 0.0f;
            l1_col[0] = pbr_clampf((amb[0] * 0.80f + l0_col[0] * 0.08f) * f_str, 0.0f, 2.0f);
            l1_col[1] = pbr_clampf((amb[1] * 0.80f + l0_col[1] * 0.08f) * f_str, 0.0f, 2.0f);
            l1_col[2] = pbr_clampf((amb[2] * 0.80f + l0_col[2] * 0.08f) * f_str, 0.0f, 2.0f);
            g_pbr.stat_stage_fill_uploads++;
            g_pbr.stat_stage_fill_luma = 0.2126f * l1_col[0] + 0.7152f * l1_col[1] + 0.0722f * l1_col[2];
        }
    }

    gfx_shadow_cascade_get_flags(&cascade_ready, &soft_sh_live);
    spec_clamp = gfx_hdr_want_fp16() ? 12.0f : pbr_clampf(g_pbr.spec_clamp_sdr, 0.25f, 16.0f);
    char_wrap  = pbr_clampf(g_pbr.char_diff_wrap, 0.0f, 0.35f);

    g_pbr.stat_l0_y     = l0_dir[1];
    g_pbr.stat_l1_y     = l1_dir[1];
    g_pbr.stat_amb_luma = 0.2126f * amb[0] + 0.7152f * amb[1] + 0.0722f * amb[2];

    /* Precompute view-constant sky_col & gnd_col on CPU */
    {
        float hemi_ov = gfx_stage_prof_pbr_hemi_strength();
        h_str = pbr_clampf((hemi_ov >= 0.0f) ? hemi_ov : g_pbr.hemi_strength, 0.0f, 1.5f);
    }
    h_sky    = pbr_clampf(g_pbr.hemi_sky_lift,   0.0f, 1.0f);
    h_gnd    = pbr_clampf(g_pbr.hemi_gnd_drop,   0.0f, 0.85f);
    h_warm   = pbr_clampf(g_pbr.hemi_gnd_warmth, 0.0f, 1.0f);
    gnd_sc   = 1.0f - h_str * h_gnd;
    if (gnd_sc < 0.15f) gnd_sc = 0.15f;
    sky_mul  = 1.0f + h_str * h_sky;
    bnc_mul  = pbr_clampf(g_pbr.hemi_sun_bounce, 0.0f, 0.40f) * h_str;
    amb_comp = 1.0f + pbr_clampf(g_pbr.fog_amb_comp, 0.0f, 0.60f) * clarity_f;
    gh_r = 1.0f + (0.96f - 1.0f) * h_warm;
    gh_g = 1.0f + (0.80f - 1.0f) * h_warm;
    gh_b = 1.0f + (0.62f - 1.0f) * h_warm;

    l0_col[3] = pbr_clampf(g_pbr.nrm_micro_ao, 0.0f, 1.0f);

    /* c32..c35: Live scene directional lights */
    memcpy(&c[0],  l0_dir, 16);
    memcpy(&c[4],  l0_col, 16);
    memcpy(&c[8],  l1_dir, 16);
    memcpy(&c[12], l1_col, 16);

    /* c36: g_p3_sky = (sky_col.rgb, 1 / (1 + char_diff_wrap)) */
    c[16] = amb[0] * sky_mul * amb_comp;
    c[17] = amb[1] * sky_mul * amb_comp;
    c[18] = amb[2] * sky_mul * amb_comp;
    c[19] = 1.0f / (1.0f + char_wrap);

    /* c37: g_p3_gnd = (gnd_col.rgb, hemi_strength) */
    c[20] = (amb[0] * gnd_sc + l0_col[0] * bnc_mul) * gh_r * amb_comp;
    c[21] = (amb[1] * gnd_sc + l0_col[1] * bnc_mul) * gh_g * amb_comp;
    c[22] = (amb[2] * gnd_sc + l0_col[2] * bnc_mul) * gh_b * amb_comp;
    c[23] = h_str;

    /* c38: g_p3_pbr0 */
    c[24] = pbr_clampf(g_pbr.rough_min,      0.08f, 0.80f);
    c[25] = pbr_clampf(g_pbr.rough_max,      c[24] + 0.05f, 0.98f);
    c[26] = pbr_clampf(g_pbr.spec_scale,     0.0f, 4.0f);
    c[27] = pbr_clampf(g_pbr.ibl_spec_scale, 0.0f, 3.0f);

    /* c39: g_p3_pbr1 */
    c[28] = pbr_clampf(g_pbr.char_metal_max,  0.0f, 1.0f);
    c[29] = pbr_clampf(g_pbr.stage_metal_max, 0.0f, 1.0f);
    c[30] = pbr_clampf(g_pbr.metal_diff_keep, 0.15f, 1.0f);
    c[31] = pbr_clampf(g_pbr.char_rim_scale,  0.0f, 2.5f);

    /* c40: g_p3_pbr2 */
    c[32] = pbr_clampf(g_pbr.foliage_wrap,       0.0f, 0.8f);
    c[33] = pbr_clampf(g_pbr.terrain_spec_scale, 0.0f, 3.0f);
    c[34] = pbr_clampf(g_pbr.terrain_rough_min,  0.15f, 0.90f);
    c[35] = (float)((g_pbr.debug_view >= 0 && g_pbr.debug_view < PBR_DEBUG_COUNT) ? g_pbr.debug_view : 0);

    /* c41: g_p3_flags (cascade_active, soft_shadow_active, inv_spec_clamp, char_diff_wrap) */
    c[36] = cascade_ready ? 1.0f : 0.0f;
    c[37] = soft_sh_live  ? 1.0f : 0.0f;
    c[38] = 1.0f / spec_clamp;
    c[39] = char_wrap;

    /* c42: g_p3_nrm0 (nrm_enable, char_str, stage_str, terrain_str) */
    c[40] = (g_pbr.nrm_enable && __atomic_load_n(&g_nrm_live, __ATOMIC_ACQUIRE) > 0u) ? 1.0f : 0.0f;
    c[41] = pbr_clampf(g_pbr.char_nrm_str,    0.0f, 2.5f);
    c[42] = pbr_clampf(g_pbr.stage_nrm_str,   0.0f, 2.5f);
    c[43] = pbr_clampf(g_pbr.terrain_nrm_str, 0.0f, 2.5f);

    /* c43: g_p3_nrm1 (rough_couple, fade_inv_dist, sign_y, foliage_str) */
    fade_dist = pbr_clampf(g_pbr.nrm_fade_dist, 500.0f, 1000000.0f);
    c[44] = pbr_clampf(g_pbr.nrm_rough_couple, 0.0f, 0.8f);
    c[45] = 1.0f / fade_dist;
    c[46] = (g_pbr.nrm_sign_y < 0.0f) ? -1.0f : 1.0f;
    c[47] = pbr_clampf(g_pbr.foliage_nrm_str,  0.0f, 2.0f);

    /* c44: g_p3_nrm2 = (elevated circumsolar 3D sky-dome key L_sky.xyz, nrm_amb_relief) */
    cx = hz; cz = -hx;
    sx = hx * 0.52f + cx * 0.40f;
    sy = 0.76f;
    sz = hz * 0.52f + cz * 0.40f;
    sl = sqrtf(sx * sx + sy * sy + sz * sz);
    c[48] = sx / sl;
    c[49] = sy / sl;
    c[50] = sz / sl;
    c[51] = pbr_clampf(g_pbr.nrm_amb_relief, 0.0f, 2.0f);

    if (o && o->SetPSCF)
        o->SetPSCF(rawdev, 32u, c, 13u);
    g_pbr.stat_const_uploads++;
    __atomic_store_n(&g_consts_dirty, 0, __ATOMIC_RELEASE);
}

/* ---- Multi-Module Hub Pair Resolver Callbacks ---- */
static int pbr_resolve_pair(void *rawdev, void *orig_vs, void *orig_ps,
                            void **out_vs, void **out_ps)
{
    const pbr_map_ent_t *vs_ent, *ps_ent;
    (void)rawdev;

    if (!g_pbr.live_enable || !orig_vs || !orig_ps) {
        g_cur_vs_ent = NULL;
        g_cur_ps_ent = NULL;
        return 0;
    }

    if (orig_vs == g_vs_mru_key) {
        vs_ent = g_vs_mru_val;
    } else {
        vs_ent = pbr_map_find(g_vs_map, orig_vs);
        g_vs_mru_key = orig_vs;
        g_vs_mru_val = vs_ent;
    }
    if (!vs_ent) {
        g_cur_vs_ent = NULL;
        g_cur_ps_ent = NULL;
        return 0;
    }

    if (orig_ps == g_ps_mru_key) {
        ps_ent = g_ps_mru_val;
    } else {
        ps_ent = pbr_map_find(g_ps_map, orig_ps);
        g_ps_mru_key = orig_ps;
        g_ps_mru_val = ps_ent;
    }
    if (!ps_ent || vs_ent->family != ps_ent->family || !pbr_family_enabled(vs_ent->family)) {
        g_cur_vs_ent = NULL;
        g_cur_ps_ent = NULL;
        g_pbr.stat_fallback_binds++;
        return 0;
    }

    g_cur_vs_ent = vs_ent;
    g_cur_ps_ent = ps_ent;
    *out_vs = vs_ent->pbr_sh;
    *out_ps = ps_ent->pbr_sh;
    return 1;
}

static void pbr_on_pair_bound(void *rawdev, void *orig_vs, void *orig_ps)
{
    const d3d_hub_orig_t *o = d3d_hub_orig();
    uint8_t fam;

    if (!g_cur_vs_ent)
        return;
    if (SM5_UNLIKELY(__atomic_exchange_n(&g_nrm_need_unbind, 0, __ATOMIC_ACQ_REL) != 0))
        pbr_nrm_unbind_hw_stages();

    fam = g_cur_vs_ent->family;
    g_in_pbr_pair = 1;
    g_cur_pbr_fam = fam;
    g_pbr.stat_pbr_binds++;

    /* Upload lighting constants per light-set switch (Set 0 <-> Set 1), stage profile edit, or outside view */
    {
        uint32_t sp_gen = gfx_stage_prof_gen();
        int      sp_sid = gfx_stage_prof_id();
        int need_upload = (__atomic_load_n(&g_consts_dirty, __ATOMIC_ACQUIRE) ||
                           sp_gen != g_last_sp_gen || sp_sid != g_last_sp_sid ||
                           !d3d_scene_pipe_in_view()) ? 1 : 0;
        if (!need_upload && g_pbr.lightset_sync) {
            pbr_light_sig_t cur_sig;
            pbr_read_light_sig(fam, &cur_sig);
            if (!g_last_sig_valid || !pbr_light_sig_eq(&cur_sig, &g_last_light_sig))
                need_upload = 1;
        }
        if (need_upload) {
            pbr_upload_constants(rawdev, o, fam);
            if (__atomic_load_n(&g_s8_10_ss_dirty, __ATOMIC_ACQUIRE))
                pbr_configure_nrm_samplers(rawdev, o);
        }
    }

    /* Flush dirty companion normal map stages s8 (and s9/s10 for multi-layer terrain) */
    if (g_pbr.nrm_enable && __atomic_load_n(&g_nrm_live, __ATOMIC_ACQUIRE) > 0u) {
        uint32_t cur_gen = __atomic_load_n(&g_nrm_gen, __ATOMIC_ACQUIRE);
        if (g_stage_dirty[0] || g_hw_nrm[0] == PBR_HW_UNKNOWN || g_mru_gen[0] != cur_gen)
            pbr_sync_nrm_stage(rawdev, o, 0u);
        if (fam == 8u || fam == 10u) {
            if (g_stage_dirty[1] || g_hw_nrm[1] == PBR_HW_UNKNOWN || g_mru_gen[1] != cur_gen)
                pbr_sync_nrm_stage(rawdev, o, 1u);
            if (fam == 8u && (g_stage_dirty[2] || g_hw_nrm[2] == PBR_HW_UNKNOWN || g_mru_gen[2] != cur_gen))
                pbr_sync_nrm_stage(rawdev, o, 2u);
        }
    }

    if (!g_logged_first_pair) {
        g_logged_first_pair = 1;
        SM5_LOGI("pbr", "first SM3.0 PBR pair bound (fam=%u vs=%p->%p ps=%p->%p nrm_reg=%u)",
                 (unsigned)fam, orig_vs, g_cur_vs_ent->pbr_sh,
                 orig_ps, g_cur_ps_ent ? g_cur_ps_ent->pbr_sh : NULL,
                 __atomic_load_n(&g_pbr.stat_nrm_registered, __ATOMIC_RELAXED));
    }
}

static void pbr_on_pair_unbound(void *rawdev)
{
    (void)rawdev;
    g_in_pbr_pair = 0;
    g_cur_pbr_fam = 0u;
    g_cur_vs_ent  = NULL;
    g_cur_ps_ent  = NULL;
}

/* ---- Shader Creation Subscribers (create companion SM3.0 objects lazily) ---- */
static void pbr_on_vs_created(void *handle, DWORD crc, const DWORD *orig_bc, DWORD orig_len, int replaced_tag)
{
    int idx;
    void *rawdev;
    const d3d_hub_orig_t *o;

    (void)orig_bc; (void)orig_len; (void)replaced_tag;
    if (!handle)
        return;

    if (g_vs_mru_key == handle) {
        g_vs_mru_key = NULL;
        g_vs_mru_val = NULL;
    }

    idx = pbr_find_vs_desc(crc);
    if (idx < 0) {
        if (pbr_map_find(g_vs_map, handle))
            pbr_map_upsert(g_vs_map, handle, NULL, 0u, 0u, &g_pbr.stat_vs_mapped);
        return;
    }

    rawdev = d3d_hub_rawdev();
    o = d3d_hub_orig();
    if (!rawdev || !o || !o->CreateVS)
        return;

    if (g_pbr_dev != rawdev) {
        if (g_pbr_dev)
            pbr_release_all_shaders("vs-dev-change");
        g_pbr_dev = rawdev;
    }

    if (!g_pbr_vs_objs[idx]) {
        void *sh = NULL;
        HRESULT hr = o->CreateVS(rawdev, k_pbr_vs_descs[idx].bc, &sh);
        if (hr != 0 || !sh) {
            g_pbr.stat_last_hr = (int32_t)hr;
            SM5_LOGW("pbr", "CreateVS companion failed crc=0x%08X fam=%u hr=0x%08lX",
                     (unsigned)crc, (unsigned)k_pbr_vs_descs[idx].family, (unsigned long)hr);
            return;
        }
        g_pbr_vs_objs[idx] = sh;
        g_pbr.stat_vs_compiled++;
    }

    pbr_map_upsert(g_vs_map, handle, g_pbr_vs_objs[idx],
                   k_pbr_vs_descs[idx].family, 0u, &g_pbr.stat_vs_mapped);
}

static void pbr_on_ps_created(void *handle, DWORD crc, const DWORD *orig_bc, DWORD orig_len, int replaced_tag)
{
    int idx;
    void *rawdev;
    const d3d_hub_orig_t *o;

    (void)orig_bc; (void)orig_len; (void)replaced_tag;
    if (!handle)
        return;

    if (g_ps_mru_key == handle) {
        g_ps_mru_key = NULL;
        g_ps_mru_val = NULL;
    }

    idx = pbr_find_ps_desc(crc);
    if (idx < 0) {
        if (pbr_map_find(g_ps_map, handle))
            pbr_map_upsert(g_ps_map, handle, NULL, 0u, 0u, &g_pbr.stat_ps_mapped);
        return;
    }

    rawdev = d3d_hub_rawdev();
    o = d3d_hub_orig();
    if (!rawdev || !o || !o->CreatePS)
        return;

    if (g_pbr_dev != rawdev) {
        if (g_pbr_dev)
            pbr_release_all_shaders("ps-dev-change");
        g_pbr_dev = rawdev;
    }

    if (!g_pbr_ps_objs[idx]) {
        void *sh = NULL;
        HRESULT hr = o->CreatePS(rawdev, k_pbr_ps_descs[idx].bc, &sh);
        if (hr != 0 || !sh) {
            g_pbr.stat_last_hr = (int32_t)hr;
            SM5_LOGW("pbr", "CreatePS companion failed crc=0x%08X fam=%u hr=0x%08lX",
                     (unsigned)crc, (unsigned)k_pbr_ps_descs[idx].family, (unsigned long)hr);
            return;
        }
        g_pbr_ps_objs[idx] = sh;
        g_pbr.stat_ps_compiled++;
    }

    pbr_map_upsert(g_ps_map, handle, g_pbr_ps_objs[idx],
                   k_pbr_ps_descs[idx].family, k_pbr_ps_descs[idx].is_shadowed,
                   &g_pbr.stat_ps_mapped);
}

/* ---- Lifecycle & View Callbacks ---- */
static void pbr_on_device_created(void *ksg_dev, void *rawdev)
{
    (void)ksg_dev;
    __atomic_store_n(&g_render_tid, (uint32_t)GetCurrentThreadId(), __ATOMIC_RELEASE);
    if (g_pbr_dev && g_pbr_dev != rawdev)
        pbr_release_all_shaders("device-created");
    g_pbr_dev = rawdev;
    g_cur_vs_ent = NULL; g_cur_ps_ent = NULL;
    g_hw_nrm[0] = g_hw_nrm[1] = g_hw_nrm[2] = PBR_HW_UNKNOWN;
    g_stage_dirty[0] = g_stage_dirty[1] = g_stage_dirty[2] = 1u;
    g_in_pbr_pair = 0; g_cur_pbr_fam = 0u;
    __atomic_store_n(&g_consts_dirty, 1, __ATOMIC_RELEASE);
    g_last_sig_valid = 0;
    __atomic_store_n(&g_s8_10_ss_dirty, 1, __ATOMIC_RELEASE);
}

static void pbr_on_pre_reset(void *ksg_dev, int b_full)
{
    (void)ksg_dev;
    (void)b_full;
    __atomic_store_n(&g_render_tid, (uint32_t)GetCurrentThreadId(), __ATOMIC_RELEASE);
    __atomic_store_n(&g_nrm_need_unbind, 0, __ATOMIC_RELEASE);
    pbr_nrm_unbind_hw_stages();
    /* D3D9 vertex/pixel shaders survive Reset/ResetEx intact and the game does not
     * recreate them on Alt+Enter. Keep compiled companion shaders & handle maps
     * alive here (releasing them only when rawdev changes or on non-proc-term shutdown);
     * release only D3DPOOL_DEFAULT g_flat_nrm_tex and reset cached texture mirrors. */
    if (g_flat_nrm_tex) {
        g_flat_nrm_tex->lpVtbl->Release(g_flat_nrm_tex);
        g_flat_nrm_tex = NULL;
    }
    g_game_tex[0] = g_game_tex[1] = g_game_tex[2] = NULL;
    g_mru_alb[0]  = g_mru_alb[1]  = g_mru_alb[2]  = NULL;
    g_mru_nrm[0]  = g_mru_nrm[1]  = g_mru_nrm[2]  = NULL;
    g_mru_gen[0]  = g_mru_gen[1]  = g_mru_gen[2]  = 0u;
    g_cur_vs_ent = NULL; g_cur_ps_ent = NULL;
    g_in_pbr_pair = 0; g_cur_pbr_fam = 0u;
    __atomic_store_n(&g_consts_dirty, 1, __ATOMIC_RELEASE);
    g_last_sig_valid = 0;
    __atomic_store_n(&g_s8_10_ss_dirty, 1, __ATOMIC_RELEASE);
}

static void pbr_on_view_cb(int view_idx, int is_begin)
{
    (void)view_idx;
    if (is_begin) {
        if (SM5_UNLIKELY(__atomic_load_n(&g_render_tid, __ATOMIC_RELAXED) == 0u))
            __atomic_store_n(&g_render_tid, (uint32_t)GetCurrentThreadId(), __ATOMIC_RELEASE);
        if (SM5_UNLIKELY(__atomic_exchange_n(&g_nrm_need_unbind, 0, __ATOMIC_ACQ_REL) != 0))
            pbr_nrm_unbind_hw_stages();
        g_pbr.stat_views++;
        __atomic_store_n(&g_consts_dirty, 1, __ATOMIC_RELEASE);
        g_last_sig_valid = 0;
        __atomic_store_n(&g_s8_10_ss_dirty, 1, __ATOMIC_RELEASE);
        g_cur_vs_ent = NULL; g_cur_ps_ent = NULL;
        g_hw_nrm[0] = g_hw_nrm[1] = g_hw_nrm[2] = PBR_HW_UNKNOWN;
        g_stage_dirty[0] = g_stage_dirty[1] = g_stage_dirty[2] = 1u;
        g_in_pbr_pair = 0; g_cur_pbr_fam = 0u;
    } else {
        void *rawdev = d3d_hub_rawdev();
        const d3d_hub_orig_t *o = d3d_hub_orig();
        if (sm5_is_valid_ptr(rawdev) && o && o->SetTex) {
            if (g_hw_nrm[0] != PBR_HW_UNKNOWN && g_hw_nrm[0] != NULL) o->SetTex(rawdev, 8u,  NULL);
            if (g_hw_nrm[1] != PBR_HW_UNKNOWN && g_hw_nrm[1] != NULL) o->SetTex(rawdev, 9u,  NULL);
            if (g_hw_nrm[2] != PBR_HW_UNKNOWN && g_hw_nrm[2] != NULL) o->SetTex(rawdev, 10u, NULL);
        }
        g_cur_vs_ent = NULL; g_cur_ps_ent = NULL;
        g_hw_nrm[0] = g_hw_nrm[1] = g_hw_nrm[2] = PBR_HW_UNKNOWN;
        g_stage_dirty[0] = g_stage_dirty[1] = g_stage_dirty[2] = 1u;
        g_in_pbr_pair = 0; g_cur_pbr_fam = 0u;
        __atomic_store_n(&g_consts_dirty, 1, __ATOMIC_RELEASE);
        g_last_sig_valid = 0;
    }
}

/* ---- Parameter Registry ---- */
static const sm5_param_t k_pbr_params[] = {
    { "PBR", "Enable", "SM5GFX_P3_PBR", "Enable PBR Materials",
      "Master boot switch for per-pixel GGX PBR, hemisphere ambient, and companion normal maps",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_pbr.boot_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "PBR", "LiveEnable", "SM5GFX_P3_LIVE", "PBR Live Toggle",
      "Instant A/B runtime toggle for PBR shader pairs",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_pbr.live_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "CharEnable", "SM5GFX_P3_CHAR", "Characters & Cloth PBR",
      "Enable PBR for officers, soldiers, weapons, horses, and cloth",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_pbr.char_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "StageEnable", "SM5GFX_P3_STAGE", "Stage Objects PBR",
      "Enable PBR for castles, bridges, walls, and stage props",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_pbr.stage_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "FoliageEnable", "SM5GFX_P3_FOLIAGE", "Foliage & Billboards PBR",
      "Enable PBR for foliage billboards and scrolling-UV stage objects",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_pbr.foliage_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "TerrainEnable", "SM5GFX_P3_TERRAIN", "Battlefield Terrain PBR",
      "Enable PBR for 3-layer detail terrain, base terrain, and far mountains",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_pbr.terrain_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "DebugView", NULL, "PBR Debug View",
      "Visualize PBR intermediates (final / normal / rough / metal / spec / hemi / shadow / ts_normal)",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.debug_view, 0,
      0.0, 0.0, 7.0, 1.0, NULL, k_pbr_debug_names, PBR_DEBUG_COUNT, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "NormalEnable", "SM5GFX_P3_NRM", "Companion BC5 Normal Maps",
      "Enable cotangent-frame companion BC5 normal maps registered by HD texture engine",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_pbr.nrm_enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },

    /* Light-Set Sync & Stage Fill */
    { "PBR", "LightSetSync", "SM5GFX_P3_LIGHTSET_SYNC", "Light-Set Sync",
      "Auto-reupload lighting constants on character/stage light-set switches",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.lightset_sync, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "CharL1Spec", "SM5GFX_P3_CHAR_L1_SPEC", "Character Fill Specular",
      "Enable secondary GGX specular lobe when native DirLight[1] is active",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.char_l1_spec, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "StageFillStr", "SM5GFX_P3_STAGE_FILL", "Stage Anti-Solar Fill",
      "Synthesized anti-solar sky-bounce fill light for stage/terrain geometry",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_pbr.stage_fill_str, 0,
      0.55, 0.00, 1.50, 0.05, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "FogFillBoost", "SM5GFX_P3_FOG_FILL_BOOST", "Clarity Fill Boost",
      "Additional stage fill scaling driven by active atmospheric clarity factor",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.fog_fill_boost, 0,
      0.30, 0.00, 1.50, 0.05, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "FogAmbComp", "SM5GFX_P3_FOG_AMB_COMP", "Clarity Ambient Lift",
      "Restrained hemisphere ambient lift scaled by atmospheric clarity factor",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.fog_amb_comp, 0,
      0.16, 0.00, 0.60, 0.02, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },

    /* Hemisphere Ambient */
    { "PBR", "HemiStrength", "SM5GFX_P3_HEMI", "Hemisphere Ambient Strength",
      "Master sky/ground hemisphere ambient contrast",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_pbr.hemi_strength, 0,
      0.75, 0.00, 1.50, 0.05, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "HemiSkyLift", "SM5GFX_P3_HEMI_SKY", "Sky Zenith Lift",
      "Upward sky zenith ambient lift factor",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.hemi_sky_lift, 0,
      0.36, 0.00, 1.00, 0.02, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "HemiGndDrop", "SM5GFX_P3_HEMI_GND", "Ground Underside Darken",
      "Downward underside hemisphere darkening factor",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.hemi_gnd_drop, 0,
      0.28, 0.00, 0.85, 0.02, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "HemiGndWarmth", "SM5GFX_P3_HEMI_WARM", "Ground Bounce Warmth",
      "Warm earthy tint applied to ground hemisphere bounce",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.hemi_gnd_warmth, 0,
      0.75, 0.00, 1.00, 0.05, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "HemiSunBounce", "SM5GFX_P3_HEMI_BOUNCE", "Sunlit Ground Bounce",
      "Warm sunlit ground bounce contribution into hemisphere ambient",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.hemi_sun_bounce, 0,
      0.09, 0.00, 0.40, 0.01, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },

    /* GGX Microfacet PBR & IBL */
    { "PBR", "RoughMin", "SM5GFX_P3_ROUGH_MIN", "Min Glossy Roughness",
      "Minimum roughness floor for polished armor and metal trim",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.rough_min, 0,
      0.22, 0.08, 0.80, 0.02, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "RoughMax", "SM5GFX_P3_ROUGH_MAX", "Max Matte Roughness",
      "Maximum roughness ceiling for matte cloth and stone",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.rough_max, 0,
      0.88, 0.25, 0.98, 0.02, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "SpecScale", "SM5GFX_P3_SPEC", "Direct GGX Specular Scale",
      "Direct sun/fill GGX specular highlight multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_pbr.spec_scale, 0,
      0.55, 0.00, 4.00, 0.05, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "IblSpecScale", "SM5GFX_P3_IBL", "Analytical IBL Specular",
      "Analytical sky/ground dome specular reflection intensity",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_pbr.ibl_spec_scale, 0,
      0.50, 0.00, 3.00, 0.05, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "CharMetalMax", "SM5GFX_P3_CHAR_METAL", "Character Max Metallic",
      "Maximum metallic factor for glossy character armor and weapons",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_pbr.char_metal_max, 0,
      0.60, 0.00, 1.00, 0.05, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "StageMetalMax", "SM5GFX_P3_STG_METAL", "Stage Max Metallic",
      "Maximum metallic factor for glossy stage metal and ornament",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.stage_metal_max, 0,
      0.25, 0.00, 1.00, 0.05, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "MetalDiffKeep", "SM5GFX_P3_METAL_KEEP", "Metallic Diffuse Floor",
      "Minimum diffuse albedo retention at metallic=1",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.metal_diff_keep, 0,
      0.58, 0.15, 1.00, 0.02, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "CharRimScale", "SM5GFX_P3_RIM", "Character Backlit Rim",
      "Per-pixel backlit character rim lighting multiplier",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_pbr.char_rim_scale, 0,
      1.00, 0.00, 2.50, 0.05, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "CharDiffWrap", "SM5GFX_P3_CHAR_WRAP", "Character Diffuse Wrap",
      "Subtle diffuse terminator wrap for skin and cloth",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.char_diff_wrap, 0,
      0.04, 0.00, 0.35, 0.01, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "FoliageWrap", "SM5GFX_P3_FOL_WRAP", "Foliage Translucency Wrap",
      "Soft backlit wrap for trees and foliage billboards",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.foliage_wrap, 0,
      0.22, 0.00, 0.80, 0.02, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "TerrainSpecScale", "SM5GFX_P3_TERR_SPEC", "Terrain Specular Scale",
      "GGX specular multiplier on battlefield terrain",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.terrain_spec_scale, 0,
      0.45, 0.00, 3.00, 0.05, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "TerrainRoughMin", "SM5GFX_P3_TERR_RMIN", "Terrain Min Roughness",
      "Minimum roughness on damp stone and road terrain layers",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.terrain_rough_min, 0,
      0.42, 0.15, 0.90, 0.02, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },
    { "PBR", "SpecClampSdr", "SM5GFX_P3_SPEC_CLAMP", "SDR Specular Roll-off Knee",
      "Hue-preserving specular roll-off knee in SDR mode (HDR uses 12.0 automatically)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.spec_clamp_sdr, 0,
      1.35, 0.25, 16.00, 0.05, NULL, NULL, 0, "PBR.Enable", NULL, pbr_on_param_changed },

    /* Companion BC5 Normal Map Knobs */
    { "PBR", "CharNormalStr", "SM5GFX_P3_NRM_CHAR", "Character Normal Strength",
      "Tangent-space normal relief strength for characters, weapons, and horses",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_pbr.char_nrm_str, 0,
      1.00, 0.00, 2.50, 0.05, NULL, NULL, 0, "PBR.NormalEnable", NULL, pbr_on_param_changed },
    { "PBR", "StageNormalStr", "SM5GFX_P3_NRM_STAGE", "Stage Normal Strength",
      "Tangent-space normal relief strength for buildings, castles, and rocks",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_pbr.stage_nrm_str, 0,
      1.15, 0.00, 2.50, 0.05, NULL, NULL, 0, "PBR.NormalEnable", NULL, pbr_on_param_changed },
    { "PBR", "TerrainNormalStr", "SM5GFX_P3_NRM_TERR", "Terrain Normal Strength",
      "Tangent-space normal relief strength for 3-layer detail terrain",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_pbr.terrain_nrm_str, 0,
      1.10, 0.00, 2.50, 0.05, NULL, NULL, 0, "PBR.NormalEnable", NULL, pbr_on_param_changed },
    { "PBR", "FoliageNormalStr", "SM5GFX_P3_NRM_FOL", "Foliage Normal Strength",
      "Tangent-space normal relief strength for foliage billboards",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.foliage_nrm_str, 0,
      0.45, 0.00, 2.00, 0.05, NULL, NULL, 0, "PBR.NormalEnable", NULL, pbr_on_param_changed },
    { "PBR", "NormalRoughCouple", "SM5GFX_P3_NRM_RCOUP", "Normal-Roughness Coupling",
      "Micro-slope roughness boost (Toksvig-style specular anti-aliasing)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.nrm_rough_couple, 0,
      0.18, 0.00, 0.80, 0.02, NULL, NULL, 0, "PBR.NormalEnable", NULL, pbr_on_param_changed },
    { "PBR", "NormalFadeDist", "SM5GFX_P3_NRM_FADE", "Normal Map Fade Distance",
      "World distance where companion normal relief smoothly fades out",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.nrm_fade_dist, 0,
      15000.0, 500.0, 1000000.0, 500.0, NULL, NULL, 0, "PBR.NormalEnable", NULL, pbr_on_param_changed },
    { "PBR", "NormalLodBias", "SM5GFX_P3_NRM_BIAS", "Normal Map LOD Bias",
      "Mipmap LOD bias applied to normal map samplers s8..s10 (shipping default: 0.00)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.nrm_lod_bias, 0,
      0.00, -2.50, 2.00, 0.05, NULL, NULL, 0, "PBR.NormalEnable", NULL, pbr_on_param_changed },
    { "PBR", "NormalSignY", "SM5GFX_P3_NRM_SIGNY", "Normal Tangent-Y Sign",
      "+1.0 = DirectX Y-down normal maps, -1.0 = OpenGL Y-up normal maps",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.nrm_sign_y, 0,
      1.00, -1.00, 1.00, 2.00, NULL, NULL, 0, "PBR.NormalEnable", NULL, pbr_on_param_changed },
    { "PBR", "NormalAmbRelief", "SM5GFX_P3_NRM_AMB", "Ambient Normal Micro-Relief",
      "Directional sky-dome micro-relief inside shadow and ambient areas",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.nrm_amb_relief, 0,
      0.78, 0.00, 2.00, 0.02, NULL, NULL, 0, "PBR.NormalEnable", NULL, pbr_on_param_changed },
    { "PBR", "NormalMicroAo", "SM5GFX_P3_NRM_AO", "Normal Micro-Cavity AO",
      "Crevice self-occlusion derived from tangent-space normal steepness",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_pbr.nrm_micro_ao, 0,
      0.30, 0.00, 1.00, 0.02, NULL, NULL, 0, "PBR.NormalEnable", NULL, pbr_on_param_changed },
};

void gfx_pbr_register_params(void)
{
    sm5_param_register_list(k_pbr_params, SM5_ARRAY_LEN(k_pbr_params));
}

int gfx_pbr_install(void)
{
    d3d_hub_lifecycle_t     lc;
    d3d_hub_shader_sub_t    sh;
    d3d_hub_pair_resolver_t pr;

    if (g_pbr_booted)
        return 1;

    if (!g_pbr.boot_enable) {
        g_pbr.live_enable = 0;
        SM5_LOGI("pbr", "disabled (PBR.Enable=0)");
        return 0;
    }

    if (!d3d_hub_is_active() || !d3d_scene_pipe_is_active()) {
        SM5_LOGI("pbr", "skipped (requires d3d_hub + d3d_scene_pipe)");
        return 0;
    }

    if (!g_va.fixes.dat_shmgr_ptr) {
        SM5_LOGI("pbr", "skipped (dat_shmgr_ptr unavailable in current EXE profile)");
        return 0;
    }

    InitializeCriticalSection(&g_nrm_write_cs);
    __atomic_store_n(&g_nrm_cs_ready, 1, __ATOMIC_RELEASE);
    memset(g_nrm_map, 0, sizeof(g_nrm_map));

    memset(&lc, 0, sizeof(lc));
    lc.name              = "pbr_material";
    lc.on_device_created = pbr_on_device_created;
    lc.on_pre_reset      = pbr_on_pre_reset;
    d3d_hub_reg_lifecycle(&lc);

    memset(&sh, 0, sizeof(sh));
    sh.name          = "pbr_material";
    sh.want_slots    = D3D_SLOT_CREATE_VS | D3D_SLOT_CREATE_PS;
    sh.on_vs_created = pbr_on_vs_created;
    sh.on_ps_created = pbr_on_ps_created;
    d3d_hub_reg_shader(&sh);

    memset(&pr, 0, sizeof(pr));
    pr.name            = "pbr_material";
    pr.resolve_pair    = pbr_resolve_pair;
    pr.on_pair_bound   = pbr_on_pair_bound;
    pr.on_pair_unbound = pbr_on_pair_unbound;
    pr.on_set_tex      = pbr_on_set_tex;
    d3d_hub_reg_pair_resolver(&pr);

    d3d_scene_pipe_reg_view_cb(pbr_on_view_cb);

    g_pbr_booted = 1;
    SM5_LOGI("pbr", "active (%d VS + %d PS SM3.0 pairs, live=%d nrm=%d(c=%.2f s=%.2f t=%.2f bias=%.2f) "
             "hemi=%.2f(sky=%.2f gnd=%.2f bnc=%.2f) spec=%.2f ibl=%.2f metal=%.2f/%.2f lsync=%d sfill=%.2f)",
             GFX_PBR_VS_COUNT, GFX_PBR_PS_COUNT,
             g_pbr.live_enable, g_pbr.nrm_enable,
             (double)g_pbr.char_nrm_str, (double)g_pbr.stage_nrm_str,
             (double)g_pbr.terrain_nrm_str, (double)g_pbr.nrm_lod_bias,
             (double)g_pbr.hemi_strength, (double)g_pbr.hemi_sky_lift,
             (double)g_pbr.hemi_gnd_drop, (double)g_pbr.hemi_sun_bounce,
             (double)g_pbr.spec_scale, (double)g_pbr.ibl_spec_scale,
             (double)g_pbr.char_metal_max, (double)g_pbr.stage_metal_max,
             g_pbr.lightset_sync, (double)g_pbr.stage_fill_str);
    return 1;
}

void gfx_pbr_shutdown(int proc_term)
{
    if (!g_pbr_booted)
        return;

    if (!proc_term) {
        pbr_nrm_unbind_hw_stages();
        pbr_release_all_shaders("shutdown");
        if (__atomic_exchange_n(&g_nrm_cs_ready, 0, __ATOMIC_ACQ_REL)) {
            DeleteCriticalSection(&g_nrm_write_cs);
        }
    }
    g_pbr_booted = 0;
}

int gfx_pbr_is_active(void)
{
    return (g_pbr_booted && g_pbr.live_enable) ? 1 : 0;
}
