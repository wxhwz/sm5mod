/* ============================================================================
 * audio_combat_mix.c - Battle SFX Multi-Profile, Live dB Mixer & Extended
 *                      Bank/SE Routing Engine
 *
 * Verified on TW SM5_clean_fix7.exe (IDA Pro read-only audit + CE live dumps):
 *   - A-H1: va_load_bank_hdr_call / va_load_bank_dat_call (RG_Sound_LoadBankRange_S215)
 *   - A-H2: dat_audio_master_cap (0.78 -> 1.0) & dat_audio_bgm_base (0.563f -> 0.398f)
 *           synced directly into audio_volume via aud_volume_set_combat_mix_overrides()
 *   - A-H3: va_emit_hit_call (player melee hits -> 2D) & fn_se_get_3d_dist (3D min_dist)
 *   - A-H4: va_hit_rand_vol_chk & va_act_rand_vol_chk (skip -3 dB random dip)
 *   - A-H5: fn_se_resolve_slot (Generic Extended SE Router) + 245+ Action-SE table
 *   - A-H6: fn_se_play_2d & fn_se_play_3d (live per-category dB mixer, guard near-2D,
 *           2-frame hit anti-clipping dedup, CE live control block "SM5PORT_AUDIO1")
 *
 * XMM Liveness (audited):
 *   MSVC LTCG keeps f_volume live in xmm1 inside PlaySE_R167 and PlaySE3D_R312
 *   across ResolveSeIdToPortSlot -> Get3DDistanceLimits. Therefore the 4 detours
 *   (get_3d_dist, resolve_ext_se, play_se_2d, play_se_3d) save/restore xmm0..xmm7.
 *   A-H1 (load_bank) and A-H3a (emit_hit) have 0 live XMM conflict.
 * ============================================================================ */
#include "audio/audio_combat_mix.h"
#include "audio/audio_volume.h"
#include "vfs/vfs_portpak.h"
#include "sm5_va.h"
#include "sm5_exe_detect.h"
#include "sm5_hook.h"
#include "sm5_param.h"
#include "sm5_log.h"
#include <math.h>
#include <string.h>

/* ---- Virtual ID layout (matches audio_sfx.portpak / build_audio_sfx.py) ---- */
#define CMIX_VID_PS3_B3_HDR   3500u
#define CMIX_VID_PS3_B5_HDR   3501u
#define CMIX_VID_PS3_B5_DAT   3502u
#define CMIX_VID_PS3_B10_HDR  3503u
#define CMIX_VID_PS3_B3_DAT   3504u

#define CMIX_VID_PS2_B3_HDR   3520u
#define CMIX_VID_PS2_B3_DAT   3521u
#define CMIX_VID_PS2_B5_HDR   3522u
#define CMIX_VID_PS2_B5_DAT   3523u
#define CMIX_VID_PS2_B10_HDR  3524u
#define CMIX_VID_PS2_B10_DAT  3525u

#define CMIX_MAX_BANK_OVERRIDES 16
#define CMIX_MAX_SE_RANGES      16
#define CMIX_STOCK_ACTION_CNT   245u
#define CMIX_MAX_ACTION_CNT     255u

/* ---- Native CSEManager Play Request Structs ---- */
#pragma pack(push, 1)
typedef struct cmix_se_play_req2d_s {
    int32_t  n_se_id;        /* +0x00 */
    float    f_volume;       /* +0x04 */
    int32_t  n_priority_08;  /* +0x08 */
    float    f_pitch;        /* +0x0C */
    uint32_t n_flags_10;     /* +0x10 */
    void    *pp_out_handle;  /* +0x14 */
    float    f_pan;          /* +0x18 */
} cmix_se_play_req2d_t;

typedef struct cmix_se_play_req3d_s {
    int32_t  n_se_id;        /* +0x00 */
    float    f_volume;       /* +0x04 */
    int32_t  n_priority_08;  /* +0x08 */
    float    f_pitch;        /* +0x0C */
    uint32_t n_flags_10;     /* +0x10 */
    void    *pp_out_handle;  /* +0x14 */
    float    v_pos_18[4];    /* +0x18 (world space; subtract CSoundManager+0x04..+0x0C) */
} cmix_se_play_req3d_t;
#pragma pack(pop)
_Static_assert(sizeof(cmix_se_play_req2d_t) == 28, "cmix_se_play_req2d_t size mismatch");
_Static_assert(sizeof(cmix_se_play_req3d_t) == 40, "cmix_se_play_req3d_t size mismatch");

/* ---- Live Tunable Control Block (Magic "SM5PORT_AUDIO1\0\0", CE + Overlay synced) ---- */
#pragma pack(push, 1)
typedef struct cmix_live_cfg_s {
    char     magic[16];             /* +0x00: "SM5PORT_AUDIO1\0\0" */
    uint32_t version;               /* +0x10: 1 */
    uint32_t hooks_installed;       /* +0x14: 1 if installed */
    int32_t  active_profile;        /* +0x18: 0=Vanilla, 1=PS3, 2=PS2 */
    int32_t  master_enable;         /* +0x1C: 1=live mix/filter active, 0=passthrough */
    int32_t  hit_near_field;        /* +0x20: 0=vanilla 3D, 1=player 2D, 2=3D near */
    int32_t  hit_anti_clip;         /* +0x24: 1=2-frame dedup on PlayHitSE2D, 0=vanilla */
    int32_t  hit_no_rand_vol;       /* +0x28: 1=skip -3 dB random dip on PlayHitSE */
    int32_t  guard_no_rand_vol;     /* +0x2C: 1=skip -3 dB random dip on Guard SE 17..26 */
    int32_t  guard_near_2d;         /* +0x30: 1=promote Guard SE 17..26 within guard_min_dist to 2D */
    float    hit_melee_db;          /* +0x34: SE 27..43 dB */
    float    guard_sfx_db;          /* +0x38: SE 17..26 dB */
    float    prop_hit_db;           /* +0x3C: SE 282..285 dB */
    float    swing_sfx_db;          /* +0x40: SE 100..166 dB */
    float    foot_hoof_db;          /* +0x44: SE 167..230 dB */
    float    gate_gimmick_db;       /* +0x48: SE 260..281, 286..298 dB */
    float    other_combat_db;       /* +0x4C: SE 44..99, 231..259, 1362..1363 dB */
    float    hit_min_dist;          /* +0x50: SE 27..43 in 3D mode */
    float    guard_min_dist;        /* +0x54: SE 17..26 3D min_dist / near-2D radius */
    float    prop_min_dist;         /* +0x58: SE 282..285 3D min_dist */
    /* Live Diagnostics / CE SE Monitor */
    uint32_t last_any_se_id;        /* +0x5C */
    float    last_any_vol_in;       /* +0x60 */
    float    last_any_vol_out;      /* +0x64 */
    uint32_t last_any_is_3d;        /* +0x68: 0=2D, 1=3D, 2=3D->2D Guard promoted */
    uint32_t last_hit_se_id;        /* +0x6C */
    float    last_hit_vol_out;      /* +0x70 */
    uint32_t last_guard_se_id;      /* +0x74 */
    float    last_guard_vol_out;    /* +0x78 */
    uint32_t guard_promoted_2d_cnt; /* +0x7C */
    uint32_t total_se_played_cnt;   /* +0x80 */
} cmix_live_cfg_t;
#pragma pack(pop)
_Static_assert(sizeof(cmix_live_cfg_t) == 0x84, "cmix_live_cfg_t size mismatch");
_Static_assert(offsetof(cmix_live_cfg_t, master_enable) == 0x1C, "master_enable offset");
_Static_assert(offsetof(cmix_live_cfg_t, hit_no_rand_vol) == 0x28, "hit_no_rand_vol offset");
_Static_assert(offsetof(cmix_live_cfg_t, guard_no_rand_vol) == 0x2C, "guard_no_rand_vol offset");

cmix_live_cfg_t g_cmix_live = {
    { 'S','M','5','P','O','R','T','_','A','U','D','I','O','1','\0','\0' },
    1u, 0u, 0, 1,
    1, 1, 1, 1, 1,
    -3.0f, 6.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
    800.0f, 600.0f, 500.0f,
    0u, 0.0f, 0.0f, 0u,
    0u, 0.0f, 0u, 0.0f, 0u, 0u
};

/* ---- INI / Overlay Menu Parameters ---- */
typedef struct cmix_ini_cfg_s {
    int   profile;              /* 0=Vanilla, 1=PS3 Empires, 2=PS2 Special */
    int   sync_ps3_mix;         /* 1 = 0.78->1.00 master cap, 0.563->0.398 BGM base */
    int   hit_near_field;       /* 0=vanilla 3D, 1=player 2D, 2=3D min_dist */
    int   hit_anti_clip;        /* 1 = 2-frame crowd anti-clip dedup */
    int   hit_no_rand_vol;      /* -1=auto, 0=off, 1=on */
    int   guard_no_rand_vol;    /* -1=auto, 0=off, 1=on */
    int   guard_near_2d;        /* 1 = promote nearby guard SE 17..26 to 2D */
    int   hit_boost_db;         /* legacy additive integer boost */
    float hit_melee_db;         /* >500 = auto per profile (-3 PS2, +2 PS3, 0 Vanilla) */
    float guard_sfx_db;         /* >500 = auto per profile (+6 PS2, +4 PS3, 0 Vanilla) */
    float prop_hit_db;
    float swing_sfx_db;
    float foot_hoof_db;
    float gate_gimmick_db;
    float other_combat_db;
    float hit_min_dist;
    float guard_min_dist;
    float prop_min_dist;
} cmix_ini_cfg_t;

static cmix_ini_cfg_t g_ini = {
    2, 1, 1, 1, -1, -1, 1, 0,
    999.0f, 999.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
    800.0f, 600.0f, 500.0f
};

/* ---- Generic Registration Tables ---- */
typedef struct cmix_bank_reg_s {
    uint32_t bank_idx;
    uint32_t hdr_vid;
    uint32_t dat_vid;
} cmix_bank_reg_t;

typedef struct cmix_se_reg_s {
    uint32_t               se_start;
    uint32_t               se_end;
    aud_cmix_se_resolve_fn cb;
} cmix_se_reg_t;

static cmix_bank_reg_t g_bank_regs[CMIX_MAX_BANK_OVERRIDES];
static int             g_bank_reg_count = 0;

static cmix_se_reg_t   g_se_regs[CMIX_MAX_SE_RANGES];
static int             g_se_reg_count = 0;
uint32_t               g_cmix_ext_se_min = 0xFFFFFFFFu;
uint32_t               g_cmix_ext_se_max = 0u;

static uint32_t        g_action_se_tbl[CMIX_MAX_ACTION_CNT];
static uint32_t        g_action_se_max_idx = CMIX_STOCK_ACTION_CNT - 1u;
static int             g_action_se_custom_count = 0;
static int             g_require_bank3_ext = 0;

static int             g_active_profile = 0;
static int             g_installed      = 0;

/* ---- Diagnostics ---- */
static volatile LONG g_stat_bank_overrides   = 0;
static volatile LONG g_stat_player_hits_2d   = 0;
static volatile LONG g_stat_dist3d_boosts    = 0;
static volatile LONG g_stat_ext_se_resolves  = 0;

/* ---- Runtime VAs & Trampolines Referenced by Assembly Stubs (0 hardcoded VAs) ---- */
typedef void *(__cdecl *fn_get_entry_with_init_t)(uint32_t entry_id, void *p_block, uint32_t off, uint32_t sz);

uintptr_t g_cmix_orig_get_entry       = 0;
uintptr_t g_cmix_orig_apply_curve     = 0;
uintptr_t g_cmix_fn_play_hit_se       = 0;
uintptr_t g_cmix_va_battle_snd_ptr    = 0;
uintptr_t g_cmix_va_lcg_rand_ptr      = 0;
uintptr_t g_cmix_va_hit_do_rand       = 0;
uintptr_t g_cmix_va_hit_skip_rand     = 0;
uintptr_t g_cmix_va_act_do_rand       = 0;
uintptr_t g_cmix_va_act_skip_rand     = 0;
void     *g_cmix_tramp_get_3d_dist    = NULL;
void     *g_cmix_tramp_resolve_se     = NULL;
void     *g_cmix_tramp_play_se_2d     = NULL;
void     *g_cmix_tramp_play_se_3d     = NULL;

/* ---- Per-category cached powf(10, db/20) ---- */
typedef struct cmix_db_cache_s {
    float db;
    float lin;
} cmix_db_cache_t;
static cmix_db_cache_t g_db_cache[7] = {
    { 0.0f, 1.0f }, { 0.0f, 1.0f }, { 0.0f, 1.0f }, { 0.0f, 1.0f },
    { 0.0f, 1.0f }, { 0.0f, 1.0f }, { 0.0f, 1.0f }
};

/* ---- Assembly Stubs ---- */
extern void cmix_stub_load_bank_hdr(void);
extern void cmix_stub_load_bank_dat(void);
extern void cmix_stub_emit_hit_call(void);
extern void cmix_stub_get_3d_dist(void);
extern void cmix_stub_resolve_ext_se(void);
extern void cmix_stub_hit_rand_vol(void);
extern void cmix_stub_act_rand_vol(void);
extern void cmix_stub_play_se_2d(void);
extern void cmix_stub_play_se_3d(void);

/* ---- Live Config Sync (INI + Overlay Menu -> g_cmix_live) ---- */
static void sync_live_cfg_from_ini(int resolved)
{
    g_cmix_live.active_profile = resolved;
    g_cmix_live.master_enable  = 1;
    g_cmix_live.hit_near_field = g_ini.hit_near_field;
    g_cmix_live.hit_anti_clip  = g_ini.hit_anti_clip ? 1 : 0;

    if (g_ini.hit_no_rand_vol >= 0) {
        g_cmix_live.hit_no_rand_vol = g_ini.hit_no_rand_vol ? 1 : 0;
    } else {
        g_cmix_live.hit_no_rand_vol = (resolved == 2) ? 1 : 0;
    }

    if (g_ini.guard_no_rand_vol >= 0) {
        g_cmix_live.guard_no_rand_vol = g_ini.guard_no_rand_vol ? 1 : 0;
    } else {
        g_cmix_live.guard_no_rand_vol = (resolved >= 1) ? 1 : 0;
    }

    g_cmix_live.guard_near_2d = g_ini.guard_near_2d ? 1 : 0;

    if (g_ini.hit_melee_db > 500.0f) {
        float base = (resolved == 2) ? -3.0f : ((resolved == 1) ? 2.0f : 0.0f);
        g_cmix_live.hit_melee_db = base + (float)g_ini.hit_boost_db;
    } else {
        g_cmix_live.hit_melee_db = g_ini.hit_melee_db + (float)g_ini.hit_boost_db;
    }

    if (g_ini.guard_sfx_db > 500.0f) {
        g_cmix_live.guard_sfx_db = (resolved == 2) ? 6.0f : ((resolved == 1) ? 4.0f : 0.0f);
    } else {
        g_cmix_live.guard_sfx_db = g_ini.guard_sfx_db;
    }

    g_cmix_live.prop_hit_db     = g_ini.prop_hit_db;
    g_cmix_live.swing_sfx_db    = g_ini.swing_sfx_db;
    g_cmix_live.foot_hoof_db    = g_ini.foot_hoof_db;
    g_cmix_live.gate_gimmick_db = g_ini.gate_gimmick_db;
    g_cmix_live.other_combat_db = g_ini.other_combat_db;
    g_cmix_live.hit_min_dist    = g_ini.hit_min_dist;
    g_cmix_live.guard_min_dist  = g_ini.guard_min_dist;
    g_cmix_live.prop_min_dist   = g_ini.prop_min_dist;
}

static void on_live_param_changed(const sm5_param_t *p)
{
    (void)p;
    sync_live_cfg_from_ini(g_active_profile);
}

static const char *const k_profile_names[] = {
    "Vanilla PC", "PS3 Empires", "PS2 Special"
};
static const char *const k_nearfield_names[] = {
    "Vanilla 3D", "Player 2D", "3D Near"
};

static const char *const k_hit_norand_names[] = { "Auto (PS2)", "Vanilla", "Skip Dip" };
static const char *const k_grd_norand_names[] = { "Auto (PS2/PS3)", "Vanilla", "Skip Dip" };
static const int         k_tri_auto_vals[]    = { -1, 0, 1 };

static const sm5_param_t k_cmix_params[] = {
    { "Audio", "BattleSfxProfile", "SM5PORT_SFX_PROFILE", "Battle SFX Profile",
      "0=Vanilla PC, 1=PS3 Empires, 2=PS2 Special",
      SM5_PARAM_ENUM, SM5_APPLY_RESTART, SM5_PF_NONE, &g_ini.profile, 0,
      2, 0, 2, 1, NULL, k_profile_names, 3, NULL, NULL, NULL },
    { "Audio", "SyncPs3MixBalance", NULL, "Console Mix Balance",
      "Master cap 0.78->1.00 & BGM base 0.563->0.398 (-8 dB)",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_ini.sync_ps3_mix, 0,
      1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Audio", "HitSfxNearField", NULL, "Hit SFX Near-Field Mode",
      "0=Vanilla 3D, 1=Player hits 2D, 2=Boost 3D min_dist",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ini.hit_near_field, 0,
      1, 0, 2, 1, NULL, k_nearfield_names, 3, NULL, NULL, on_live_param_changed },
    { "Audio", "HitSfxAntiClip", NULL, "Hit SFX Crowd Anti-Clip",
      "Enable 2-frame (33 ms) dedup on 2D melee hits",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ini.hit_anti_clip, 0,
      1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, on_live_param_changed },
    { "Audio", "HitSfxNoRandVol", NULL, "Disable Hit Random -3dB Dip",
      "-1=Auto (PS2 on), 0=Vanilla, 1=Skip random dip",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ini.hit_no_rand_vol, 0,
      -1, -1, 1, 1, NULL, k_hit_norand_names, 3, NULL, NULL, on_live_param_changed, k_tri_auto_vals },
    { "Audio", "GuardSfxNoRandVol", NULL, "Disable Guard Random -3dB Dip",
      "-1=Auto (PS2/PS3 on), 0=Vanilla, 1=Skip random dip",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ini.guard_no_rand_vol, 0,
      -1, -1, 1, 1, NULL, k_grd_norand_names, 3, NULL, NULL, on_live_param_changed, k_tri_auto_vals },
    { "Audio", "GuardSfxNear2D", NULL, "Guard SFX Near-2D Promotion",
      "Promote Guard/Parry SE 17..26 within GuardMinDist to 2D",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ini.guard_near_2d, 0,
      1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, on_live_param_changed },
    { "Audio", "HitSfxBoostDb", NULL, "Hit SFX Extra Boost (dB)",
      "Additive integer dB boost on melee hit SE 27..43",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ini.hit_boost_db, 0,
      0, -24, 12, 1, NULL, NULL, 0, NULL, NULL, on_live_param_changed },
    { "Audio", "HitMeleeDb", NULL, "Melee Hit Gain (dB)",
      "SE 27..43 gain in dB (>500 = profile auto)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ini.hit_melee_db, 0,
      999.0, -48.0, 999.0, 0.5, NULL, NULL, 0, NULL, NULL, on_live_param_changed },
    { "Audio", "GuardSfxDb", NULL, "Guard/Parry Gain (dB)",
      "SE 17..26 gain in dB (>500 = profile auto)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ini.guard_sfx_db, 0,
      999.0, -48.0, 999.0, 0.5, NULL, NULL, 0, NULL, NULL, on_live_param_changed },
    { "Audio", "PropHitDb", NULL, "Prop/Crate/Horse Hit Gain (dB)",
      "SE 282..285 gain in dB",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ini.prop_hit_db, 0,
      0.0, -48.0, 24.0, 0.5, NULL, NULL, 0, NULL, NULL, on_live_param_changed },
    { "Audio", "SwingSfxDb", NULL, "Weapon Swing Gain (dB)",
      "SE 100..166 gain in dB",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ini.swing_sfx_db, 0,
      0.0, -48.0, 24.0, 0.5, NULL, NULL, 0, NULL, NULL, on_live_param_changed },
    { "Audio", "FootHoofDb", NULL, "Footstep & Hoof Gain (dB)",
      "SE 167..230 gain in dB",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ini.foot_hoof_db, 0,
      0.0, -48.0, 24.0, 0.5, NULL, NULL, 0, NULL, NULL, on_live_param_changed },
    { "Audio", "GateGimmickDb", NULL, "Gate & Gimmick Gain (dB)",
      "SE 260..281, 286..298 gain in dB",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ini.gate_gimmick_db, 0,
      0.0, -48.0, 24.0, 0.5, NULL, NULL, 0, NULL, NULL, on_live_param_changed },
    { "Audio", "OtherCombatDb", NULL, "Other Combat SFX Gain (dB)",
      "SE 44..99, 231..259, 1362..1363 gain in dB",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ini.other_combat_db, 0,
      0.0, -48.0, 24.0, 0.5, NULL, NULL, 0, NULL, NULL, on_live_param_changed },
    { "Audio", "HitMinDist", NULL, "Melee Hit 3D Min Distance",
      "Minimum 3D attenuation distance for SE 27..43 (mode 2)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ini.hit_min_dist, 0,
      800.0, 0.0, 5000.0, 50.0, NULL, NULL, 0, NULL, NULL, on_live_param_changed },
    { "Audio", "GuardMinDist", NULL, "Guard Near-2D / 3D Radius",
      "Radius for guard near-2D promotion & 3D min_dist",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ini.guard_min_dist, 0,
      600.0, 0.0, 5000.0, 50.0, NULL, NULL, 0, NULL, NULL, on_live_param_changed },
    { "Audio", "PropMinDist", NULL, "Prop Hit 3D Min Distance",
      "Minimum 3D attenuation distance for SE 282..285",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_ini.prop_min_dist, 0,
      500.0, 0.0, 5000.0, 50.0, NULL, NULL, 0, NULL, NULL, on_live_param_changed },
};

void aud_combat_mix_register_params(void)
{
    sm5_param_register_list(k_cmix_params, SM5_ARRAY_LEN(k_cmix_params));
}

/* ---- Generic Registration APIs ---- */
int aud_combat_mix_register_bank_override(uint32_t bank_idx,
                                          uint32_t hdr_vid,
                                          uint32_t dat_vid)
{
    int i;
    for (i = 0; i < g_bank_reg_count; ++i) {
        if (g_bank_regs[i].bank_idx == bank_idx) {
            g_bank_regs[i].hdr_vid = hdr_vid;
            g_bank_regs[i].dat_vid = dat_vid;
            return 1;
        }
    }
    if (g_bank_reg_count >= CMIX_MAX_BANK_OVERRIDES) return 0;
    g_bank_regs[g_bank_reg_count].bank_idx = bank_idx;
    g_bank_regs[g_bank_reg_count].hdr_vid  = hdr_vid;
    g_bank_regs[g_bank_reg_count].dat_vid  = dat_vid;
    g_bank_reg_count++;
    return 1;
}

int aud_combat_mix_register_se_range(uint32_t se_start,
                                     uint32_t se_end,
                                     aud_cmix_se_resolve_fn cb)
{
    if (!cb || se_end < se_start || g_se_reg_count >= CMIX_MAX_SE_RANGES) return 0;
    g_se_regs[g_se_reg_count].se_start = se_start;
    g_se_regs[g_se_reg_count].se_end   = se_end;
    g_se_regs[g_se_reg_count].cb       = cb;
    g_se_reg_count++;
    if (se_start < g_cmix_ext_se_min) g_cmix_ext_se_min = se_start;
    if (se_end   > g_cmix_ext_se_max) g_cmix_ext_se_max = se_end;
    return 1;
}

int aud_combat_mix_register_action_se(uint32_t action_idx, uint32_t se_id)
{
    if (action_idx < CMIX_STOCK_ACTION_CNT || action_idx >= CMIX_MAX_ACTION_CNT) return 0;
    if (g_action_se_tbl[action_idx] == 0u) g_action_se_custom_count++;
    g_action_se_tbl[action_idx] = se_id;
    if (action_idx > g_action_se_max_idx) g_action_se_max_idx = action_idx;
    return 1;
}

void aud_combat_mix_require_bank3_ext(void)
{
    g_require_bank3_ext = 1;
}

int aud_combat_mix_get_active_profile(void)
{
    return g_active_profile;
}

/* ---- C Helpers ---- */
static float cmix_db_to_lin_cached(int cat_idx, float db)
{
    cmix_db_cache_t *c;
    if (db == 0.0f) return 1.0f;
    if (db < -48.0f) db = -48.0f;
    if (db > 24.0f)  db = 24.0f;
    c = &g_db_cache[cat_idx];
    if (c->db != db) {
        c->lin = powf(10.0f, db * 0.05f);
        c->db  = db;
    }
    return c->lin;
}

static float cmix_gain_for_se(uint32_t se_id, int *out_cat)
{
    int cat = -1;
    float db = 0.0f;
    if (se_id >= 17u && se_id <= 26u) {
        cat = 0; db = g_cmix_live.guard_sfx_db;
    } else if (se_id >= 27u && se_id <= 43u) {
        cat = 1; db = g_cmix_live.hit_melee_db;
    } else if (se_id >= 282u && se_id <= 285u) {
        cat = 2; db = g_cmix_live.prop_hit_db;
    } else if (se_id >= 100u && se_id <= 166u) {
        cat = 3; db = g_cmix_live.swing_sfx_db;
    } else if (se_id >= 167u && se_id <= 230u) {
        cat = 4; db = g_cmix_live.foot_hoof_db;
    } else if ((se_id >= 260u && se_id <= 281u) || (se_id >= 286u && se_id <= 298u)) {
        cat = 5; db = g_cmix_live.gate_gimmick_db;
    } else if ((se_id >= 44u && se_id <= 99u) || (se_id >= 231u && se_id <= 259u) ||
               (se_id >= 1362u && se_id <= 1363u)) {
        cat = 6; db = g_cmix_live.other_combat_db;
    }
    if (out_cat) *out_cat = cat;
    if (cat < 0) return 1.0f;
    return cmix_db_to_lin_cached(cat, db);
}

static uint32_t cmix_resolve_bank_vid(uint32_t bank_idx, int is_data)
{
    int i;
    for (i = 0; i < g_bank_reg_count; ++i) {
        if (g_bank_regs[i].bank_idx == bank_idx) {
            return is_data ? g_bank_regs[i].dat_vid : g_bank_regs[i].hdr_vid;
        }
    }
    if (g_active_profile == 0) {
        if (bank_idx == 3u && g_require_bank3_ext) {
            return is_data ? CMIX_VID_PS3_B3_DAT : CMIX_VID_PS3_B3_HDR;
        }
        return 0u;
    }
    if (g_active_profile == 1) {
        if (bank_idx == 3u)  return is_data ? CMIX_VID_PS3_B3_DAT : CMIX_VID_PS3_B3_HDR;
        if (bank_idx == 5u)  return is_data ? CMIX_VID_PS3_B5_DAT : CMIX_VID_PS3_B5_HDR;
        if (bank_idx == 10u) return is_data ? 0u : CMIX_VID_PS3_B10_HDR;
    } else if (g_active_profile == 2) {
        if (bank_idx == 3u)  return is_data ? CMIX_VID_PS2_B3_DAT : CMIX_VID_PS2_B3_HDR;
        if (bank_idx == 5u) {
            if (!is_data) return CMIX_VID_PS2_B5_HDR;
            return vfs_portpak_has_entry(CMIX_VID_PS2_B5_DAT, NULL)
                       ? CMIX_VID_PS2_B5_DAT
                       : CMIX_VID_PS3_B5_DAT;
        }
        if (bank_idx == 10u) return is_data ? CMIX_VID_PS2_B10_DAT : CMIX_VID_PS2_B10_HDR;
    }
    return 0u;
}

void *__cdecl __attribute__((used)) cmix_c_load_bank_hdr(uint32_t bank_idx, uint32_t stock_off,
                                                         uint32_t stock_sz, uint32_t *out_sz)
{
    fn_get_entry_with_init_t fn = (fn_get_entry_with_init_t)g_cmix_orig_get_entry;
    uint32_t vid = cmix_resolve_bank_vid(bank_idx, 0);
    uint32_t vsz = 0;
    void *ptr = NULL;
    uint32_t actual_sz = stock_sz;

    if (vid != 0u && vfs_portpak_has_entry(vid, &vsz) && vsz >= 20u) {
        ptr = fn(vid, NULL, 0u, 0u);
        if (ptr) {
            actual_sz = vsz;
            InterlockedIncrement(&g_stat_bank_overrides);
            SM5_LOGD("cmix", "Bank %u _HBW -> VID %u (%u B, profile=%d)",
                     bank_idx, vid, vsz, g_active_profile);
        }
    }
    if (!ptr) {
        ptr = fn(2u, NULL, stock_off, stock_sz);
        actual_sz = stock_sz;
    }
    if (out_sz) *out_sz = actual_sz;
    return ptr;
}

void *__cdecl __attribute__((used)) cmix_c_load_bank_dat(uint32_t bank_idx, uint32_t stock_off,
                                                         uint32_t stock_sz, uint32_t *out_sz)
{
    fn_get_entry_with_init_t fn = (fn_get_entry_with_init_t)g_cmix_orig_get_entry;
    uint32_t vid = cmix_resolve_bank_vid(bank_idx, 1);
    uint32_t vsz = 0;
    void *ptr = NULL;
    uint32_t actual_sz = stock_sz;

    if (vid != 0u && vfs_portpak_has_entry(vid, &vsz) && vsz >= 12u) {
        ptr = fn(vid, NULL, 0u, 0u);
        if (ptr) {
            actual_sz = vsz;
            InterlockedIncrement(&g_stat_bank_overrides);
            SM5_LOGD("cmix", "Bank %u _DBW -> VID %u (%u B, profile=%d)",
                     bank_idx, vid, vsz, g_active_profile);
        }
    }
    if (!ptr) {
        ptr = fn(2u, NULL, stock_off, stock_sz);
        actual_sz = stock_sz;
    }
    if (out_sz) *out_sz = actual_sz;
    return ptr;
}

static int cmix_is_player_actor(const uint8_t *actor)
{
    uint32_t actor_type = 0;
    if (!sm5_is_valid_ptr(actor)) return 0;
    if ((actor[0xE8] & 3u) != 0u) return 1;
    memcpy(&actor_type, actor + 0x158, sizeof(actor_type));
    if (actor_type == 15u) {
        const uint8_t *rider = NULL;
        memcpy(&rider, actor + 0x2F8, sizeof(rider));
        if (sm5_is_valid_ptr(rider) && (rider[0xE8] & 3u) != 0u) return 1;
    }
    return 0;
}

const uint8_t *__cdecl __attribute__((used)) cmix_c_resolve_hit_selector(
        uint32_t *io_effect_id, const uint8_t *p_victim, const uint8_t *p_recv_atk)
{
    const uint8_t *p_attacker = NULL;
    uint32_t mat;
    if (!io_effect_id || *io_effect_id > 20u || !sm5_is_valid_ptr(p_victim) || !sm5_is_valid_ptr(p_recv_atk))
        return NULL;
    if (!g_cmix_live.master_enable || g_cmix_live.hit_near_field != 1) return NULL;
    if (cmix_is_player_actor(p_victim)) return NULL;

    memcpy(&p_attacker, p_recv_atk + 0x08, sizeof(p_attacker));
    if (!cmix_is_player_actor(p_attacker)) return NULL;

    mat = (uint32_t)p_victim[0x0A] - 67u;
    if (mat <= 4u) {
        *io_effect_id = 17u;
    }
    InterlockedIncrement(&g_stat_player_hits_2d);
    return p_attacker;
}

void __cdecl __attribute__((used)) cmix_c_adjust_3d_dist(uint32_t se_id, float *p_out)
{
    int is_melee_hit, is_prop_hit, is_guard;
    if (!p_out || !g_cmix_live.master_enable) return;
    is_melee_hit = (se_id >= 27u && se_id <= 43u);
    is_prop_hit  = (se_id >= 282u && se_id <= 285u);
    is_guard     = (se_id >= 17u && se_id <= 26u);

    if (is_melee_hit && g_cmix_live.hit_near_field == 2 && g_cmix_live.hit_min_dist > 0.0f) {
        if (p_out[0] < g_cmix_live.hit_min_dist) p_out[0] = g_cmix_live.hit_min_dist;
        InterlockedIncrement(&g_stat_dist3d_boosts);
    } else if (is_prop_hit && g_cmix_live.hit_near_field >= 1 && g_cmix_live.prop_min_dist > 0.0f) {
        if (p_out[0] < g_cmix_live.prop_min_dist) p_out[0] = g_cmix_live.prop_min_dist;
        InterlockedIncrement(&g_stat_dist3d_boosts);
    } else if (is_guard && g_cmix_live.guard_min_dist > 0.0f) {
        if (p_out[0] < g_cmix_live.guard_min_dist) p_out[0] = g_cmix_live.guard_min_dist;
        InterlockedIncrement(&g_stat_dist3d_boosts);
    }
}

void __cdecl __attribute__((used)) cmix_c_filter_play_se_2d(cmix_se_play_req2d_t *req)
{
    uint32_t se_id;
    float vol_in, vol_out;
    if (!req || req->n_se_id < 0) return;
    se_id   = (uint32_t)req->n_se_id;
    vol_in  = req->f_volume;
    vol_out = vol_in;

    if (g_cmix_live.master_enable) {
        int cat = -1;
        float gain = cmix_gain_for_se(se_id, &cat);
        if (gain != 1.0f) {
            vol_out = vol_in * gain;
            req->f_volume = vol_out;
        }
        if (se_id >= 27u && se_id <= 43u && g_cmix_live.hit_anti_clip) {
            req->n_flags_10 = 0u;
        }
    }

    g_cmix_live.last_any_se_id   = se_id;
    g_cmix_live.last_any_vol_in  = vol_in;
    g_cmix_live.last_any_vol_out = vol_out;
    g_cmix_live.last_any_is_3d   = 0u;
    g_cmix_live.total_se_played_cnt++;
    if (se_id >= 27u && se_id <= 43u) {
        g_cmix_live.last_hit_se_id   = se_id;
        g_cmix_live.last_hit_vol_out = vol_out;
    } else if (se_id >= 17u && se_id <= 26u) {
        g_cmix_live.last_guard_se_id   = se_id;
        g_cmix_live.last_guard_vol_out = vol_out;
    }
}

int __cdecl __attribute__((used)) cmix_c_filter_play_se_3d(
        const void *p_se_mgr, cmix_se_play_req3d_t *req, cmix_se_play_req2d_t *out_req2d)
{
    uint32_t se_id;
    float vol_in, vol_out;
    int promote_2d = 0;
    (void)p_se_mgr;
    if (!req || req->n_se_id < 0) return 0;
    se_id   = (uint32_t)req->n_se_id;
    vol_in  = req->f_volume;
    vol_out = vol_in;

    if (g_cmix_live.master_enable) {
        int cat = -1;
        float gain = cmix_gain_for_se(se_id, &cat);
        if (gain != 1.0f) {
            vol_out = vol_in * gain;
            req->f_volume = vol_out;
        }
        if (se_id >= 17u && se_id <= 26u && g_cmix_live.guard_near_2d &&
            g_cmix_live.guard_min_dist > 0.0f && out_req2d) {
            float dx = req->v_pos_18[0];
            float dy = req->v_pos_18[1];
            float dz = req->v_pos_18[2];
            const uint8_t *p_snd_mgr = NULL;
            if (g_va.audio.dat_snd_mgr_ptr) {
                p_snd_mgr = *(const uint8_t *const *)g_va.audio.dat_snd_mgr_ptr;
            }
            if (sm5_is_valid_ptr(p_snd_mgr)) {
                dx -= *(const float *)(p_snd_mgr + 0x04u);
                dy -= *(const float *)(p_snd_mgr + 0x08u);
                dz -= *(const float *)(p_snd_mgr + 0x0Cu);
            }
            {
                float dist_sq = dx * dx + dy * dy + dz * dz;
                float r = g_cmix_live.guard_min_dist;
                if (dist_sq <= r * r) {
                    out_req2d->n_se_id       = req->n_se_id;
                    out_req2d->f_volume      = vol_out;
                    out_req2d->n_priority_08 = req->n_priority_08;
                    out_req2d->f_pitch       = req->f_pitch;
                    out_req2d->n_flags_10    = req->n_flags_10;
                    out_req2d->pp_out_handle = req->pp_out_handle;
                    out_req2d->f_pan         = 0.0f;
                    promote_2d = 1;
                    g_cmix_live.guard_promoted_2d_cnt++;
                }
            }
        }
    }

    g_cmix_live.last_any_se_id   = se_id;
    g_cmix_live.last_any_vol_in  = vol_in;
    g_cmix_live.last_any_vol_out = vol_out;
    g_cmix_live.last_any_is_3d   = promote_2d ? 2u : 1u;
    g_cmix_live.total_se_played_cnt++;
    if (se_id >= 27u && se_id <= 43u) {
        g_cmix_live.last_hit_se_id   = se_id;
        g_cmix_live.last_hit_vol_out = vol_out;
    } else if (se_id >= 17u && se_id <= 26u) {
        g_cmix_live.last_guard_se_id   = se_id;
        g_cmix_live.last_guard_vol_out = vol_out;
    }
    return promote_2d;
}

uint8_t __cdecl __attribute__((used)) cmix_c_resolve_ext_se(
        const int32_t *p_se_mgr, uint32_t n_se_id, uint32_t *p_resolved)
{
    int i;
    if (!p_se_mgr || !p_resolved) return 0u;
    for (i = 0; i < g_se_reg_count; ++i) {
        if (n_se_id >= g_se_regs[i].se_start && n_se_id <= g_se_regs[i].se_end) {
            if (g_se_regs[i].cb(p_se_mgr, n_se_id, p_resolved)) {
                InterlockedIncrement(&g_stat_ext_se_resolves);
                return 1u;
            }
        }
    }
    return 0u;
}

/* ---- Inline Assembly Stubs (Intel syntax, 32-bit, zero hardcoded VAs) ---- */
__asm__(
    /* 1) Call-site wrapper at va_load_bank_hdr_call (Bank _HBW Header load) */
    ".globl _cmix_stub_load_bank_hdr\n"
    "_cmix_stub_load_bank_hdr:\n"
    "  push ecx\n"
    "  push edx\n"
    "  push esi\n"
    "  push edi\n"
    "  sub  esp, 4\n"
    "  mov  eax, esp\n"
    "  mov  ecx, [esp+36]\n"
    "  mov  edx, [esp+32]\n"
    "  shr  esi, 4\n"
    "  push eax\n"
    "  push ecx\n"
    "  push edx\n"
    "  push esi\n"
    "  call _cmix_c_load_bank_hdr\n"
    "  add  esp, 16\n"
    "  mov  edx, [esp]\n"
    "  add  esp, 4\n"
    "  mov  [esp+0x34], edx\n"
    "  pop  edi\n"
    "  pop  esi\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  ret\n"

    /* 2) Call-site wrapper at va_load_bank_dat_call (Bank _DBW Data load) */
    ".globl _cmix_stub_load_bank_dat\n"
    "_cmix_stub_load_bank_dat:\n"
    "  push ecx\n"
    "  push edx\n"
    "  push esi\n"
    "  sub  esp, 4\n"
    "  mov  eax, esp\n"
    "  mov  ecx, [esp+32]\n"
    "  mov  edx, [esp+28]\n"
    "  shr  esi, 4\n"
    "  push eax\n"
    "  push ecx\n"
    "  push edx\n"
    "  push esi\n"
    "  call _cmix_c_load_bank_dat\n"
    "  add  esp, 16\n"
    "  mov  edi, [esp]\n"
    "  add  esp, 4\n"
    "  pop  esi\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  ret\n"

    /* 3) Call-site wrapper at va_emit_hit_call (EmitHitFeedback -> PlayActorHitSE) */
    ".globl _cmix_stub_emit_hit_call\n"
    "_cmix_stub_emit_hit_call:\n"
    "  push esi\n"
    "  push ecx\n"
    "  push eax\n"
    "  mov  edx, esp\n"
    "  push esi\n"
    "  push ecx\n"
    "  push edx\n"
    "  call _cmix_c_resolve_hit_selector\n"
    "  add  esp, 12\n"
    "  test eax, eax\n"
    "  jz   .L_cmix_hit_passthrough\n"
    "  mov  edx, eax\n"
    "  pop  eax\n"
    "  add  esp, 4\n"
    "  pop  esi\n"
    "  mov  ecx, [esp+4]\n"
    "  push 0x3F800000\n"
    "  push edx\n"
    "  push ecx\n"
    "  push eax\n"
    "  mov  eax, dword ptr [_g_cmix_va_battle_snd_ptr]\n"
    "  mov  eax, dword ptr [eax]\n"
    "  call dword ptr [_g_cmix_fn_play_hit_se]\n"
    "  ret  4\n"
    ".L_cmix_hit_passthrough:\n"
    "  pop  eax\n"
    "  pop  ecx\n"
    "  pop  esi\n"
    "  jmp  dword ptr [_g_cmix_orig_apply_curve]\n"

    /* 4) Detour at fn_se_get_3d_dist (preserves xmm0..xmm7 for LTCG callers) */
    ".globl _cmix_stub_get_3d_dist\n"
    "_cmix_stub_get_3d_dist:\n"
    "  push eax\n"
    "  call dword ptr [_g_cmix_tramp_get_3d_dist]\n"
    "  test al, al\n"
    "  jz   .L_cmix_dist_done\n"
    "  push ecx\n"
    "  push edx\n"
    "  sub  esp, 128\n"
    "  movups [esp+0x00], xmm0\n"
    "  movups [esp+0x10], xmm1\n"
    "  movups [esp+0x20], xmm2\n"
    "  movups [esp+0x30], xmm3\n"
    "  movups [esp+0x40], xmm4\n"
    "  movups [esp+0x50], xmm5\n"
    "  movups [esp+0x60], xmm6\n"
    "  movups [esp+0x70], xmm7\n"
    "  mov  eax, [esp+136]\n"
    "  push esi\n"
    "  push eax\n"
    "  call _cmix_c_adjust_3d_dist\n"
    "  add  esp, 8\n"
    "  movups xmm0, [esp+0x00]\n"
    "  movups xmm1, [esp+0x10]\n"
    "  movups xmm2, [esp+0x20]\n"
    "  movups xmm3, [esp+0x30]\n"
    "  movups xmm4, [esp+0x40]\n"
    "  movups xmm5, [esp+0x50]\n"
    "  movups xmm6, [esp+0x60]\n"
    "  movups xmm7, [esp+0x70]\n"
    "  add  esp, 128\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  mov  al, 1\n"
    ".L_cmix_dist_done:\n"
    "  add  esp, 4\n"
    "  ret\n"

    /* 5) Detour at fn_se_resolve_slot (preserves xmm0..xmm7 for LTCG callers) */
    ".globl _cmix_stub_resolve_ext_se\n"
    "_cmix_stub_resolve_ext_se:\n"
    "  mov  edx, dword ptr [esp + 4]\n"
    "  cmp  edx, dword ptr [_g_cmix_ext_se_min]\n"
    "  jb   .L_cmix_rse_orig\n"
    "  cmp  edx, dword ptr [_g_cmix_ext_se_max]\n"
    "  ja   .L_cmix_rse_orig\n"
    "  push ecx\n"
    "  push edx\n"
    "  sub  esp, 128\n"
    "  movups [esp+0x00], xmm0\n"
    "  movups [esp+0x10], xmm1\n"
    "  movups [esp+0x20], xmm2\n"
    "  movups [esp+0x30], xmm3\n"
    "  movups [esp+0x40], xmm4\n"
    "  movups [esp+0x50], xmm5\n"
    "  movups [esp+0x60], xmm6\n"
    "  movups [esp+0x70], xmm7\n"
    "  push dword ptr [esp + 144]\n"
    "  push edx\n"
    "  push eax\n"
    "  call _cmix_c_resolve_ext_se\n"
    "  add  esp, 12\n"
    "  movups xmm0, [esp+0x00]\n"
    "  movups xmm1, [esp+0x10]\n"
    "  movups xmm2, [esp+0x20]\n"
    "  movups xmm3, [esp+0x30]\n"
    "  movups xmm4, [esp+0x40]\n"
    "  movups xmm5, [esp+0x50]\n"
    "  movups xmm6, [esp+0x60]\n"
    "  movups xmm7, [esp+0x70]\n"
    "  add  esp, 128\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  ret  8\n"
    ".L_cmix_rse_orig:\n"
    "  jmp  dword ptr [_g_cmix_tramp_resolve_se]\n"

    /* 6a) Detour at va_hit_rand_vol_chk (PlayHitSE rand-vol check) */
    ".globl _cmix_stub_hit_rand_vol\n"
    "_cmix_stub_hit_rand_vol:\n"
    "  mov  ecx, dword ptr [_g_cmix_va_lcg_rand_ptr]\n"
    "  mov  ecx, dword ptr [ecx]\n"
    "  test al, al\n"
    "  jz   .L_cmix_hit_rv_skip\n"
    "  cmp  dword ptr [_g_cmix_live + 0x1C], 0\n"
    "  je   .L_cmix_hit_rv_do\n"
    "  cmp  dword ptr [_g_cmix_live + 0x28], 0\n"
    "  jne  .L_cmix_hit_rv_skip\n"
    ".L_cmix_hit_rv_do:\n"
    "  jmp  dword ptr [_g_cmix_va_hit_do_rand]\n"
    ".L_cmix_hit_rv_skip:\n"
    "  jmp  dword ptr [_g_cmix_va_hit_skip_rand]\n"

    /* 6b) Detour at va_act_rand_vol_chk (PlaySEActionById rand-vol check) */
    ".globl _cmix_stub_act_rand_vol\n"
    "_cmix_stub_act_rand_vol:\n"
    "  mov  ecx, dword ptr [_g_cmix_va_lcg_rand_ptr]\n"
    "  mov  ecx, dword ptr [ecx]\n"
    "  test al, al\n"
    "  jz   .L_cmix_act_rv_skip\n"
    "  cmp  ebx, 17\n"
    "  jb   .L_cmix_act_rv_do\n"
    "  cmp  ebx, 26\n"
    "  ja   .L_cmix_act_rv_do\n"
    "  cmp  dword ptr [_g_cmix_live + 0x1C], 0\n"
    "  je   .L_cmix_act_rv_do\n"
    "  cmp  dword ptr [_g_cmix_live + 0x2C], 0\n"
    "  jne  .L_cmix_act_rv_skip\n"
    ".L_cmix_act_rv_do:\n"
    "  jmp  dword ptr [_g_cmix_va_act_do_rand]\n"
    ".L_cmix_act_rv_skip:\n"
    "  jmp  dword ptr [_g_cmix_va_act_skip_rand]\n"

    /* 7a) Detour at fn_se_play_2d (RG_CSEManager_PlaySE_R167) */
    ".globl _cmix_stub_play_se_2d\n"
    "_cmix_stub_play_se_2d:\n"
    "  push ecx\n"
    "  push edx\n"
    "  push eax\n"
    "  sub  esp, 128\n"
    "  movups [esp+0x00], xmm0\n"
    "  movups [esp+0x10], xmm1\n"
    "  movups [esp+0x20], xmm2\n"
    "  movups [esp+0x30], xmm3\n"
    "  movups [esp+0x40], xmm4\n"
    "  movups [esp+0x50], xmm5\n"
    "  movups [esp+0x60], xmm6\n"
    "  movups [esp+0x70], xmm7\n"
    "  push eax\n"
    "  call _cmix_c_filter_play_se_2d\n"
    "  add  esp, 4\n"
    "  movups xmm0, [esp+0x00]\n"
    "  movups xmm1, [esp+0x10]\n"
    "  movups xmm2, [esp+0x20]\n"
    "  movups xmm3, [esp+0x30]\n"
    "  movups xmm4, [esp+0x40]\n"
    "  movups xmm5, [esp+0x50]\n"
    "  movups xmm6, [esp+0x60]\n"
    "  movups xmm7, [esp+0x70]\n"
    "  add  esp, 128\n"
    "  pop  eax\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  jmp  dword ptr [_g_cmix_tramp_play_se_2d]\n"

    /* 7b) Detour at fn_se_play_3d (RG_CSEManager_PlaySE3D_R312) */
    ".globl _cmix_stub_play_se_3d\n"
    "_cmix_stub_play_se_3d:\n"
    "  sub  esp, 28\n"
    "  mov  edx, esp\n"
    "  push eax\n"
    "  push ecx\n"
    "  sub  esp, 128\n"
    "  movups [esp+0x00], xmm0\n"
    "  movups [esp+0x10], xmm1\n"
    "  movups [esp+0x20], xmm2\n"
    "  movups [esp+0x30], xmm3\n"
    "  movups [esp+0x40], xmm4\n"
    "  movups [esp+0x50], xmm5\n"
    "  movups [esp+0x60], xmm6\n"
    "  movups [esp+0x70], xmm7\n"
    "  push edx\n"
    "  push dword ptr [esp+172]\n"
    "  push eax\n"
    "  call _cmix_c_filter_play_se_3d\n"
    "  add  esp, 12\n"
    "  movups xmm0, [esp+0x00]\n"
    "  movups xmm1, [esp+0x10]\n"
    "  movups xmm2, [esp+0x20]\n"
    "  movups xmm3, [esp+0x30]\n"
    "  movups xmm4, [esp+0x40]\n"
    "  movups xmm5, [esp+0x50]\n"
    "  movups xmm6, [esp+0x60]\n"
    "  movups xmm7, [esp+0x70]\n"
    "  add  esp, 128\n"
    "  test eax, eax\n"
    "  pop  ecx\n"
    "  pop  eax\n"
    "  jnz  .L_cmix_promote_2d\n"
    "  add  esp, 28\n"
    "  jmp  dword ptr [_g_cmix_tramp_play_se_3d]\n"
    ".L_cmix_promote_2d:\n"
    "  mov  edx, esp\n"
    "  push eax\n"
    "  mov  eax, edx\n"
    "  call dword ptr [_g_cmix_tramp_play_se_2d]\n"
    "  add  esp, 28\n"
    "  ret  4\n"
);

/* ---- Install ---- */
int aud_combat_mix_install(void)
{
    int req = g_ini.profile;
    int need_ext_banks = (g_bank_reg_count > 0 || g_require_bank3_ext);
    int need_ext_se    = (g_se_reg_count > 0 || g_action_se_custom_count > 0);
    int resolved;

    if (req <= 0 && !need_ext_banks && !need_ext_se) {
        SM5_LOGI("cmix", "BattleSfxProfile=0 & no extended banks/SE registered -> 0 hooks");
        return 1;
    }

    resolved = (req > 0) ? req : 0;
    if (!sm5_exe_has_cap(SM5_CAP_CONTENT_PORT)) {
        if (resolved == 2) resolved = 1;
        if (resolved > 0) {
            SM5_LOGI("cmix", "ContentPort disabled on this EXE profile -> running engine mix/near-field only");
        }
    } else {
        if (resolved == 2) {
            if (!vfs_portpak_has_entry(CMIX_VID_PS2_B3_HDR, NULL) ||
                !vfs_portpak_has_entry(CMIX_VID_PS2_B3_DAT, NULL) ||
                !vfs_portpak_has_entry(CMIX_VID_PS2_B5_HDR, NULL) ||
                !vfs_portpak_has_entry(CMIX_VID_PS2_B10_HDR, NULL) ||
                !vfs_portpak_has_entry(CMIX_VID_PS2_B10_DAT, NULL)) {
                SM5_LOGW("cmix", "Profile=2 (PS2 Special, VID 3520..3525) not mounted -> fallback to Profile 1 (PS3 Empires)");
                resolved = 1;
            }
        }
        if (resolved == 1) {
            if (!vfs_portpak_has_entry(CMIX_VID_PS3_B3_HDR, NULL) ||
                !vfs_portpak_has_entry(CMIX_VID_PS3_B5_HDR, NULL) ||
                !vfs_portpak_has_entry(CMIX_VID_PS3_B5_DAT, NULL)) {
                SM5_LOGW("cmix", "audio_sfx.portpak (VID 3500..3504) not mounted -> running engine mix/near-field only");
            }
        }
    }

    g_active_profile         = resolved;
    g_cmix_orig_apply_curve  = g_va.audio.fn_play_actor_hit_se;
    g_cmix_fn_play_hit_se    = g_va.audio.fn_play_hit_se;
    g_cmix_va_battle_snd_ptr = g_va.audio.dat_battle_snd_mgr_ptr;
    g_cmix_va_lcg_rand_ptr   = g_va.fixes.dat_lcg_rand_state;
    g_cmix_va_hit_do_rand    = g_va.audio.va_hit_rand_vol_do;
    g_cmix_va_hit_skip_rand  = g_va.audio.va_hit_rand_vol_skip;
    g_cmix_va_act_do_rand    = g_va.audio.va_act_rand_vol_do;
    g_cmix_va_act_skip_rand  = g_va.audio.va_act_rand_vol_skip;
    sync_live_cfg_from_ini(resolved);

    /* A-H1: Bank Header & Data virtual routing inside RG_Sound_LoadBankRange_S215 */
    if (g_va.audio.va_load_bank_hdr_call && g_va.audio.va_load_bank_dat_call) {
        uintptr_t orig_hdr = 0, orig_dat = 0;
        uintptr_t exp_target = 0;
        const uint8_t *p_hdr = (const uint8_t *)g_va.audio.va_load_bank_hdr_call;
        if (p_hdr[0] == 0xE8) {
            int32_t rel = 0;
            memcpy(&rel, p_hdr + 1, sizeof(rel));
            exp_target = (uintptr_t)((intptr_t)(g_va.audio.va_load_bank_hdr_call + 5u) + (intptr_t)rel);
            g_cmix_orig_get_entry = exp_target;
        }
        if (!sm5_hook_patch_rel_call(g_va.audio.va_load_bank_hdr_call,
                                     (void *)cmix_stub_load_bank_hdr,
                                     exp_target, &orig_hdr, "cmix_load_bank_hdr") ||
            !sm5_hook_patch_rel_call(g_va.audio.va_load_bank_dat_call,
                                     (void *)cmix_stub_load_bank_dat,
                                     exp_target, &orig_dat, "cmix_load_bank_dat")) {
            SM5_LOGE("cmix", "Failed to install A-H1 bank load hooks");
            return 0;
        }
        g_cmix_orig_get_entry = orig_hdr;
        SM5_LOGD("cmix", "A-H1 installed (orig=0x%08X, profile=%d, custom_banks=%d)",
                 (unsigned)orig_hdr, resolved, g_bank_reg_count);
    }

    /* A-H2: Console Mix Balance (0.78 -> 1.00 master cap, 0.563f -> 0.398f BGM base) */
    if (resolved > 0 && g_ini.sync_ps3_mix &&
        g_va.audio.dat_audio_master_cap && g_va.audio.dat_audio_bgm_base) {
        static const uint8_t e_cap78[8]  = { 0x00, 0x00, 0x00, 0x80, 0xC2, 0xF5, 0xE8, 0x3F };
        static const uint8_t e_bgm563[4] = { 0xC5, 0x20, 0x10, 0x3F };
        const double new_cap = 1.0;
        const float  new_bgm = 0.398f;
        if (sm5_hook_patch_masked(g_va.audio.dat_audio_master_cap, e_cap78, NULL,
                                  (const uint8_t *)&new_cap, sizeof(new_cap), "cmix_master_cap") &&
            sm5_hook_patch_masked(g_va.audio.dat_audio_bgm_base, e_bgm563, NULL,
                                  (const uint8_t *)&new_bgm, sizeof(new_bgm), "cmix_bgm_base")) {
            /* Converge directly with Phase 2 audio_volume */
            aud_volume_set_combat_mix_overrides(new_cap, new_bgm);
            SM5_LOGI("cmix", "A-H2 installed (master_cap=1.00, bgm_base=0.398f -8dB) & synced to audio_volume");
        }
    }

    /* A-H3 / A-H4 / A-H6: Near-Field, Random-Dip Control & Live Category dB Mixer */
    if (resolved > 0) {
        if (!g_va.audio.va_emit_hit_call || !g_va.audio.fn_play_actor_hit_se ||
            !g_va.audio.fn_se_get_3d_dist || !g_va.audio.va_hit_rand_vol_chk ||
            !g_va.audio.va_act_rand_vol_chk || !g_va.audio.fn_se_play_2d ||
            !g_va.audio.fn_se_play_3d || !g_va.audio.va_lin_to_mb_pos_cap) {
            SM5_LOGW("cmix", "Skipping A-H3/A-H4/A-H6 combat mix hooks (incomplete EXE profile VAs)");
        } else {
            static const uint8_t e_dist5[5]   = { 0x3D, 0x3E, 0x05, 0x00, 0x00 };
            static const uint8_t e_rand8[8]   = { 0x8B, 0x0D, 0x00, 0x00, 0x00, 0x00, 0x74, 0x54 };
            static const uint8_t m_rand8[8]   = { 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF };
            static const uint8_t e_play2d[8]  = { 0x83, 0xEC, 0x30, 0x53, 0x8B, 0x5C, 0x24, 0x38 };
            static const uint8_t e_play3d[8]  = { 0x83, 0xEC, 0x50, 0x55, 0x8B, 0x6C, 0x24, 0x58 };
            static const uint8_t e_mbcap6[6]  = { 0x85, 0xC0, 0x7E, 0x0B, 0x33, 0xC0 };
            static const uint8_t nops6[6]     = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };
            uintptr_t orig_apply = 0;

            if (!sm5_hook_patch_rel_call(g_va.audio.va_emit_hit_call,
                                         (void *)cmix_stub_emit_hit_call,
                                         g_va.audio.fn_play_actor_hit_se,
                                         &orig_apply, "cmix_emit_hit") ||
                !sm5_hook_install_detour(g_va.audio.fn_se_get_3d_dist, e_dist5, NULL, 5u,
                                         (void *)cmix_stub_get_3d_dist,
                                         &g_cmix_tramp_get_3d_dist, "cmix_get_3d_dist") ||
                !sm5_hook_install_replace(g_va.audio.va_hit_rand_vol_chk, e_rand8, m_rand8, 8u,
                                          (void *)cmix_stub_hit_rand_vol, "cmix_hit_rand_vol") ||
                !sm5_hook_install_replace(g_va.audio.va_act_rand_vol_chk, e_rand8, m_rand8, 8u,
                                          (void *)cmix_stub_act_rand_vol, "cmix_act_rand_vol") ||
                !sm5_hook_install_detour(g_va.audio.fn_se_play_2d, e_play2d, NULL, 8u,
                                         (void *)cmix_stub_play_se_2d,
                                         &g_cmix_tramp_play_se_2d, "cmix_play_se_2d") ||
                !sm5_hook_install_detour(g_va.audio.fn_se_play_3d, e_play3d, NULL, 8u,
                                         (void *)cmix_stub_play_se_3d,
                                         &g_cmix_tramp_play_se_3d, "cmix_play_se_3d") ||
                !sm5_hook_patch_masked(g_va.audio.va_lin_to_mb_pos_cap, e_mbcap6, NULL,
                                       nops6, sizeof(nops6), "cmix_lin_to_mb_cap")) {
                SM5_LOGE("cmix", "Failed to install A-H3 / A-H4 / A-H6 combat mix hooks");
                return 0;
            }
            g_cmix_orig_apply_curve     = orig_apply;
            g_cmix_live.hooks_installed = 1u;
        }
    }

    /* A-H5: Generic Extended SE Router & Extended Action-SE Table */
    if (need_ext_se && g_va.audio.fn_se_resolve_slot &&
        g_va.audio.va_se_3d_track_jge1 && g_va.audio.va_se_3d_track_jge2) {
        static const uint8_t sig_rse[7]  = { 0x8B, 0x54, 0x24, 0x04, 0x83, 0xEC, 0x0C };
        static const uint8_t sig_trk1[2] = { 0x7D, 0x74 };
        static const uint8_t sig_trk2[2] = { 0x7D, 0x10 };
        const uint8_t p_trk1[2] = { 0x74, 0x74 };
        const uint8_t p_trk2[2] = { 0x74, 0x10 };

        if (!sm5_hook_install_detour(g_va.audio.fn_se_resolve_slot, sig_rse, NULL, 7u,
                                     (void *)cmix_stub_resolve_ext_se,
                                     &g_cmix_tramp_resolve_se, "cmix_resolve_ext_se") ||
            !sm5_hook_patch_masked(g_va.audio.va_se_3d_track_jge1, sig_trk1, NULL,
                                   p_trk1, 2u, "cmix_3d_track_jge1") ||
            !sm5_hook_patch_masked(g_va.audio.va_se_3d_track_jge2, sig_trk2, NULL,
                                   p_trk2, 2u, "cmix_3d_track_jge2")) {
            SM5_LOGE("cmix", "Failed to install A-H5 extended SE router");
            return 0;
        }

        if (g_action_se_custom_count > 0 && g_va.audio.dat_se_action_tbl &&
            g_va.audio.va_se_act_cap1 && g_va.audio.va_se_act_cap2 &&
            g_va.audio.va_se_act_tbl2 && g_va.audio.va_se_act_cap3 &&
            g_va.audio.va_se_act_tbl3 && g_va.audio.va_se_act_cap4 &&
            g_va.audio.va_se_act_tbl4 && g_va.audio.va_se_act_cap5 &&
            g_va.audio.va_se_act_tbl5) {
            uint8_t cap_max   = (uint8_t)g_action_se_max_idx;
            uint8_t cap_cnt   = (uint8_t)(g_action_se_max_idx + 1u);
            uint32_t new_tbl  = (uint32_t)(uintptr_t)&g_action_se_tbl[0];

            static const uint8_t sig_cap1[6] = { 0x81, 0xFB, 0xF4, 0x00, 0x00, 0x00 };
            static const uint8_t sig_cap2[5] = { 0x3D, 0xF4, 0x00, 0x00, 0x00 };
            static const uint8_t sig_tbl2[7] = { 0x8B, 0x1C, 0x85, 0x00, 0x00, 0x00, 0x00 };
            static const uint8_t m_tbl7[7]   = { 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
            static const uint8_t sig_cap3[5] = { 0x3D, 0xF5, 0x00, 0x00, 0x00 };
            static const uint8_t sig_tbl3[7] = { 0x8B, 0x04, 0x85, 0x00, 0x00, 0x00, 0x00 };
            static const uint8_t sig_cap4[5] = { 0x3D, 0xF4, 0x00, 0x00, 0x00 };
            static const uint8_t sig_tbl4[7] = { 0x8B, 0x04, 0x85, 0x00, 0x00, 0x00, 0x00 };
            static const uint8_t sig_cap5[6] = { 0x81, 0xF9, 0xF4, 0x00, 0x00, 0x00 };
            static const uint8_t sig_tbl5[7] = { 0x8B, 0x0C, 0x8D, 0x00, 0x00, 0x00, 0x00 };

            memcpy(g_action_se_tbl, (const void *)g_va.audio.dat_se_action_tbl,
                   CMIX_STOCK_ACTION_CNT * sizeof(uint32_t));

            if (!sm5_hook_verify_masked(g_va.audio.va_se_act_cap1, sig_cap1, NULL, 6u) ||
                !sm5_hook_verify_masked(g_va.audio.va_se_act_cap2, sig_cap2, NULL, 5u) ||
                !sm5_hook_verify_masked(g_va.audio.va_se_act_tbl2, sig_tbl2, m_tbl7, 7u) ||
                !sm5_hook_verify_masked(g_va.audio.va_se_act_cap3, sig_cap3, NULL, 5u) ||
                !sm5_hook_verify_masked(g_va.audio.va_se_act_tbl3, sig_tbl3, m_tbl7, 7u) ||
                !sm5_hook_verify_masked(g_va.audio.va_se_act_cap4, sig_cap4, NULL, 5u) ||
                !sm5_hook_verify_masked(g_va.audio.va_se_act_tbl4, sig_tbl4, m_tbl7, 7u) ||
                !sm5_hook_verify_masked(g_va.audio.va_se_act_cap5, sig_cap5, NULL, 6u) ||
                !sm5_hook_verify_masked(g_va.audio.va_se_act_tbl5, sig_tbl5, m_tbl7, 7u)) {
                SM5_LOGE("cmix", "Signature mismatch in Action-SE extended table patches");
                return 0;
            }
            if (!sm5_hook_write_bytes(g_va.audio.va_se_act_cap1 + 2u, &cap_max, 1u, "cmix_act_cap1", SM5_HOOK_FLAG_NONE) ||
                !sm5_hook_write_bytes(g_va.audio.va_se_act_cap2 + 1u, &cap_max, 1u, "cmix_act_cap2", SM5_HOOK_FLAG_NONE) ||
                !sm5_hook_write_bytes(g_va.audio.va_se_act_tbl2 + 3u, &new_tbl, 4u, "cmix_act_tbl2", SM5_HOOK_FLAG_NONE) ||
                !sm5_hook_write_bytes(g_va.audio.va_se_act_cap3 + 1u, &cap_cnt, 1u, "cmix_act_cap3", SM5_HOOK_FLAG_NONE) ||
                !sm5_hook_write_bytes(g_va.audio.va_se_act_tbl3 + 3u, &new_tbl, 4u, "cmix_act_tbl3", SM5_HOOK_FLAG_NONE) ||
                !sm5_hook_write_bytes(g_va.audio.va_se_act_cap4 + 1u, &cap_max, 1u, "cmix_act_cap4", SM5_HOOK_FLAG_NONE) ||
                !sm5_hook_write_bytes(g_va.audio.va_se_act_tbl4 + 3u, &new_tbl, 4u, "cmix_act_tbl4", SM5_HOOK_FLAG_NONE) ||
                !sm5_hook_write_bytes(g_va.audio.va_se_act_cap5 + 2u, &cap_max, 1u, "cmix_act_cap5", SM5_HOOK_FLAG_NONE) ||
                !sm5_hook_write_bytes(g_va.audio.va_se_act_tbl5 + 3u, &new_tbl, 4u, "cmix_act_tbl5", SM5_HOOK_FLAG_NONE)) {
                SM5_LOGE("cmix", "Failed to write Action-SE extended table patches");
                return 0;
            }
            SM5_LOGI("cmix", "A-H5 Action-SE table expanded to %u slots (%d custom entries)",
                     (unsigned)cap_cnt, g_action_se_custom_count);
        }
    }

    g_installed = 1;
    SM5_LOGI("cmix", "Combat Mix active (profile=%d [%s], hit=%.1fdB, guard=%.1fdB, near2d=%d, anti_clip=%d, se_ranges=%d)",
             resolved,
             (resolved == 1) ? "PS3 Empires" : (resolved == 2) ? "PS2 Special" : "Vanilla",
             (double)g_cmix_live.hit_melee_db,
             (double)g_cmix_live.guard_sfx_db,
             g_cmix_live.guard_near_2d,
             g_cmix_live.hit_anti_clip,
             g_se_reg_count);
    return 1;
}

void aud_combat_mix_shutdown(void)
{
    if (!g_installed) return;
    SM5_LOGI("cmix", "stats: profile=%d bank_overrides=%ld player_hits_2d=%ld dist3d_boosts=%ld ext_se=%ld total_se=%u guard_2d=%u",
             g_active_profile,
             g_stat_bank_overrides,
             g_stat_player_hits_2d,
             g_stat_dist3d_boosts,
             g_stat_ext_se_resolves,
             g_cmix_live.total_se_played_cnt,
             g_cmix_live.guard_promoted_2d_cnt);
}
