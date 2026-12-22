/* ============================================================================
 * content_menghuo.c - M7.2 Meng Huo (cid=41) Runtime Foundation & Battle Loop
 *
 * Implements doc/M7_MENGHUO_FREEMODE_PORT_PLAN.md §5 (M7.2):
 *   - MH-T1..T7 : Core tables expanded zero-collision:
 *                   * #8 unittype stays strictly 467 rows (Meng Huo=[41], Yi Ji=[331],
 *                     0 conflicts with 44x 0x1D3 sentinels & 49x 0x1D2 clamps; -1 voice->55)
 *                   * #9 skill.bin 41->42 (49-node PSP Special official skill table)
 *                   * 0x7503D0 Officer Names ([41]="孟獲", [331]="伊籍") +
 *                     0x70FA55 RVG_OfficerSpecialSkillTable[41]=1 (PSP official)
 *                   * 0x751528 Weapon Names 123->174 ([144..146]="激震/潰山/鳴動")
 *                   * 0x719014 FactionGroupTable sentinel 41->42 + row 3 appends 41
 *                   * 0x7572C0 CharRefHeight 72->74 ([73]=117.645f) &
 *                     0x757748 MotionBaseCharIndex 65->66 ([65]=73 -> ratio 1.0000!)
 *                   * 0x50A2F0 PtnMotionIndex_ResolveMotionPack (motion 65 -> horse/swim/ladder)
 *   - MH-M1..M4 : 3D body (model_id=73 -> VID 2110), 1P/2P costumes (tex 200/201 ->
 *                 VID 2111/2112, targeted 0x11 sampler flags skipping 162..184, dual-costume
 *                 preload & -1.5f LOD for body + stone pillar, SpawnAct hero costume),
 *                 moveset/preview (motion_id=65 -> VID 2113/2114), Coconut projectile preload
 *                 (190 -> VID 2123/2124), Arbitrate_SpecialSkill, StageCond mask 0..41.
 *   - MH-S1     : 1P/2P flow sentinels 0x29->0x2A, LoadPlayerOfficerSave (sidecar v3 +
 *                 optional debug ForceChar1P/2P/WeaponTier/Costume), Result commit writeback
 *                 protection (cid=41 -> sidecar v3 + flush, never overwrites Zhao Yun!),
 *                 MusouOfficerSave_Init starter weapon 144.
 *   - MH-S6     : #5 station_t.lzp tex[37] 2x HD three-region UV routing (zero _hdmod conflict):
 *                 0x571C70 diamond icon (protects G41_Monarch at both HUD 0x557AE7 & OfficerInfo
 *                 0x5ED4F5), 0x571D20 battle dialog face, 0x571DC0 nameplate.
 *   - MH-S7     : Battle SE Bank 67 (voice_group=54 -> Port 4 hero bank, zero-collision SE IDs
 *                 1343..1361 skipping 0x53E sentinel!), col 15/16 voiced battle shouts
 *                 (4652..4653), #14 message_t group 47 (51 lines), and Gallery Voice Test
 *                 4601..4651 mapping (all 51 entries incl. entry_idx=93).
 *
 * Performance: 0 ns/frame combat hot-path overhead (zero DrawLoop/physics/AI hooks).
 * Resident memory: ~10 KB static tables (saved 33.7 KB by reusing stock row 331 for Yi Ji).
 * ============================================================================ */

#include "content_menghuo.h"
#include "content_common.h"
#include "content_i18n.h"
#include "content_ui_save.h"
#include "content_gallery.h"
#include "content_moveset.h"
#include "content_scenario.h"
#include "audio/audio_combat_mix.h"
#include "sm5_va.h"
#include "sm5_param.h"
#include "sm5_exe_detect.h"
#include "vfs/vfs_portpak.h"
#include <math.h>
#include <stddef.h>
#include <string.h>

#define PORT_VA_CHAR_REF_HEIGHT_TBL  (g_va.menghuo.dat_char_ref_height)
#define PORT_VA_MOTION_BASE_CHAR_TBL (g_va.menghuo.dat_motion_base_char)
#define PORT_VA_WEAPON_NAME_TBL      (g_va.menghuo.dat_weapon_name_tbl)
#define PORT_VA_LCG_RAND_STATE       (g_va.menghuo.dat_lcg_rand_state)

static inline int mh_write_bytes(uintptr_t va, const void *data, size_t len)
{ return cnt_write_bytes(va, data, len, "menghuo"); }
static inline int mh_install_detour(uintptr_t va, size_t len, void *fn, void **tramp)
{ return cnt_install_detour(va, len, fn, tramp, "menghuo"); }
static inline int mh_install_inline_call(uintptr_t va, size_t len, void *fn)
{ return cnt_install_inline_call(va, len, fn, "menghuo"); }
static inline int mh_patch_rel_call(uintptr_t va, void *fn, uintptr_t *orig)
{ return cnt_patch_rel_call(va, fn, orig, "menghuo"); }

/* Config parameters (registered under [Content]) */
static int g_cfg_enable_menghuo      = 1;
static int g_cfg_menghuo_unlock_all  = 0;
static int g_cfg_mh_force_char1p     = -1;
static int g_cfg_mh_force_char2p     = -1;
static int g_cfg_mh_force_wpn_tier   = -1;
static int g_cfg_mh_force_costume    = -1;

/* Runtime diagnostics (non-static for ASM-referenced counters) */
static uint32_t g_stat_mh_active          = 0u;
static volatile LONG g_stat_mh_pack_absent    = 0;
static volatile LONG g_stat_mh_missing_assets = 0;
static volatile LONG g_stat_mh_missing_vid    = 0;
volatile LONG g_sm5_mh_stat_model_loads   = 0;
volatile LONG g_sm5_mh_stat_tex_loads     = 0;
volatile LONG g_sm5_mh_stat_motion_loads  = 0;
volatile LONG g_sm5_mh_stat_se_plays      = 0;
volatile LONG g_sm5_mh_stat_dialogue_hits = 0;
volatile LONG g_sm5_mh_stat_icon_draws    = 0;

/* ASM-accessible VA caches populated from g_va.menghuo at install time */
uintptr_t g_sm5_mh_va_player_rec_ptr   = 0;
uintptr_t g_sm5_mh_va_gamemode_mgr_ptr = 0;
uintptr_t g_sm5_mh_va_hero73_yes       = 0;
uintptr_t g_sm5_mh_va_hero73_no        = 0;
uintptr_t g_sm5_mh_va_hero73_ok        = 0;
uintptr_t g_sm5_mh_va_cost73_yes       = 0;
uintptr_t g_sm5_mh_va_cost73_no        = 0;
uintptr_t g_sm5_mh_va_ret_hud_np       = 0;
uintptr_t g_sm5_mh_va_ret_offinfo      = 0;
uintptr_t g_sm5_mh_va_ret_dlg1         = 0;
uintptr_t g_sm5_mh_va_ret_dlg2         = 0;
uintptr_t g_sm5_mh_va_asyncio_rel      = 0;
uintptr_t g_sm5_mh_va_npc_mot_a        = 0;
uintptr_t g_sm5_mh_va_npc_mot_b        = 0;
uintptr_t g_sm5_mh_va_bullet_probe     = 0;
uint32_t  g_sm5_mh_link_id_delta       = 0u;    /* TW: 0, EN: +1 */
uint32_t  g_sm5_mh_station_tex_idx     = 37u;   /* TW: 37, EN: 41 (station_ext_tex_base + 2) */
uint32_t  g_sm5_mh_station_tex_off     = 0x94u; /* TW: 37*4, EN: 41*4 */

static uintptr_t mh_rebase_va(uintptr_t raw_va)
{
    const sm5_exe_info_t *info = sm5_exe_get_info();
    if (!info || !info->profile) return raw_va;
    return (uintptr_t)((intptr_t)raw_va + ((intptr_t)info->image_base - (intptr_t)info->profile->expected_base));
}

void content_menghuo_register_params(void)
{
    static const sm5_param_t k_params[] = {
        {
            .section = "Content", .key = "EnableMengHuo", .env_alias = "SM5PORT_MENGHUO",
            .label = "Meng Huo Playable Officer",
            .tooltip = "Enable Meng Huo (cid=41) playable officer runtime port",
            .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
            .value_ptr = &g_cfg_enable_menghuo, .def_val = 1.0
        },
        {
            .section = "Content", .key = "MengHuoUnlockAll", .env_alias = "SM5PORT_MENGHUO_ALL",
            .label = "Unlock Meng Huo Immediately",
            .tooltip = "Unlock Meng Huo immediately on new/loaded saves",
            .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
            .value_ptr = &g_cfg_menghuo_unlock_all, .def_val = 0.0
        },
        {
            .section = "Content", .key = "ForceChar1P", .env_alias = "SM5PORT_MH_1P",
            .label = "Debug Force 1P Officer",
            .tooltip = "Debug override: force 1P officer ID (-1=off, 41=Meng Huo)",
            .type = SM5_PARAM_INT, .apply = SM5_APPLY_STAGE_RELOAD, .flags = SM5_PF_ADVANCED,
            .value_ptr = &g_cfg_mh_force_char1p, .def_val = -1.0, .min_val = -1.0, .max_val = 41.0, .step = 1.0
        },
        {
            .section = "Content", .key = "ForceChar2P", .env_alias = "SM5PORT_MH_2P",
            .label = "Debug Force 2P Officer",
            .tooltip = "Debug override: force 2P officer ID (-1=off, 41=Meng Huo)",
            .type = SM5_PARAM_INT, .apply = SM5_APPLY_STAGE_RELOAD, .flags = SM5_PF_ADVANCED,
            .value_ptr = &g_cfg_mh_force_char2p, .def_val = -1.0, .min_val = -1.0, .max_val = 41.0, .step = 1.0
        },
        {
            .section = "Content", .key = "ForceWeaponTier", .env_alias = "SM5PORT_MH_WPN",
            .label = "Debug Force Meng Huo Weapon Tier",
            .tooltip = "Debug override: force Meng Huo weapon tier (-1=off, 0..2)",
            .type = SM5_PARAM_INT, .apply = SM5_APPLY_STAGE_RELOAD, .flags = SM5_PF_ADVANCED,
            .value_ptr = &g_cfg_mh_force_wpn_tier, .def_val = -1.0, .min_val = -1.0, .max_val = 2.0, .step = 1.0
        },
        {
            .section = "Content", .key = "ForceCostume", .env_alias = "SM5PORT_MH_COSTUME",
            .label = "Debug Force Meng Huo Costume",
            .tooltip = "Debug override: force Meng Huo costume index (-1=off, 0..1)",
            .type = SM5_PARAM_INT, .apply = SM5_APPLY_STAGE_RELOAD, .flags = SM5_PF_ADVANCED,
            .value_ptr = &g_cfg_mh_force_costume, .def_val = -1.0, .min_val = -1.0, .max_val = 1.0, .step = 1.0
        },
    };
    sm5_param_register_list(k_params, SM5_ARRAY_LEN(k_params));
}

/* Callback for audio_combat_mix SE range 1343..1361 (Meng Huo Bank 67 on Port 4) */
static uint8_t __cdecl mh_resolve_se_cb(const int32_t *p_se_mgr, uint32_t n_se_id, uint32_t *p_resolved)
{
    if (!g_cfg_enable_menghuo || !p_se_mgr || !p_resolved) return 0u;
    if (n_se_id < 1343u || n_se_id > 1361u) return 0u;
    const int32_t *port4 = &p_se_mgr[16 * 4 + 3];
    uint32_t slot = 0xFFu;
    for (uint32_t s = 0u; s < 16u; ++s) {
        if (port4[s] == 67) {
            slot = s;
            break;
        }
    }
    if (slot >= 16u) return 0u;
    uint32_t offset = n_se_id - 1343u;
    float f_min = 200.0f;
    if (offset == 12u || offset == 13u) f_min = 3000.0f;
    else if (offset == 17u || offset == 18u) f_min = 500.0f;
    float f_max = 50000.0f;
    p_resolved[0] = 4u;
    p_resolved[1] = slot;
    p_resolved[2] = offset;
    memcpy(&p_resolved[3], &f_min, 4u);
    memcpy(&p_resolved[4], &f_max, 4u);
    return 1u;
}

/* 22 required Meng Huo pack entries (14 in Layer 1 menghuo_hd + 8 in Layer 2 menghuo_<lang>).
 * None of these 22 entries exist in standard 2-ISO packs. */
static const uint32_t k_mh_req_vids[] = {
    14u, 17u, 32u, 37u, 38u, 41u,
    2110u, 2111u, 2112u,
    2113u, 2114u,
    2115u, 2116u, 2117u, 2118u, 2119u, 2120u,
    2121u, 2122u,
    2123u, 2124u, 2125u
};

static int mh_has_any_assets(void)
{
    for (size_t i = 0; i < sizeof(k_mh_req_vids) / sizeof(k_mh_req_vids[0]); ++i) {
        uint32_t req_id = sm5_exe_remap_tw_entry_id(k_mh_req_vids[i]);
        if (vfs_portpak_has_entry(req_id, NULL))
            return 1;
    }
    return 0;
}

static int mh_has_required_assets(uint32_t *out_missing_vid)
{
    for (size_t i = 0; i < sizeof(k_mh_req_vids) / sizeof(k_mh_req_vids[0]); ++i) {
        uint32_t req_id = sm5_exe_remap_tw_entry_id(k_mh_req_vids[i]);
        uint32_t sz = 0u;
        if (!vfs_portpak_has_entry(req_id, &sz) || sz == 0u) {
            if (out_missing_vid) *out_missing_vid = req_id;
            return 0;
        }
    }

    /* Audit H-6: Verify Layer 1 movesets_hd also includes Meng Huo's 42nd skill row (#9 >= 2524 B)
     * and Meng Huo's 33 BulletData rows (#1564: native 299-row pack or legacy 266-row signature),
     * preventing half-activated 42-officer runtime when 2-ISO movesets_hd is mixed with leftover
     * menghuo_*.portpak archives. */
    {
        uint32_t skill_id = sm5_exe_remap_tw_entry_id(9u);
        uint32_t skill_sz = 0u;
        if (!vfs_portpak_has_entry(skill_id, &skill_sz) || skill_sz < 2524u) {
            if (out_missing_vid) *out_missing_vid = skill_id;
            return 0;
        }
    }
    {
        uint32_t bd_id = sm5_exe_remap_tw_entry_id(1564u);
        uint32_t bd_sz = 0u;
        if (!vfs_portpak_has_entry(bd_id, &bd_sz)) {
            if (out_missing_vid) *out_missing_vid = bd_id;
            return 0;
        }
        if (bd_sz >= 299u * 96u && (bd_sz % 96u) == 0u) {
            uint8_t row272[96];
            uint32_t f40 = 0u;
            if (!vfs_portpak_read_entry_slice(bd_id, 272u * 96u, 96u, row272)) {
                if (out_missing_vid) *out_missing_vid = bd_id;
                return 0;
            }
            memcpy(&f40, row272 + 0x40u, 4u);
            if (f40 != 0x00000111u || row272[0x0Eu] != 0xFFu) {
                if (out_missing_vid) *out_missing_vid = bd_id;
                return 0;
            }
        } else if (bd_sz == 266u * 96u) {
            uint8_t row7[96];
            uint32_t f40 = 0u;
            if (!vfs_portpak_read_entry_slice(bd_id, 7u * 96u, 96u, row7)) {
                if (out_missing_vid) *out_missing_vid = bd_id;
                return 0;
            }
            memcpy(&f40, row7 + 0x40u, 4u);
            if (f40 != 0x00000111u || row7[0x0Eu] != 0xFFu) {
                if (out_missing_vid) *out_missing_vid = bd_id;
                return 0;
            }
        } else {
            if (out_missing_vid) *out_missing_vid = bd_id;
            return 0;
        }
    }
    return 1;
}

void content_menghuo_register_audio(void)
{
    if (!g_cfg_enable_menghuo || !mh_has_required_assets(NULL)) return;
    aud_combat_mix_register_bank_override(67u, 2121u, 2122u);
    aud_combat_mix_register_se_range(1343u, 1361u, mh_resolve_se_cb);
}

void content_menghuo_register_extensions(void)
{
    if (!g_cfg_enable_menghuo || !mh_has_required_assets(NULL)) {
        content_ui_save_set_menghuo_opts(0, 0);
        return;
    }
    content_ui_save_set_menghuo_opts(g_cfg_enable_menghuo, g_cfg_menghuo_unlock_all);

    content_gallery_set_officer_count(42);
    content_moveset_register_wpn_vid(147u, 2115u, 2118u);
    content_moveset_register_wpn_vid(148u, 2116u, 2119u);
    content_moveset_register_wpn_vid(149u, 2117u, 2120u);
    content_moveset_register_wpn_vid(190u, 2123u, 2124u);
    content_moveset_register_wlview_remap(65u, 33u);
    content_moveset_register_chara_ui_vid((int)sm5_exe_remap_tw_entry_id(154u), 2125);

    for (uint32_t t = 0u; t < 3u; ++t) {
        uint16_t uv8[8] = { 52u, 52u, 0u, (uint16_t)(t * 168u), 256u, 168u, 256u, 512u };
        content_moveset_set_camp_wpn_uv(144u + t, uv8);
    }
}

/* Compile-time layout assertions for inline assembly offsets into g_port_diag */

/* ---- Meng Huo Zero-Collision ID Constants (matches tools/build_menghuo_hd.py) ---- */
#define MH_CID                  41
#define MH_MODEL_ID             73
#define MH_MOTION_ID            65
#define MH_TEX_KEY_1P           200
#define MH_TEX_KEY_2P           201
#define MH_VOICE_GROUP          54
#define MH_SE_BANK_ID           67
#define MH_SE_ID_BASE           1343u  /* 0x53F..0x551: skips vanilla 0x53E (1342) empty sentinel! */
#define MH_SE_ID_END            1361u
#define MH_WPN_ID_T0            144u   /* weapon_group 48 * 3 */
#define MH_COCONUT_MODEL_ID     190u

#define MH_VID_BODY_G1M         2110u
#define MH_VID_BODY_G1T_1P      2111u
#define MH_VID_BODY_G1T_2P      2112u
#define MH_VID_MOVESET          2113u
#define MH_VID_PREVIEW          2114u
#define MH_VID_SE_BANK67_HBW    2121u
#define MH_VID_SE_BANK67_DBW    2122u

/* ---- Externalized Zero-Collision Static Tables (~11.8 KB resident) ---- */
static uint32_t                g_mh_skill_table_ext[42][49];
static uint16_t                g_mh_base_stats_ext[42 * 4];
static const char             *g_mh_weapon_names_ext[175]; /* [0..173] weapons + [174]="" empty-slot safety */
static float                   g_mh_char_ref_height_ext[74];
static uint32_t                g_mh_motion_base_ext[66];
/* M7.3: Externalized #32 charasel_t.lzp portrait UV (42x16B) & AnchorX (42x4B) tables */
static uint16_t                g_mh_charasel_uv_ext[42][8];
static float                   g_mh_charasel_anchor_ext[42];
/* M7.3: Externalized CCampRoutine Gallery arrays (48 slots, replaces +0x104B4/+0x10558; fixes M7-G2 overflow!) */
/* M7.4: Externalized #38 dictionary_t.lzp portrait UV (42x16B), battle thumbnail UV (29x16B) & chronology bust map (42B) */
static uint16_t                g_mh_dict_portrait_uv_ext[42][8];
static uint16_t                g_mh_dict_battle_uv_ext[29][8];
static uint8_t                 g_mh_dict_chronology_bust_ext[42];

/* Shared generic motion row for motion_id=65 (horse/swim/ladder -> variant 2, matching heavy heroes) */
const uint8_t __attribute__((used)) k_mh_ptn_row[12] = {
    2u, 2u, 2u, 2u, 255u, 255u, 255u, 255u, 255u, 255u, 255u, 255u
};

/* Extended CommonWeaponModelIds (10 vanilla + 190 W205_Coconut0 + 148 W203_Palm + 149 W204_Mushroom) */
static const uint8_t g_mh_common_wpn_models_13[13] = {
    162u, 165u, 168u, 174u, 177u, 183u, 186u, 189u, 193u, 194u,
    MH_COCONUT_MODEL_ID, 148u, 149u
};

/* #5 station_*.lzp tex[station_ext_tex_base + 2] (TW: tex[37], EN: tex[41], 1024x512 DXT5 2x HD):
 * { tex_idx, tex_idx, x, y, w, h, tex_w, tex_h } */
static uint16_t g_mh_tex_diamond_rect[8]   = { 37u, 37u,   0u,   0u, 256u, 256u, 1024u, 512u };
static uint16_t g_mh_tex_dialog_rect[8]    = { 37u, 37u, 256u,   0u, 512u, 256u, 1024u, 512u };
static uint16_t g_mh_tex_nameplate_rect[8] = { 37u, 37u,   0u, 256u, 512u, 176u, 1024u, 512u };

/* ---- Trampolines & Original Targets (referenced from inline asm) ---- */
static void     *g_mh_tramp_map_char_tex        __attribute__((used)) = NULL;
static uintptr_t g_mh_orig_ensure_unit_motion   __attribute__((used)) = 0u;
static void     *g_mh_tramp_select_icon         __attribute__((used)) = NULL;
static void     *g_mh_tramp_face_icon           __attribute__((used)) = NULL;
static void     *g_mh_tramp_nameplate           __attribute__((used)) = NULL;
static void     *g_mh_tramp_can_play_se         __attribute__((used)) = NULL;
static void     *g_mh_tramp_gallery_voice_map   __attribute__((used)) = NULL;
static void     *g_mh_tramp_challenge_eye       __attribute__((used)) = NULL;

/* ---- Assembly Stubs ---- */
extern void port_mh_stub_ptn_resolve_row(void);
extern void port_mh_stub_map_char_tex(void);
extern void port_mh_stub_ensure_char_model_vid(void);
extern void port_mh_stub_ensure_char_tex_vid(void);
extern void port_mh_stub_char_tex_flags_next(void);
extern void port_mh_stub_wpn_lod_group(void);
extern void port_mh_stub_ensure_unit_motion_vid(void);
extern void port_mh_stub_ensure_preview_motion_vid(void);
extern void port_mh_stub_copy_player_to_model_bank(void);
extern void port_mh_stub_copy_player_to_motion_bank(void);
extern void port_mh_stub_load_stage_models_hero73(void);
extern void port_mh_stub_spawn_act_costume73(void);
extern void port_mh_stub_load_battle_unit_cid(void);
extern void port_mh_stub_load_battle_unit_motion(void);
extern void port_mh_stub_weapon_override_4_5(void);
extern void port_mh_stub_result_commit_copy(void);
extern void port_mh_stub_init_officer_save_wpn(void);
extern void port_mh_stub_select_icon(void);
extern void port_mh_stub_face_icon(void);
extern void port_mh_stub_nameplate(void);
extern void port_mh_stub_check_bank_port4(void);
extern void port_mh_stub_release_bank_port4(void);
extern void port_mh_stub_voice2d_col15_16(void);
extern void port_mh_stub_voice3d_col15_16(void);
extern void port_mh_stub_dispatch_se2d_id(void);
extern void port_mh_stub_dispatch_se3d_id(void);
extern void port_mh_stub_can_play_se(void);
extern void port_mh_stub_dlg_sub3_vgrp(void);
extern void port_mh_stub_dlg_sub4_vgrp(void);
extern void port_mh_stub_dlg_sub5_vgrp(void);
extern void port_mh_stub_gallery_voice_map(void);
extern void port_mh_stub_victory_voice(void);
extern void port_mh_stub_defeat_voice(void);
extern void port_mh_stub_kill_cam_73(void);
extern void port_mh_stub_npc_horse_65(void);
extern void port_mh_stub_npc_mot_mem_65(void);
extern void port_mh_stub_bheap_oom_unlock(void);
extern void port_mh_stub_cloth_sort_key_73(void);
extern void port_mh_stub_officer_mdl73_esi(void);
extern void port_mh_stub_officer_mdl73_esi_xmm0(void);
extern void port_mh_stub_officer_mdl73_ecx(void);
extern void port_mh_stub_officer_mdl73_ebx(void);
extern void port_mh_stub_bullet_prop_probe(void);
/* M7.3 Assembly Stubs */
extern void port_mh_stub_ribbon_cell_mh(void);
extern void port_mh_stub_ribbon_sel_mh(void);
extern void port_mh_stub_gallery_find_next(void);
extern void port_mh_stub_camp_build_submenu(void);
extern void port_mh_stub_challenge_eye_strip(void);
/* M7.4 Assembly Stubs */
extern void port_mh_stub_dict_relocate_dicc(void);
extern void port_mh_stub_dict_relocate_dicc_ecx(void);

/* ============================================================================
 * Patch Verification Helpers
 * ============================================================================ */

static int mh_patch_u8(uintptr_t insn_va, const uint8_t *expected, size_t len,
                       size_t imm_off, uint8_t new_val) {
    if (!cnt_verify_bytes(insn_va, expected, len)) {
        SM5_LOGE("menghuo", "byte mismatch at 0x%08X", (unsigned)insn_va);
        return 0;
    }
    return mh_write_bytes(insn_va + imm_off, &new_val, 1u);
}

static int mh_patch_u32(uintptr_t insn_va, const uint8_t *expected, size_t len,
                        size_t imm_off, uint32_t new_val) {
    return cnt_patch_imm32_ex(insn_va, expected, len, imm_off, new_val, "menghuo");
}

/* ============================================================================
 * C Helpers Called by Hooks & Detours
 * ============================================================================ */

/* MH-T2: Replacement for RG_SkillTree_GetRow_R157 (0x00423CA0, __cdecl) */
static char * __cdecl port_mh_get_skill_row_c(int n_officer_index) {
    if ((uint32_t)n_officer_index >= 42u) {
        n_officer_index = 0;
    }
    return (char *)&g_mh_skill_table_ext[n_officer_index][0];
}

/* x86-32 MSVC ABI treats xmm0..xmm7 as caller-saved; GCC (-msse2 -mfpmath=sse)
 * MUST be told every inline-asm call to a game function clobbers them, otherwise
 * GCC caches local floats (e.g. py/fx/fz/rad/1.0f) in XMM regs across the call! */
#define MH_CLOBBER_XMM "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7"

/* Helper calling vanilla RG_MusouOfficerSave_Init_R166 (0x0060F420: eax=p_save, edi=officer_id) */
static void call_vanilla_init_officer_save(void *p_save, int officer_id) {
    __asm__ __volatile__ (
        "call %2\n"
        : "+a" (p_save)
        : "D" (officer_id), "r" ((uintptr_t)g_va.menghuo.fn_init_officer_save)
        : "ecx", "edx", MH_CLOBBER_XMM, "memory", "cc"
    );
}

/* MH-S1: Replacement for RG_GameData_LoadPlayerOfficerSave_R166 (0x004041C0, __stdcall, ret 8) */
static char * __stdcall port_mh_load_player_officer_save_c(int32_t *p_game_data, int32_t n_player_idx) {
    if (!p_game_data || (uint32_t)n_player_idx >= 2u) return NULL;

    /* Optional M7.2 debug force overrides (disabled by default: -1) */
    if (n_player_idx == 0 && g_cfg_mh_force_char1p >= 0) {
        p_game_data[423] = g_cfg_mh_force_char1p;
    } else if (n_player_idx == 1 && g_cfg_mh_force_char2p >= 0) {
        p_game_data[424] = g_cfg_mh_force_char2p;
        p_game_data[422] = 2;
    }

    int32_t cid = p_game_data[423 + n_player_idx];
    content_officer_save_t *dst = (content_officer_save_t *)&p_game_data[42 * n_player_idx];

    if (cid < 0 || cid >= 42) {
        call_vanilla_init_officer_save(dst, 0);
        p_game_data[425 + n_player_idx] = 8;
        return (char *)dst;
    }

    content_officer_save_t *src = content_save_get_officer_ptr(NULL, cid);
    if (!src) {
        call_vanilla_init_officer_save(dst, 0);
        p_game_data[425 + n_player_idx] = 8;
        return (char *)dst;
    }
    memcpy(dst, src, sizeof(content_officer_save_t));

    if (cid == MH_CID) {
        if (g_cfg_mh_force_wpn_tier >= 0 && g_cfg_mh_force_wpn_tier <= 2) {
            uint32_t slot = dst->equipped_weapon_slot;
            if (slot >= 8u) slot = 0u;
            dst->weapons[slot].weapon_id = MH_WPN_ID_T0 + (uint32_t)g_cfg_mh_force_wpn_tier;
        }
        if (g_cfg_mh_force_costume >= 0 && g_cfg_mh_force_costume <= 1) {
            dst->costume_idx = (uint32_t)g_cfg_mh_force_costume;
        }
        SM5_LOGD("menghuo", "menghuo[S1]: loaded %dP Meng Huo save (lv=%u, costume=%u, wpn=%u)",
                  (int)(n_player_idx + 1), (unsigned)dst->level, (unsigned)dst->costume_idx,
                  (unsigned)dst->weapons[dst->equipped_weapon_slot & 7u].weapon_id);
    }
    return (char *)src;
}

/* MH-S1/S5 guard: Result commit officer writeback @ 0x0042CCD0 (protects Zhao Yun slot 0!)
 * NOTE (M7.3 bugfix): 0x0042CCA0 runs in CResultRoutine state 7 BEFORE the state 8 Save/Don't-Save
 * confirm dialog! Vanilla writes to live RAM (KsgTableSet) ONLY here and NEVER flushes to disk
 * until the player explicitly chooses Save (port_save_write_wrapper @ 0x00403207). Do NOT call
 * port_save_flush_sidecar() here so "Don't Save" matches vanilla: kept in RAM while playing,
 * discarded on restart/reload! */
void __cdecl __attribute__((used)) port_mh_result_commit_copy_c(void *p_tableset, const content_officer_save_t *p_src) {
    if (!p_src) return;
    int cid = (int)p_src->officer_id;
    content_officer_save_t *dst = content_save_get_officer_ptr(p_tableset, cid);
    if (!dst) return;
    memcpy(dst, p_src, sizeof(content_officer_save_t));
    if (cid == MH_CID) {
        SM5_LOGD("menghuo", "menghuo[Result]: committed Meng Huo save to RAM (lv=%u, exp=%u, wpn0=%u; disk flush deferred to Save confirm)",
                  (unsigned)dst->level, (unsigned)dst->exp, (unsigned)dst->weapons[0].weapon_id);
    }
}

/* MH-S6: Helper calling GG_KsgPrimSprt_SetTexAtlasGridCellUV_R220 (0x00567810) for #5 tex[37] */
static void call_set_tex_atlas_grid_uv(uint32_t p_atlas, const uint16_t *p_rect, void *p_out) {
    uint32_t d_tmp = p_atlas;
    const uint16_t *c_tmp = p_rect;
    __asm__ __volatile__ (
        "push 0\n"
        "push 1\n"
        "push 1\n"
        "call %3\n"
        : "+d" (d_tmp), "+c" (c_tmp)
        : "S" (p_out), "r" ((uintptr_t)g_va.menghuo.fn_set_atlas_grid_uv)
        : "eax", MH_CLOBBER_XMM, "memory", "cc"
    );
}

uint32_t __cdecl __attribute__((used)) port_mh_draw_station_tex37_c(
        uint32_t *pp_atlas, uint8_t *p_out, const float *p_pos, const float *p_size,
        int kind, uint8_t alpha) {
    if (!pp_atlas || !*pp_atlas || !p_out || !p_pos || !p_size) return 0u;
    uint32_t p_atlas = *pp_atlas;
    int32_t tex_cnt = *(const int32_t *)(uintptr_t)(p_atlas + 8u);
    if (tex_cnt <= (int32_t)g_sm5_mh_station_tex_idx) {
        /* Fallback if #5 station_*.lzp ext tex is absent: hide sprite safely */
        p_out[4] |= 0x80u;
        return 0u;
    }

    const uint16_t *rect = (kind == 0) ? g_mh_tex_diamond_rect
                         : (kind == 1) ? g_mh_tex_dialog_rect
                                       : g_mh_tex_nameplate_rect;
    p_out[4] &= (uint8_t)~0x80u;
    call_set_tex_atlas_grid_uv(p_atlas, rect, p_out);

    float x0 = p_pos[0];
    float y0 = p_pos[1];
    float x1 = x0 + p_size[0];
    float y1 = y0 + p_size[1];
    *(float *)(p_out + 0x20) = x0;
    *(float *)(p_out + 0x24) = y0;
    *(float *)(p_out + 0x28) = x1;
    *(float *)(p_out + 0x2C) = y1;
    if (kind == 0) {
        p_out[0x1F] = alpha;
    }

    InterlockedIncrement(&g_sm5_mh_stat_icon_draws);
    uint32_t bits = 0u;
    memcpy(&bits, &x1, 4);
    return bits;
}

/* MH-S7: 0x0059DB40 (ResolveSeIdToPortSlot_S251) is now unified in port_audio.c A-H5
 * (handles both Meng Huo 1343..1361 and M8.1 Zhang He 1362 / Yueying 1363 with 0 VA conflict). */

/* Helper calling RG_CSEManager_CountSlotsBySeId_R252 (0x0059E0F0: ecx=p_se_mgr, edx=se_id -> eax) */
static uint32_t call_count_slots_by_se_id(const void *p_se_mgr, uint32_t se_id) {
    uint32_t res = 0u;
    const void *c_tmp = p_se_mgr;
    uint32_t d_tmp = se_id;
    __asm__ __volatile__ (
        "call %3\n"
        : "=a" (res), "+c" (c_tmp), "+d" (d_tmp)
        : "r" ((uintptr_t)g_va.menghuo.fn_count_slots_by_se)
        : MH_CLOBBER_XMM, "memory", "cc"
    );
    return res;
}

/* MH-S7: CanPlaySeId handler for Meng Huo SE IDs 1343..1361 (mirrors hero voice_group 0..40 rules) */
uint8_t __cdecl __attribute__((used)) port_mh_can_play_se_c(
        const uint32_t *p_play_req, const void *p_se_mgr) {
    typedef const uint32_t * (__cdecl *fn_rt_t)(void);
    uint32_t n_se_id = p_play_req[0];
    uint32_t n_flags = p_play_req[4];
    const uint32_t *p_rt = ((fn_rt_t)g_va.scenario.fn_get_stage_rt)();
    if (p_rt && ((*p_rt) & 8u) != 0u) {
        return 1u; /* Cutscene/pause voice filter allows officer shouts */
    }
    if ((n_flags & 1u) == 0u) {
        if (call_count_slots_by_se_id(p_se_mgr, n_se_id) >= 1u) {
            return 0u; /* Same-SE concurrency limit = 1 for hero shouts */
        }
    }
    return 1u;
}

/* MH-S7: Gallery Voice Test mapping for cid=41 -> voice_ext.bin 4601..4651
 * Matches build_menghuo_hd.py: sub[3] 30 lines (4601..4630), sub[4] 14 lines (4631..4644),
 * sub[5] 7 lines (4645..4651). */
int __cdecl __attribute__((used)) port_mh_gallery_voice_map_c(int entry_idx) {
    static const uint8_t k_sub3_map[27] = {
         0,  1,  2,  3,  4,  5,  6,  7,  8,  9,
        10, 11, 12, 13, 14, 15, 16, 17, 19, 20,
        21, 22, 23, 25, 26, 27, 29
    };
    if (entry_idx >= 15 && entry_idx <= 41) {
        return 4601 + (int)k_sub3_map[entry_idx - 15];
    }
    if (entry_idx >= 44 && entry_idx < 44 + 14) {
        return 4631 + (entry_idx - 44);
    }
    if (entry_idx == 91) {
        return 4601 + 18;
    }
    /* entry_idx 86..90 -> sub[5][0..4]; 92 -> sub[5][5]; 93 -> sub[5][6] (4645..4651) */
    if (entry_idx >= 86 && entry_idx <= 93) {
        int sub5_i = entry_idx - 86;
        if (entry_idx > 91) sub5_i--; /* 91 is sub[3][18] */
        if (sub5_i >= 0 && sub5_i < 7) {
            return 4645 + sub5_i;
        }
    }
    return 0;
}

/* ---- MH-M4h: Radial/forward prop-hit probe for Meng Huo shockwaves (0x2100) & bone-attached charges (0x22000) ---- */
static uint8_t mh_call_trace_attack_segment(const float *p_a, const float *p_b, void **pp_out) {
    uint8_t hit = 0u;
    const float *c_b = p_b;
    void **d_out = pp_out;
    const float *di_a = p_a;
    *pp_out = NULL;
    __asm__ __volatile__ (
        "push %2\n"
        "push %1\n"
        "call dword ptr [%4]\n"
        "add  esp, 8\n"
        : "=a" (hit), "+c" (c_b), "+d" (d_out), "+D" (di_a)
        : "m" (g_va.menghuo.fn_trace_atk_seg)
        : MH_CLOBBER_XMM, "memory", "cc"
    );
    return hit;
}

static void *mh_call_get_act_slot_by_id(int32_t entity_id) {
    uint32_t res = (uint32_t)entity_id;
    __asm__ __volatile__ (
        "call dword ptr [%1]\n"
        : "+a" (res)
        : "m" (g_va.menghuo.fn_get_act_slot_by_id)
        : "ecx", "edx", MH_CLOBBER_XMM, "memory", "cc"
    );
    return (void *)(uintptr_t)res;
}

static uint8_t mh_call_stage_prop_can_be_damaged(void *p_attacker, void *p_prop, uint32_t faction_mask) {
    uint8_t ok = 0u;
    uint32_t d_mask = faction_mask;
    __asm__ __volatile__ (
        "push %1\n"
        "call dword ptr [%4]\n"
        "add  esp, 4\n"
        : "=a" (ok), "+d" (d_mask)
        : "D" (p_attacker), "S" (p_prop), "m" (g_va.menghuo.fn_prop_can_be_dmg)
        : "ecx", MH_CLOBBER_XMM, "memory", "cc"
    );
    return ok;
}

static float mh_call_calc_damage_prop_hit(const void *p_move_row, void *p_attacker) {
    struct {
        uint32_t vftable;
        float    f_damage;
    } dmg_obj;
    dmg_obj.vftable = 0u;
    dmg_obj.f_damage = 1.0f;
    const void *d_row = p_move_row;
    __asm__ __volatile__ (
        "xor  eax, eax\n"
        "call dword ptr [%3]\n"
        : "+d" (d_row)
        : "D" (&dmg_obj), "S" (p_attacker), "m" (g_va.menghuo.fn_prop_set_hit_flag)
        : "eax", "ecx", MH_CLOBBER_XMM, "memory", "cc"
    );
    return dmg_obj.f_damage;
}

static void mh_call_stage_prop_apply_hit(void *p_prop, float f_damage) {
    void *a_prop = p_prop;
    uint32_t d_bits = 0u;
    memcpy(&d_bits, &f_damage, 4u);
    __asm__ __volatile__ (
        "push %1\n"
        "call dword ptr [%2]\n"
        : "+a" (a_prop), "+d" (d_bits)
        : "m" (g_va.menghuo.fn_prop_apply_hit)
        : "ecx", MH_CLOBBER_XMM, "memory", "cc"
    );
}

static void mh_call_play_prop_hit_se(void *p_prop, uint32_t eff_id, const float *p_pos) {
    void *c_prop = p_prop;
    uint32_t d_eff = eff_id;
    const float *a_pos = p_pos;
    __asm__ __volatile__ (
        "push %2\n"
        "call dword ptr [%3]\n"
        : "+c" (c_prop), "+d" (d_eff), "+a" (a_pos)
        : "m" (g_va.menghuo.fn_play_prop_hit_se)
        : MH_CLOBBER_XMM, "memory", "cc"
    );
}

static void mh_call_spawn_prop_hit_effect(void *p_prop, const void *p_dmg_row, const float *p_pos) {
    void *c_prop = p_prop;
    const void *a_row = p_dmg_row;
    const float *d_pos = p_pos;
    __asm__ __volatile__ (
        "push %2\n"
        "push %1\n"
        "call dword ptr [%3]\n"
        : "+c" (c_prop), "+a" (a_row), "+d" (d_pos)
        : "m" (g_va.menghuo.fn_spawn_prop_hit_fx)
        : MH_CLOBBER_XMM, "memory", "cc"
    );
}

static void *mh_trace_segment_both(const float *p_a, const float *p_b) {
    void *hit_obj = NULL;
    if (mh_call_trace_attack_segment(p_a, p_b, &hit_obj) && hit_obj) return hit_obj;
    if (mh_call_trace_attack_segment(p_b, p_a, &hit_obj) && hit_obj) return hit_obj;
    return NULL;
}

void __cdecl __attribute__((used)) port_mh_bullet_probe_prop_c(uint8_t *p_bullet) {
    if (!p_bullet) return;
    if (*(void *const *)(uintptr_t)g_va.scenario.dat_landscape_ptr == NULL) return; /* RVG_LandscapePtr_R97 */
    if (*(void *const *)(p_bullet + 0x64u) != NULL) return;      /* Already hit a prop */

    const uint8_t *p_tech_def = *(const uint8_t *const *)(p_bullet + 0x70u);
    if (!p_tech_def) return;
    uint32_t f40 = *(const uint32_t *)(p_tech_def + 0x40u);

    int16_t owner_slot = *(const int16_t *)(p_bullet + 0x78u);
    uint8_t *p_attacker = NULL;
    uint32_t uc_cap = 150u;
    content_scenario_get_unitcap_p1(NULL, &uc_cap, NULL);
    if (owner_slot >= 0 && (uint32_t)owner_slot < uc_cap) {
        p_attacker = (uint8_t *)mh_call_get_act_slot_by_id((int32_t)owner_slot);
    }

    float yaw = p_attacker ? *(const float *)(p_attacker + 0x28u) : *(const float *)(p_bullet + 0x14u);
    float fx = sinf(yaw);
    float fz = cosf(yaw);

    float bx = *(const float *)(p_bullet + 0x00u);
    float by = *(const float *)(p_bullet + 0x04u);
    float bz = *(const float *)(p_bullet + 0x08u);
    float py = ((f40 & 0x00020000u) && p_attacker)
             ? (*(const float *)(p_attacker + 0x18u) + 70.0f)
             : (by + 50.0f);

    float rad = (float)(*(const uint16_t *)(p_tech_def + 0x44u));
    if ((f40 & 0x00000008u) != 0u) {
        float t = *(const float *)(p_bullet + 0x6Cu); /* f_range_curr */
        if (t < 1.0f) t = 1.0f;
        rad *= t;
    }
    if (rad < 80.0f)  rad = 80.0f;
    if (rad > 420.0f) rad = 420.0f;

    void *p_prop = NULL;
    float seg_a[4], seg_b[4];
    if ((f40 & 0x00020000u) != 0u) {
        /* Bone-attached charge bullet (e.g. act 350 Dash Heavy BUL199): probe forward by w0 radius */
        seg_a[0] = bx - fx * 30.0f; seg_a[1] = py; seg_a[2] = bz - fz * 30.0f; seg_a[3] = 1.0f;
        seg_b[0] = bx + fx * rad;   seg_b[1] = py; seg_b[2] = bz + fz * rad;   seg_b[3] = 1.0f;
        p_prop = mh_trace_segment_both(seg_a, seg_b);
    } else {
        /* Stationary shockwave (0x2100): probe forward-back diameter, then left-right diameter */
        seg_a[0] = bx - fx * rad; seg_a[1] = py; seg_a[2] = bz - fz * rad; seg_a[3] = 1.0f;
        seg_b[0] = bx + fx * rad; seg_b[1] = py; seg_b[2] = bz + fz * rad; seg_b[3] = 1.0f;
        p_prop = mh_trace_segment_both(seg_a, seg_b);
        if (!p_prop) {
            float rx = fz, rz = -fx;
            seg_a[0] = bx - rx * rad; seg_a[1] = py; seg_a[2] = bz - rz * rad; seg_a[3] = 1.0f;
            seg_b[0] = bx + rx * rad; seg_b[1] = py; seg_b[2] = bz + rz * rad; seg_b[3] = 1.0f;
            p_prop = mh_trace_segment_both(seg_a, seg_b);
        }
    }
    if (!p_prop) return;

    uint32_t faction_mask = (uint32_t)(*(const uint8_t *)(p_bullet + 0x76u));
    if (!mh_call_stage_prop_can_be_damaged(p_attacker, p_prop, faction_mask)) return;

    const void *p_attack_source = *(const void *const *)(p_bullet + 0x80u);
    const void *p_dmg_row = p_tech_def;
    if (p_attack_source && ((*(const uint32_t *)p_attack_source) & 0x04000000u) != 0u) {
        p_dmg_row = p_attack_source;
    }

    float f_damage = mh_call_calc_damage_prop_hit(p_dmg_row, p_attacker);
    if ((f40 & 0x00200000u) != 0u) {
        f_damage *= 2.0f;
    }
    mh_call_stage_prop_apply_hit(p_prop, f_damage);

    float hit_pos[4] = {
        bx + fx * (rad * 0.5f),
        py,
        bz + fz * (rad * 0.5f),
        1.0f
    };
    uint8_t eff_id = *(const uint8_t *)(p_tech_def + 0x31u);
    if (eff_id > 0x14u && p_attack_source) {
        /* Fallback to parent ATK row's prop_hit_se_id (e.g. PS3[77]->PC[231] has BulletData+0x31=0xFF
         * while ATK[8/39/77/84] carry 0x09); 0x576C50 still remaps wooden gates to 17 (SE 282). */
        eff_id = *(const uint8_t *)((const uint8_t *)p_attack_source + 0x31u);
    }
    if (eff_id <= 0x14u) {
        mh_call_play_prop_hit_se(p_prop, (uint32_t)eff_id, hit_pos);
    }
    mh_call_spawn_prop_hit_effect(p_prop, p_dmg_row, hit_pos);

    *(void **)(p_bullet + 0x64u) = p_prop;
}

/* ---- M7.3 MH-S3: Gallery externalized 42-officer navigation (0x005E3A80) & submenu (0x005E4A00) ---- */
uint32_t __cdecl __attribute__((used)) port_mh_gallery_find_next_c(
        const uint32_t *p_camp_ctx, int n_direction) {
    if (!p_camp_ctx) return 0u;
    const sm5_content_offsets_t *co = &cnt_exe_profile()->content_offs;
    uint32_t gal_base = co->camp_gal_base_off ? co->camp_gal_base_off : 0x10460u;
    const uint32_t *gb = (const uint32_t *)((const uint8_t *)p_camp_ctx + gal_base);
    uint32_t n_tab   = gb[2]; /* +0x08 (TW 0x10468, EN 0x13014) */
    uint32_t cur_cid = gb[5]; /* +0x14 (TW 0x10474, EN 0x13020) */
    int cur_idx = -1;
    for (int i = 0; i < 42; ++i) {
        if (content_gallery_get_officer_order_buf()[i] == cur_cid) {
            cur_idx = i;
            break;
        }
    }
    if (cur_idx < 0) return 0u;

    int idx = cur_idx;
    for (int step = 0; step < 42; ++step) {
        if (n_direction != 0) {
            idx = (idx >= 41) ? 0 : (idx + 1);
        } else {
            idx = (idx <= 0) ? 41 : (idx - 1);
        }
        uint32_t cid = content_gallery_get_officer_order_buf()[idx];
        if (n_tab <= 5u && cid < 42u && (content_gallery_get_officer_flags_buf()[cid] & (1u << n_tab)) != 0u) {
            return cid;
        }
    }
    return cur_cid;
}

uint32_t __cdecl __attribute__((used)) port_mh_camp_build_submenu_c(
        int n_officer_id, uint32_t *p_camp_ctx) {
    if (!p_camp_ctx) return 0u;
    const sm5_content_offsets_t *co = &cnt_exe_profile()->content_offs;
    uint32_t gal_base = co->camp_gal_base_off ? co->camp_gal_base_off : 0x10460u;
    uint32_t *gb = (uint32_t *)((uint8_t *)p_camp_ctx + gal_base);
    uint32_t flags = ((uint32_t)n_officer_id < 42u) ? content_gallery_get_officer_flags_buf()[n_officer_id] : 0u;
    uint32_t *p_row_out = gb + 17; /* +0x44 (TW 0x104A4, EN 0x13050) */
    int n_row_count = 0;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if ((flags & (4u << i)) != 0u) {
            p_row_out[n_row_count++] = i;
        }
    }
    gb[16] = (uint32_t)n_row_count; /* +0x40 (TW 0x104A0, EN 0x1304C) */

    uint8_t *p_ui_list = (uint8_t *)(uintptr_t)gb[0]; /* +0x00 (TW 0x10460, EN 0x1300C) */
    if (!p_ui_list) return 0u;
    *(uint32_t *)(p_ui_list + 6492u) = 0u;
    *(uint32_t *)(p_ui_list + 6496u) = 11u;
    *(uint32_t *)(p_ui_list + 6500u) = 0u;
    p_ui_list[6504u] = 0u;
    p_ui_list[6505u] = 0u;
    p_ui_list[6506u] = 0u;
    *(uint32_t *)(p_ui_list + 6508u) = 0u;
    *(uint32_t *)(p_ui_list + 6728u) = 9u;
    *(uint32_t *)(p_ui_list + 6732u) = 9u;

    uint32_t last_entry = (uint32_t)(uintptr_t)p_ui_list;
    for (int r = 0; r < n_row_count; ++r) {
        uint8_t *p_panel = (uint8_t *)(uintptr_t)gb[0];
        uint32_t v9 = *(const uint32_t *)(p_panel + 24u);
        uint32_t cur_cnt = *(uint32_t *)(p_panel + 6492u);
        uint8_t *entry = p_panel + 6512u + cur_cnt * 24u;
        *(uint32_t *)(entry + 0u)  = gb[17 + r] + 3u;
        *(uint32_t *)(entry + 4u)  = 8u;
        *(uint32_t *)(entry + 8u)  = 0u;
        *(uint32_t *)(entry + 12u) = v9;
        *(uint32_t *)(entry + 16u) = v9;
        entry[20u] = 1u;
        *(uint32_t *)(p_panel + 6492u) = cur_cnt + 1u;
        last_entry = (uint32_t)(uintptr_t)entry;
    }

    gb[6] = 0u; /* +0x18 (TW 0x10478, EN 0x13024) */
    int32_t *p_ui_dw = (int32_t *)(uintptr_t)gb[0];
    p_ui_dw[1682] = 0;
    if (p_ui_dw[1623] > 0 && p_ui_dw[1683] != 0) {
        p_ui_dw[1630] = 0;
    }
    return last_entry;
}

/* ---- M7.4 MH-S8: Dynamic DICC pointer relocation + 4 x dict_tab_count bucket counter ----
 * Stock unrolls 65x5 = 325 entries (TW: 4x24 Zhuyin buckets = 0x180 B, esi=p_dict;
 * EN: 4x10 Alpha buckets = 0xA0 B, ecx=p_dict). Replacing with a dynamic count loop
 * cleanly supports 331 officers on all languages with 0 ns/frame (runs once on Dictionary entry). */
uint32_t __cdecl __attribute__((used)) port_mh_dict_relocate_dicc_c(uint32_t *p_dict) {
    if (!p_dict) return 0u;
    uint32_t sub1 = p_dict[2]; /* +0x08: DICC sub-table base */
    if (!sub1) return 0u;
    const sm5_content_offsets_t *co = &cnt_exe_profile()->content_offs;
    uint32_t tab_cnt = co->dict_tab_count ? co->dict_tab_count : 24u;
    uint32_t *buckets = (uint32_t *)((uint8_t *)p_dict + 0x54u);
    memset(buckets, 0, 4u * tab_cnt * sizeof(uint32_t));

    uint32_t cnt = *(const uint32_t *)(uintptr_t)(sub1 + 4u);
    uint32_t *p_entry = (uint32_t *)(uintptr_t)(sub1 + 16u);
    uint32_t last_bucket_va = (uint32_t)(uintptr_t)buckets;
    for (uint32_t i = 0u; i < cnt; ++i) {
        p_entry[0] += sub1; /* hdr struct */
        p_entry[1] += sub1; /* officer name */
        p_entry[2] += sub1; /* reading */
        p_entry[3] += sub1; /* biography */
        const uint8_t *hdr = (const uint8_t *)(uintptr_t)p_entry[0];
        uint32_t tab = hdr[0x55u];
        uint32_t fac = hdr[0x56u];
        if (fac < 4u && tab < tab_cnt) {
            uint32_t idx = tab + tab_cnt * fac;
            buckets[idx] += 1u;
            last_bucket_va = (uint32_t)(uintptr_t)&buckets[idx];
        }
        p_entry += 5; /* 20B stride per DICC entry */
    }
    return last_bucket_va;
}

/* ---- M7.3 MH-S9: Challenge Mode 3-segment feathered 2x HD eye-strip (#41 challenge_t tex[2]) ---- */
uint32_t __cdecl __attribute__((used)) port_mh_draw_challenge_eye_tex2_c(
        uint32_t p_rank_ui, uint8_t *p_quad, float f_row_height,
        uint32_t n_color_index, float f_x, float f_y) {
    if (!p_rank_ui || !p_quad) return 0u;
    uint32_t p_atlas = *(const uint32_t *)(uintptr_t)p_rank_ui;
    if (!p_atlas) return 0u;
    int32_t tex_cnt = *(const int32_t *)(uintptr_t)(p_atlas + 8u);
    const uint32_t *tex_arr = *(const uint32_t *const *)(uintptr_t)(p_atlas + 0x10u);
    if (!tex_arr) return 0u;
    uint32_t tex_ptr = (tex_cnt > 2) ? tex_arr[2] : tex_arr[1];

    /* tex[2] is 512x128 DXT1 with 2x HD 400x80 Meng Huo eye-strip at (0, 0).
     * Mirrors vanilla 0x005FDE40 exact 3-quad layout (68px fade-in + 64px solid + 68px fade-out). */
    const float v0 = (40.0f - f_row_height) / 128.0f;
    const float v1 = v0 + (f_row_height * 2.0f) / 128.0f;
    const float y0 = f_y;
    const float y1 = f_y + f_row_height;
    const uint8_t alpha = (uint8_t)(n_color_index & 0xFFu);

    static const float k_u[4] = {
        0.0f,
        136.0f / 512.0f, /* 0.265625f */
        264.0f / 512.0f, /* 0.515625f */
        400.0f / 512.0f  /* 0.781250f */
    };
    const float xs[4] = { f_x, f_x + 68.0f, f_x + 132.0f, f_x + 200.0f };
    const uint8_t al[3] = { 0u,    alpha, alpha };
    const uint8_t ar[3] = { alpha, alpha, 0u    };

    for (int q = 0; q < 3; ++q) {
        uint8_t *dst = p_quad + (size_t)q * 96u;
        dst[4] &= (uint8_t)~0x80u;
        *(uint32_t *)(dst + 8)  = tex_ptr;
        *(float *)(dst + 12) = k_u[q];     *(float *)(dst + 16) = v0;
        *(float *)(dst + 20) = k_u[q + 1]; *(float *)(dst + 24) = v0;
        *(float *)(dst + 28) = k_u[q];     *(float *)(dst + 32) = v1;
        *(float *)(dst + 36) = k_u[q + 1]; *(float *)(dst + 40) = v1;

        dst[44] = 0xFFu; dst[45] = 0xFFu; dst[46] = 0xFFu; dst[47] = al[q];
        dst[48] = 0xFFu; dst[49] = 0xFFu; dst[50] = 0xFFu; dst[51] = ar[q];
        *(uint32_t *)(dst + 52) = *(const uint32_t *)(dst + 44);
        *(uint32_t *)(dst + 56) = *(const uint32_t *)(dst + 48);

        *(float *)(dst + 60) = xs[q];     *(float *)(dst + 64) = y0;
        *(float *)(dst + 68) = xs[q + 1]; *(float *)(dst + 72) = y0;
        *(float *)(dst + 76) = xs[q];     *(float *)(dst + 80) = y1;
        *(float *)(dst + 84) = xs[q + 1]; *(float *)(dst + 88) = y1;
    }
    InterlockedIncrement(&g_sm5_mh_stat_icon_draws);
    return *(const uint32_t *)(p_quad + 240);
}

/* ---- M7.3 MH-S9: Challenge Mode random enemy officer pool (replaces 0x00430480, __stdcall) ----
 * Includes all 42 playable heroes 0..41 (incl. Meng Huo!), excludes player, already-present
 * officers & Lu Bu (16), and replaces all 331 Challenge placeholder slots via vanilla LCG. */
static void mh_remove_id_from_pool(int32_t *pool, int *p_cnt, int32_t target) {
    int n = *p_cnt;
    for (int i = 0; i < n; ++i) {
        if (pool[i] == target) {
            for (int j = i + 1; j < n; ++j) {
                pool[j - 1] = pool[j];
            }
            *p_cnt = n - 1;
            return;
        }
    }
}

static uint32_t __stdcall port_mh_officer_info_filter_list_c(uint8_t *p_info) {
    int32_t pool[42];
    int cnt = 42;
    for (int i = 0; i < 42; ++i) {
        pool[i] = i;
    }

    const uint8_t *p_pbr = *(const uint8_t *const *)(uintptr_t)g_va.scenario.dat_player_rec_ptr;
    if (p_pbr) {
        mh_remove_id_from_pool(pool, &cnt, *(const int32_t *)(p_pbr + 0x8Cu));
    }

    int32_t *p_row = (int32_t *)(p_info + 420u);
    for (int r = 0; r < 34; ++r) {
        if (p_row[-11] != -1) {
            int32_t v = (*p_row < 0) ? 0 : *p_row;
            if ((uint32_t)v <= 41u) {
                mh_remove_id_from_pool(pool, &cnt, v);
            }
        }
        p_row += 33;
    }

    mh_remove_id_from_pool(pool, &cnt, 16); /* Exclude Lu Bu (vanilla rule) */

    uint32_t lcg = *(volatile uint32_t *)(uintptr_t)PORT_VA_LCG_RAND_STATE;
    p_row = (int32_t *)(p_info + 420u);
    for (int r = 0; r < 34; ++r) {
        if (p_row[-11] != -1) {
            int32_t v = (*p_row < 0) ? 0 : *p_row;
            if (v == 331) {
                int32_t pick_id = 0;
                if (cnt > 0) {
                    int pick_idx = 0;
                    if (cnt >= 2) {
                        lcg = 1103515245u * lcg + 12345u;
                        pick_idx = (int)((lcg >> 16) % (uint32_t)cnt);
                    }
                    pick_id = pool[pick_idx];
                    for (int j = pick_idx + 1; j < cnt; ++j) {
                        pool[j - 1] = pool[j];
                    }
                    --cnt;
                }
                *p_row = pick_id;
            }
        }
        p_row += 33;
    }
    *(volatile uint32_t *)(uintptr_t)PORT_VA_LCG_RAND_STATE = lcg;
    return 0u;
}

/* ============================================================================
 * Inline Assembly Stubs (Intel syntax, 32-bit x86)
 * ============================================================================ */

__asm__(
".text\n"

/* MH-T7: Inline call @ 0x0050A31D (8B) in RG_PtnMotionIndex_ResolveMotionPack_R173
 * Replaces: mov edx, [esp+0x0C]; mov ecx, [edi+edx*4+4]. Stack shifted +4 by call. */
".globl _port_mh_stub_ptn_resolve_row\n"
"_port_mh_stub_ptn_resolve_row:\n"
"    mov  edx, dword ptr [esp + 0x10]\n"
"    cmp  edx, 65\n"
"    je   .L_mh_ptn65\n"
"    mov  ecx, dword ptr [edi + edx*4 + 4]\n"
"    ret\n"
".L_mh_ptn65:\n"
"    mov  ecx, offset _k_mh_ptn_row\n"
"    ret\n"

/* MH-M1a: Detour @ 0x004EFB90 RG_CModelDataMgr_MapCharCostumeTexId_R172
 * ABI: __fastcall eax(ecx=n_char_id, edx=n_costume). */
".globl _port_mh_stub_map_char_tex\n"
"_port_mh_stub_map_char_tex:\n"
"    cmp  ecx, 73\n"
"    jne  .L_mh_mct_orig\n"
"    mov  eax, edx\n"
"    and  eax, 1\n"
"    add  eax, 200\n"
"    ret\n"
".L_mh_mct_orig:\n"
"    jmp  dword ptr [_g_mh_tramp_map_char_tex]\n"

/* MH-M1b: Inline call in EnsureCharModelAndTex: lea esi, [ebp + 0x3A5 + delta] */
".globl _port_mh_stub_ensure_char_model_vid\n"
"_port_mh_stub_ensure_char_model_vid:\n"
"    cmp  ebp, 73\n"
"    je   .L_mh_vid_body\n"
"    mov  esi, dword ptr [_g_sm5_mh_link_id_delta]\n"
"    lea  esi, [ebp + esi + 0x3A5]\n"
"    ret\n"
".L_mh_vid_body:\n"
"    mov  esi, 2110\n"
"    lock inc dword ptr [_g_sm5_mh_stat_model_loads]\n"
"    ret\n"

/* MH-M1c: Inline call in EnsureCharTex: lea esi, [ebp + 0x3ED + delta] */
".globl _port_mh_stub_ensure_char_tex_vid\n"
"_port_mh_stub_ensure_char_tex_vid:\n"
"    cmp  ebp, 200\n"
"    je   .L_mh_vid_tex1p\n"
"    cmp  ebp, 201\n"
"    je   .L_mh_vid_tex2p\n"
"    mov  esi, dword ptr [_g_sm5_mh_link_id_delta]\n"
"    lea  esi, [ebp + esi + 0x3ED]\n"
"    ret\n"
".L_mh_vid_tex1p:\n"
"    mov  esi, 2111\n"
"    lock inc dword ptr [_g_sm5_mh_stat_tex_loads]\n"
"    ret\n"
".L_mh_vid_tex2p:\n"
"    mov  esi, 2112\n"
"    lock inc dword ptr [_g_sm5_mh_stat_tex_loads]\n"
"    ret\n"

/* MH-M1d: Inline call @ 0x004EFC65 (9B) in SetCharTexFlags0x11: add ebx,1; cmp ebx,0A1h
 * Visits 0..161 then jumps directly to 200..201 (Meng Huo 1P/2P) without mutating
 * resident soldier/horse/siege textures 162..184! */
".globl _port_mh_stub_char_tex_flags_next\n"
"_port_mh_stub_char_tex_flags_next:\n"
"    add  ebx, 1\n"
"    cmp  ebx, 162\n"
"    jne  .L_mh_ctf_cmp\n"
"    mov  ebx, 200\n"
".L_mh_ctf_cmp:\n"
"    cmp  ebx, 201\n"
"    ret\n"

/* MH-M1k: Inline call @ 0x004F0A9E (7B) in LoadStageBattleModels weapon -1.5f Mip LOD loop:
 * Replaces: shr eax, 31; xor ecx, ecx; add eax, edx (eax = weapon_id / 3).
 * Maps weapon_group 48 (Meng Huo 144..146) -> 73 to match a_meta_10[0..1] for sharp -1.5f LOD! */
".globl _port_mh_stub_wpn_lod_group\n"
"_port_mh_stub_wpn_lod_group:\n"
"    shr  eax, 31\n"
"    xor  ecx, ecx\n"
"    add  eax, edx\n"
"    cmp  eax, 48\n"
"    jne  .L_mh_wlg_ret\n"
"    mov  eax, 73\n"
".L_mh_wlg_ret:\n"
"    ret\n"

/* MH-M2a: Inline call in EnsureUnitMotion: lea esi, [ebp + 0x4A6 + delta] */
".globl _port_mh_stub_ensure_unit_motion_vid\n"
"_port_mh_stub_ensure_unit_motion_vid:\n"
"    cmp  ebp, 65\n"
"    je   .L_mh_vid_mot\n"
"    mov  esi, dword ptr [_g_sm5_mh_link_id_delta]\n"
"    lea  esi, [ebp + esi + 0x4A6]\n"
"    ret\n"
".L_mh_vid_mot:\n"
"    mov  esi, 2113\n"
"    lock inc dword ptr [_g_sm5_mh_stat_motion_loads]\n"
"    ret\n"

/* MH-M2b: Inline call in EnsurePreviewMotion: lea esi, [ebp + 0x4E7 + delta] */
".globl _port_mh_stub_ensure_preview_motion_vid\n"
"_port_mh_stub_ensure_preview_motion_vid:\n"
"    cmp  ebp, 65\n"
"    je   .L_mh_vid_prev\n"
"    mov  esi, dword ptr [_g_sm5_mh_link_id_delta]\n"
"    lea  esi, [ebp + esi + 0x4E7]\n"
"    ret\n"
".L_mh_vid_prev:\n"
"    mov  esi, 2114\n"
"    lock inc dword ptr [_g_sm5_mh_stat_motion_loads]\n"
"    ret\n"

/* MH-M1e: Replacement for CopyPlayerCharIdsToModelBank @ 0x004F0D60 (edi=p_mgr)
 * Maps cid=41 -> model_id=73 into bank_char_model.a_meta_10[0..1]. */
".globl _port_mh_stub_copy_player_to_model_bank\n"
"_port_mh_stub_copy_player_to_model_bank:\n"
"    mov  ecx, dword ptr [_g_sm5_mh_va_player_rec_ptr]\n"
"    mov  ecx, dword ptr [ecx]\n"
"    push esi\n"
"    mov  esi, dword ptr [ecx + 0x1F0]\n"
"    xor  eax, eax\n"
"    test esi, esi\n"
"    jle  .L_mh_cpm_done\n"
"    add  ecx, 0x8C\n"
".L_mh_cpm_loop:\n"
"    mov  dl, byte ptr [ecx]\n"
"    cmp  dl, 41\n"
"    jne  .L_mh_cpm_store\n"
"    mov  dl, 73\n"
".L_mh_cpm_store:\n"
"    mov  byte ptr [edi + eax + 0x10], dl\n"
"    add  eax, 1\n"
"    add  ecx, 0xF8\n"
"    cmp  eax, esi\n"
"    jl   .L_mh_cpm_loop\n"
".L_mh_cpm_done:\n"
"    pop  esi\n"
"    ret\n"

/* MH-M1f: Replacement for CopyPlayerCharIdsToMotionBank @ 0x004F0600 (edi=p_mgr)
 * Maps cid=41 -> motion_id=65 into bank_motion.a_player_char_ids[0..1]. */
".globl _port_mh_stub_copy_player_to_motion_bank\n"
"_port_mh_stub_copy_player_to_motion_bank:\n"
"    mov  ecx, dword ptr [_g_sm5_mh_va_player_rec_ptr]\n"
"    mov  ecx, dword ptr [ecx]\n"
"    push esi\n"
"    mov  esi, dword ptr [ecx + 0x1F0]\n"
"    xor  eax, eax\n"
"    test esi, esi\n"
"    jle  .L_mh_cpmot_done\n"
"    add  ecx, 0x8C\n"
".L_mh_cpmot_loop:\n"
"    mov  dl, byte ptr [ecx]\n"
"    cmp  dl, 41\n"
"    jne  .L_mh_cpmot_store\n"
"    mov  dl, 65\n"
".L_mh_cpmot_store:\n"
"    mov  byte ptr [edi + eax + 0x45], dl\n"
"    add  eax, 1\n"
"    add  ecx, 0xF8\n"
"    cmp  eax, esi\n"
"    jl   .L_mh_cpmot_loop\n"
".L_mh_cpmot_done:\n"
"    pop  esi\n"
"    ret\n"

/* MH-M1g: Detour @ 0x004F06FB (5B) in LoadStageBattleModels
 * Routes model_id=73 back to hero dual-costume branch 0x004F06C5 (loads 1P+2P + -1.5f LOD). */
".globl _port_mh_stub_load_stage_models_hero73\n"
"_port_mh_stub_load_stage_models_hero73:\n"
"    cmp  esi, 73\n"
"    je   .L_mh_lsm_hero\n"
"    cmp  esi, 66\n"
"    je   .L_mh_lsm_66\n"
"    jmp  dword ptr [_g_sm5_mh_va_hero73_no]\n"
".L_mh_lsm_hero:\n"
"    jmp  dword ptr [_g_sm5_mh_va_hero73_yes]\n"
".L_mh_lsm_66:\n"
"    jmp  dword ptr [_g_sm5_mh_va_hero73_ok]\n"

/* MH-M1h: Detour @ 0x004FDD45 (9B) in CampUnit_SpawnAct
 * Lets model_id=73 enter hero 1P/2P costume selection (0x004FDD4E). */
".globl _port_mh_stub_spawn_act_costume73\n"
"_port_mh_stub_spawn_act_costume73:\n"
"    mov  edx, dword ptr [esp + 0x34]\n"
"    cmp  edi, 0x28\n"
"    jbe  .L_mh_sa_hero\n"
"    cmp  edi, 73\n"
"    je   .L_mh_sa_hero\n"
"    jmp  dword ptr [_g_sm5_mh_va_cost73_no]\n"
".L_mh_sa_hero:\n"
"    jmp  dword ptr [_g_sm5_mh_va_cost73_yes]\n"

/* MH-M1i: Inline call @ 0x004EEE39 (7B) in LoadBattleUnitModels: mov ebx, [ecx+eax+8Ch] */
".globl _port_mh_stub_load_battle_unit_cid\n"
"_port_mh_stub_load_battle_unit_cid:\n"
"    mov  ebx, dword ptr [ecx + eax + 0x8C]\n"
"    cmp  ebx, 41\n"
"    jne  .L_mh_lbu_ok\n"
"    mov  ebx, 73\n"
".L_mh_lbu_ok:\n"
"    ret\n"

/* MH-M1j: Call-site wrapper @ 0x004EEEE9 -> EnsureUnitMotion (stdcall p_mgr, n_motion_id) */
".globl _port_mh_stub_load_battle_unit_motion\n"
"_port_mh_stub_load_battle_unit_motion:\n"
"    cmp  dword ptr [esp + 8], 73\n"
"    jne  .L_mh_lbum_go\n"
"    mov  dword ptr [esp + 8], 65\n"
".L_mh_lbum_go:\n"
"    jmp  dword ptr [_g_mh_orig_ensure_unit_motion]\n"

/* MH-S1/Result: Inline call @ 0x0042CCD0 (35B, replaces 0x42CCD0..0x42CCF2 incl. rep movsd)
 * Entry: eax=p_cur_officer_save, ebx=p_save_table. Preserves eax, ebx, edx, ebp. */
".globl _port_mh_stub_result_commit_copy\n"
"_port_mh_stub_result_commit_copy:\n"
"    push eax\n"
"    push edx\n"
"    push eax\n"
"    push ebx\n"
"    call _port_mh_result_commit_copy_c\n"
"    add  esp, 8\n"
"    pop  edx\n"
"    pop  eax\n"
"    ret\n"

/* MH-S1: Inline call @ 0x0060F4C8 (5B) in MusouOfficerSave_Init: lea ecx,[edi+edi*2]; cmp ecx,esi */
".globl _port_mh_stub_init_officer_save_wpn\n"
"_port_mh_stub_init_officer_save_wpn:\n"
"    cmp  edi, 41\n"
"    je   .L_mh_init_wpn41\n"
"    lea  ecx, [edi + edi*2]\n"
"    cmp  ecx, esi\n"
"    ret\n"
".L_mh_init_wpn41:\n"
"    mov  ecx, 144\n"
"    cmp  ecx, esi\n"
"    ret\n"

/* MH-S6a: Detour @ 0x00571C70 RG_Officer_SelectIcon_S193
 * ABI: eax=n_id, ecx=p_out, edi=p_pos, [esp+4]=pp_atlas, [esp+8]=p_size, [esp+12]=alpha, ret 0x0C.
 * Callers passing model_id (73=MH, 41=G41_Monarch):
 *   - 0x00557AE7: RG_HudPanel244_LayoutOfficerNameGlyphUVs_S193 (in-battle HUD)
 *   - 0x005ED4F5: RG_OfficerInfo_DrawPanel_maybe (pause/battle officer info list)
 * All other callers (CharaSel/Title/Briefing/Result) pass cid (41=MH). */
".globl _port_mh_stub_select_icon\n"
"_port_mh_stub_select_icon:\n"
"    cmp  eax, 73\n"
"    je   .L_mh_si_draw\n"
"    cmp  eax, 41\n"
"    jne  .L_mh_si_orig\n"
"    push eax\n"
"    mov  eax, dword ptr [_g_sm5_mh_va_ret_hud_np]\n"
"    cmp  dword ptr [esp+4], eax\n"
"    pop  eax\n"
"    je   .L_mh_si_orig\n"
"    push eax\n"
"    mov  eax, dword ptr [_g_sm5_mh_va_ret_offinfo]\n"
"    cmp  dword ptr [esp+4], eax\n"
"    pop  eax\n"
"    je   .L_mh_si_orig\n"
".L_mh_si_draw:\n"
"    movzx edx, byte ptr [esp + 12]\n"
"    push edx\n"
"    push 0\n"
"    push dword ptr [esp + 16]\n" /* p_size   (orig [esp+8]) */
"    push edi\n"                  /* p_pos */
"    push ecx\n"                  /* p_out */
"    push dword ptr [esp + 24]\n" /* pp_atlas (orig [esp+4]) */
"    call _port_mh_draw_station_tex37_c\n"
"    add  esp, 24\n"
"    ret  12\n"
".L_mh_si_orig:\n"
"    jmp  dword ptr [_g_mh_tramp_select_icon]\n"

/* MH-S6b: Detour @ 0x00571D20 RG_Ui_DrawOfficerFaceIconGrid60_R248
 * ABI: eax=n_id, ecx=p_out, edi=p_pos, [esp+4]=pp_atlas, [esp+8]=p_size, ret 0x08.
 * In-battle dialog callers 0x0056BB02 / 0x0056BECA pass model_id (73=MH, 41=G41_Monarch). */
".globl _port_mh_stub_face_icon\n"
"_port_mh_stub_face_icon:\n"
"    cmp  eax, 73\n"
"    je   .L_mh_fi_draw\n"
"    cmp  eax, 41\n"
"    jne  .L_mh_fi_orig\n"
"    push eax\n"
"    mov  eax, dword ptr [_g_sm5_mh_va_ret_dlg1]\n"
"    cmp  dword ptr [esp+4], eax\n"
"    pop  eax\n"
"    je   .L_mh_fi_orig\n"
"    push eax\n"
"    mov  eax, dword ptr [_g_sm5_mh_va_ret_dlg2]\n"
"    cmp  dword ptr [esp+4], eax\n"
"    pop  eax\n"
"    je   .L_mh_fi_orig\n"
".L_mh_fi_draw:\n"
"    push 255\n"
"    push 1\n"
"    push dword ptr [esp + 16]\n" /* p_size   (orig [esp+8]) */
"    push edi\n"                  /* p_pos */
"    push ecx\n"                  /* p_out */
"    push dword ptr [esp + 24]\n" /* pp_atlas (orig [esp+4]) */
"    call _port_mh_draw_station_tex37_c\n"
"    add  esp, 24\n"
"    ret  8\n"
".L_mh_fi_orig:\n"
"    jmp  dword ptr [_g_mh_tramp_face_icon]\n"

/* MH-S6c: Detour @ 0x00571DC0 RG_Ui_DrawOfficerNameplateGrid4x11_R285
 * ABI: eax=cid, ecx=p_out, edi=p_pos, [esp+4]=pp_atlas, [esp+8]=p_size, ret 0x08. */
".globl _port_mh_stub_nameplate\n"
"_port_mh_stub_nameplate:\n"
"    cmp  eax, 41\n"
"    jne  .L_mh_np_orig\n"
"    push 255\n"
"    push 2\n"
"    push dword ptr [esp + 16]\n" /* p_size   (orig [esp+8]) */
"    push edi\n"                  /* p_pos */
"    push ecx\n"                  /* p_out */
"    push dword ptr [esp + 24]\n" /* pp_atlas (orig [esp+4]) */
"    call _port_mh_draw_station_tex37_c\n"
"    add  esp, 24\n"
"    ret  8\n"
".L_mh_np_orig:\n"
"    jmp  dword ptr [_g_mh_tramp_nameplate]\n"

/* MH-S7a: Inline call @ 0x0059D97E (15B) in CheckBankRange: route bank 67 to Port 4 */
".globl _port_mh_stub_check_bank_port4\n"
"_port_mh_stub_check_bank_port4:\n"
"    mov  esi, 4\n"
"    cmp  edi, 54\n"
"    jl   .L_mh_cbp_ok\n"
"    cmp  edi, 67\n"
"    je   .L_mh_cbp_ok\n"
"    mov  esi, 5\n"
".L_mh_cbp_ok:\n"
"    ret\n"

/* MH-S7b: Inline call @ 0x0059DA08 (18B) in ReleaseBankSlot: route bank 67 to Port 4 */
".globl _port_mh_stub_release_bank_port4\n"
"_port_mh_stub_release_bank_port4:\n"
"    mov  edx, 4\n"
"    cmp  esi, 67\n"
"    je   .L_mh_rbp_ok\n"
"    lea  eax, [esi - 13]\n"
"    cmp  eax, 0x28\n"
"    jbe  .L_mh_rbp_ok\n"
"    mov  edx, 5\n"
".L_mh_rbp_ok:\n"
"    ret\n"

/* MH-S7b2: Inline call @ 0x0059F104 (12B) in DispatchUnitEventSound2D (col 15/16 voice shouts):
 * Replaces: cmp eax, 2Eh; jg loc_59F17F; lea eax, [ecx+eax*2+0E4Eh].
 * Routes voice_group=54 -> voice_ext 4652 (col 15) / 4653 (col 16); >0x2E returns 0x7FFF so
 * following 0x59F110 cmp eax, 1FFFh; ja skips cleanly! */
".globl _port_mh_stub_voice2d_col15_16\n"
"_port_mh_stub_voice2d_col15_16:\n"
"    cmp  eax, 54\n"
"    je   .L_mh_v2d_mh\n"
"    cmp  eax, 0x2E\n"
"    ja   .L_mh_v2d_skip\n"
"    lea  eax, [ecx + eax*2 + 0x0E4E]\n"
"    ret\n"
".L_mh_v2d_mh:\n"
"    lea  eax, [ecx + 4652 - 15]\n"
"    lock inc dword ptr [_g_sm5_mh_stat_se_plays]\n"
"    ret\n"
".L_mh_v2d_skip:\n"
"    mov  eax, 0x7FFF\n"
"    ret\n"

/* MH-S7b3: Inline call @ 0x0059F1A4 (12B) in DispatchUnitEventSound3D (col 15/16 voice shouts):
 * Replaces: cmp ecx, 2Eh; jg loc_59F212; lea ecx, [edx+ecx*2+0E4Eh]. */
".globl _port_mh_stub_voice3d_col15_16\n"
"_port_mh_stub_voice3d_col15_16:\n"
"    cmp  ecx, 54\n"
"    je   .L_mh_v3d_mh\n"
"    cmp  ecx, 0x2E\n"
"    ja   .L_mh_v3d_skip\n"
"    lea  ecx, [edx + ecx*2 + 0x0E4E]\n"
"    ret\n"
".L_mh_v3d_mh:\n"
"    lea  ecx, [edx + 4652 - 15]\n"
"    lock inc dword ptr [_g_sm5_mh_stat_se_plays]\n"
"    ret\n"
".L_mh_v3d_skip:\n"
"    mov  ecx, 0x7FFF\n"
"    ret\n"

/* MH-S7c: Inline call @ 0x0059F143 (19B) in DispatchUnitEventSound2D:
 * Replaces imul eax,19; lea eax,[eax+ecx+316]; test eax,eax; jl ...; cmp eax,53Eh.
 * Sets flags for following 0x59F156 jge loc_59F17F. */
".globl _port_mh_stub_dispatch_se2d_id\n"
"_port_mh_stub_dispatch_se2d_id:\n"
"    cmp  eax, 54\n"
"    je   .L_mh_se2d_mh\n"
"    imul eax, eax, 19\n"
"    lea  eax, [eax + ecx + 316]\n"
"    cmp  eax, 0x53E\n"
"    ret\n"
".L_mh_se2d_mh:\n"
"    lea  eax, [ecx + 1343]\n"
"    lock inc dword ptr [_g_sm5_mh_stat_se_plays]\n"
"    cmp  eax, 1362\n"
"    ret\n"

/* MH-S7d: Inline call @ 0x0059F1DB (20B) in DispatchUnitEventSound3D:
 * Replaces imul ecx,19; lea ecx,[ecx+edx+316]; test ecx,ecx; jl ...; cmp ecx,53Eh.
 * Sets flags for following 0x59F1EF jge loc_59F212. */
".globl _port_mh_stub_dispatch_se3d_id\n"
"_port_mh_stub_dispatch_se3d_id:\n"
"    cmp  ecx, 54\n"
"    je   .L_mh_se3d_mh\n"
"    imul ecx, ecx, 19\n"
"    lea  ecx, [ecx + edx + 316]\n"
"    cmp  ecx, 0x53E\n"
"    ret\n"
".L_mh_se3d_mh:\n"
"    lea  ecx, [edx + 1343]\n"
"    lock inc dword ptr [_g_sm5_mh_stat_se_plays]\n"
"    cmp  ecx, 1362\n"
"    ret\n"

/* MH-S7f: Detour @ 0x0059DD50 CanPlaySeId_S251 (eax=p_play_req, [esp+4]=p_se_mgr, ret 4) */
".globl _port_mh_stub_can_play_se\n"
"_port_mh_stub_can_play_se:\n"
"    mov  edx, dword ptr [eax]\n"
"    cmp  edx, 1343\n"
"    jb   .L_mh_cse_orig\n"
"    cmp  edx, 1361\n"
"    ja   .L_mh_cse_orig\n"
"    push dword ptr [esp + 4]\n"
"    push eax\n"
"    call _port_mh_can_play_se_c\n"
"    add  esp, 8\n"
"    ret  4\n"
".L_mh_cse_orig:\n"
"    jmp  dword ptr [_g_mh_tramp_can_play_se]\n"

/* MH-S7g: Inline call @ 0x0053FD73 (6B) in GenericDialogueA: mov eax,[eax+8]; cmp eax,2Eh */
".globl _port_mh_stub_dlg_sub3_vgrp\n"
"_port_mh_stub_dlg_sub3_vgrp:\n"
"    mov  eax, dword ptr [eax + 8]\n"
"    cmp  eax, 54\n"
"    jne  .L_mh_d3_cmp\n"
"    mov  eax, 47\n"
"    lock inc dword ptr [_g_sm5_mh_stat_dialogue_hits]\n"
".L_mh_d3_cmp:\n"
"    cmp  eax, 0x2F\n"
"    ret\n"

/* MH-S7h: Inline call @ 0x005743E0 (6B) in MsgT_Sub4_48: mov ebp,[eax+8]; cmp ebp,2Eh */
".globl _port_mh_stub_dlg_sub4_vgrp\n"
"_port_mh_stub_dlg_sub4_vgrp:\n"
"    mov  ebp, dword ptr [eax + 8]\n"
"    cmp  ebp, 54\n"
"    jne  .L_mh_d4_cmp\n"
"    mov  ebp, 47\n"
"    lock inc dword ptr [_g_sm5_mh_stat_dialogue_hits]\n"
".L_mh_d4_cmp:\n"
"    cmp  ebp, 0x2F\n"
"    ret\n"

/* MH-S7i: Inline call @ 0x005745CD (6B) in MsgT_Sub5_60: mov ebx,[eax+8]; cmp ebx,2Eh */
".globl _port_mh_stub_dlg_sub5_vgrp\n"
"_port_mh_stub_dlg_sub5_vgrp:\n"
"    mov  ebx, dword ptr [eax + 8]\n"
"    cmp  ebx, 54\n"
"    jne  .L_mh_d5_cmp\n"
"    mov  ebx, 47\n"
"    lock inc dword ptr [_g_sm5_mh_stat_dialogue_hits]\n"
".L_mh_d5_cmp:\n"
"    cmp  ebx, 0x2F\n"
"    ret\n"

/* MH-S7j: Detour @ 0x005EC4C0 RG_Gallery_MapVoiceTestIndexToVoiceId_S285 (edi=cid, [esp+4]=entry_idx, cdecl) */
".globl _port_mh_stub_gallery_voice_map\n"
"_port_mh_stub_gallery_voice_map:\n"
"    cmp  edi, 41\n"
"    jne  .L_mh_gvm_orig\n"
"    push dword ptr [esp + 4]\n"
"    call _port_mh_gallery_voice_map_c\n"
"    add  esp, 4\n"
"    ret\n"
".L_mh_gvm_orig:\n"
"    jmp  dword ptr [_g_mh_tramp_gallery_voice_map]\n"

/* MH-M3c (M7.4c fix): Inline call @ 0x004E44AE (10B) in RG_CAct_UpdateActionWeaponOverride_R165:
 * Vanilla MOV+0x11 overrides: 1->165 (W168 Ladder), 2->171 (W174 Small Rock), 3->168 (W183 Oar).
 * For Meng Huo (motion_id == 65 at [edx+0x0C]) only, extends with extended #1538 rows (mod3 == 0):
 *   4 -> weapon_id 177 (W204_Moukaku2 Giant Mushroom, model_id=149)
 *   5 -> weapon_id 180 (W203_Moukaku1 Palm Tree, model_id=148)
 * Preserves vanilla wgrp=52 (156..158 Crossbowman) completely untouched. */
".globl _port_mh_stub_weapon_override_4_5\n"
"_port_mh_stub_weapon_override_4_5:\n"
"    cmp  ecx, 3\n"
"    jne  .L_mh_wov_check_mh\n"
"    mov  eax, 0xA8\n"
"    ret\n"
".L_mh_wov_check_mh:\n"
"    cmp  byte ptr [edx + 0x0C], 65\n"
"    jne  .L_mh_wov_done\n"
"    cmp  ecx, 4\n"
"    jne  .L_mh_wov5\n"
"    mov  eax, 177\n"
"    ret\n"
".L_mh_wov5:\n"
"    cmp  ecx, 5\n"
"    jne  .L_mh_wov_done\n"
"    mov  eax, 180\n"
".L_mh_wov_done:\n"
"    ret\n"

/* MH-M4c: Inline call @ 0x00577003 (7B) in RG_BattleCombat_OnHitAudioVfxAndKillCam (0x00576DB0)
 * Replaces: movzx eax, byte ptr [ebp+0Ah]; cmp eax, 28h (before 0x57700A ja loc_57702D).
 * Allows model_id=73 (Meng Huo) to trigger slow-mo enemy-officer defeat cam while protecting 41..72. */
".globl _port_mh_stub_kill_cam_73\n"
"_port_mh_stub_kill_cam_73:\n"
"    movzx eax, byte ptr [ebp + 0x0A]\n"
"    cmp   eax, 73\n"
"    je    .L_mh_kc_ok\n"
"    cmp   eax, 0x28\n"
".L_mh_kc_ok:\n"
"    ret\n"

/* MH-M4d: Inline call @ 0x004FE793 (8B) in RG_CampUnit_SetupModel_R138 (0x004FE4A0)
 * Replaces: cmp eax, 2Fh; jle +9; cmp eax, 3Bh (before 0x4FE79B jnz loc_4FE8C1).
 * Allows NPC Meng Huo (motion_id=65) to spawn paired horse cleanly. */
".globl _port_mh_stub_npc_horse_65\n"
"_port_mh_stub_npc_horse_65:\n"
"    cmp  eax, 0x2F\n"
"    jle  .L_mh_nh_ok\n"
"    cmp  eax, 0x3B\n"
"    je   .L_mh_nh_ok\n"
"    cmp  eax, 65\n"
"    ret\n"
".L_mh_nh_ok:\n"
"    cmp  eax, eax\n"
"    ret\n"

/* MH-M4e: Inline call @ 0x0050B10E (11B) in RG_CMotionDataMgr_vf1_LoadUnitMotion_R173 (0x0050B0E0)
 * Replaces: cmp edx, 28h; mov edx, [ecx+4]; setbe byte ptr [esp+0Bh]. (Stack +4 from call -> [esp+0Fh].)
 * Marks motion_id=65 as hero motion so NPC Meng Huo skips player-only anims 14..17 & 60..63 (~150 KB RAM). */
".globl _port_mh_stub_npc_mot_mem_65\n"
"_port_mh_stub_npc_mot_mem_65:\n"
"    cmp   edx, 65\n"
"    je    .L_mh_nmm_yes\n"
"    cmp   edx, 0x28\n"
"    setbe byte ptr [esp + 0x0F]\n"
"    mov   edx, dword ptr [ecx + 4]\n"
"    ret\n"
".L_mh_nmm_yes:\n"
"    mov   byte ptr [esp + 0x0F], 1\n"
"    mov   edx, dword ptr [ecx + 4]\n"
"    ret\n"

/* MH-M4f: Detour @ 0x005841A5 (10B) OOM failure epilogue of 0x005840B0 (BattleHeap_CreateEffectDisplayLists)
 * Releases AsyncIO semaphore (0x00402BD0) when (a1[0] & 0x0C) == 0 before returning 0, preventing deadlock! */
".globl _port_mh_stub_bheap_oom_unlock\n"
"_port_mh_stub_bheap_oom_unlock:\n"
"    test dword ptr [edi], 0x0C\n"
"    jnz  .L_mh_oom_ret\n"
"    call dword ptr [_g_sm5_mh_va_asyncio_rel]\n"
".L_mh_oom_ret:\n"
"    pop  edi\n"
"    pop  esi\n"
"    pop  ebp\n"
"    xor  al, al\n"
"    pop  ebx\n"
"    add  esp, 0x28\n"
"    ret\n"

/* MH-S7k1: Inline call @ 0x0040AE3C (14B) in RG_Stage_EndCheck_R126 (Victory voice & delay)
 * Replaces: lea ebx, [eax+eax+0E5Dh]; mov eax, dword ptr ds:[0x00719610 + eax*4].
 * Routes voice_group=54 -> voice_id=4652 (PSP0[4330]), delay=90 (verified PS3 eboot 0x613C78[41]==90). */
".globl _port_mh_stub_victory_voice\n"
"_port_mh_stub_victory_voice:\n"
"    cmp  eax, 54\n"
"    je   .L_mh_vic54\n"
"    lea  ebx, [eax + eax + 0x0E5D]\n"
"    push edx\n"
"    mov  edx, dword ptr [_g_sm5_mh_va_npc_mot_a]\n"
"    mov  eax, dword ptr [edx + eax*4]\n"
"    pop  edx\n"
"    ret\n"
".L_mh_vic54:\n"
"    mov  ebx, 4652\n"
"    mov  eax, 90\n"
"    ret\n"

/* MH-S7k2: Inline call @ 0x0040AF5E (14B) in RG_Stage_EndCheck_R126 (Defeat voice & delay)
 * Replaces: mov ecx, dword ptr ds:[0x007196E8 + eax*4]; lea ebx, [eax+eax+0E5Eh].
 * Routes voice_group=54 -> voice_id=4653 (PSP0[4331]), delay=90 (verified PS3 eboot 0x613D9C[41]==90). */
".globl _port_mh_stub_defeat_voice\n"
"_port_mh_stub_defeat_voice:\n"
"    cmp  eax, 54\n"
"    je   .L_mh_def54\n"
"    mov  ecx, dword ptr [_g_sm5_mh_va_npc_mot_b]\n"
"    mov  ecx, dword ptr [ecx + eax*4]\n"
"    lea  ebx, [eax + eax + 0x0E5E]\n"
"    ret\n"
".L_mh_def54:\n"
"    mov  ecx, 90\n"
"    mov  ebx, 4653\n"
"    ret\n"

/* MH-M4b: Inline call @ 0x00507AC7 (7B) in RG_ClothModelSlot_BindActAndModel_R172
 * Replaces: mov edi, 48h; sub edi, ebx (ebx = model_id).
 * Preserves vanilla 72 - model_id for 0..71 so mounts (horses 60..64 -> 12..8, siege 67..71 -> 5..1)
 * ALWAYS evaluate world bone matrices BEFORE all riders (0..59 -> 72..13), while placing Meng Huo
 * (model_id=73) at key=73 (strictly AFTER horses & vanilla heroes, BEFORE weapons 96..290)!
 * Fixes Bug 1: Meng Huo disappearing on horseback, reins stretching to (0,0), and dismount teleport. */
".globl _port_mh_stub_cloth_sort_key_73\n"
"_port_mh_stub_cloth_sort_key_73:\n"
"    cmp  ebx, 73\n"
"    je   .L_mh_sk73\n"
"    mov  edi, 72\n"
"    sub  edi, ebx\n"
"    ret\n"
".L_mh_sk73:\n"
"    mov  edi, 73\n"
"    ret\n"

/* MH-M4g: All 9 human-officer [actor+0x0A] <= 0x2E combat/visibility gates (exhaustive .text audit):
 * Treats Meng Huo (model_id=73) as human officer (<= 0x2E) while keeping grunts (0x2F..0x3B) &
 * beasts (0x43..0x47) 100% untouched. Covers:
 *   - esi (5 sites): 0x4DB107 (ChargeRam 50 vs 100), 0x4DB460/4DB4F0 (Skill 66 One-Flash),
 *                    0x4DB8E0 (AI-vs-AI 0.5x), 0x508DE9 (Officer 60.0f visibility budget)
 *   - esi+xmm0 (1):  0x4DA74E (Horse trample/ram officer flag)
 *   - ecx (2 sites): 0x50BD0F (ChargeRam hit reaction), 0x50C386 (Skill 60 officer HP leech)
 *   - ebx (1 site):  0x52093A (Deadlock / Weapon Clash) */
".globl _port_mh_stub_officer_mdl73_esi\n"
"_port_mh_stub_officer_mdl73_esi:\n"
"    movzx eax, byte ptr [esi + 0x0A]\n"
"    cmp   eax, 73\n"
"    je    .L_mh_om_esi_ok\n"
"    cmp   eax, 0x2E\n"
".L_mh_om_esi_ok:\n"
"    ret\n"

".globl _port_mh_stub_officer_mdl73_esi_xmm0\n"
"_port_mh_stub_officer_mdl73_esi_xmm0:\n"
"    movzx eax, byte ptr [esi + 0x0A]\n"
"    xorps xmm0, xmm0\n"
"    cmp   eax, 73\n"
"    je    .L_mh_om_ex_ok\n"
"    cmp   eax, 0x2E\n"
".L_mh_om_ex_ok:\n"
"    ret\n"

".globl _port_mh_stub_officer_mdl73_ecx\n"
"_port_mh_stub_officer_mdl73_ecx:\n"
"    movzx eax, byte ptr [ecx + 0x0A]\n"
"    cmp   eax, 73\n"
"    je    .L_mh_om_ecx_ok\n"
"    cmp   eax, 0x2E\n"
".L_mh_om_ecx_ok:\n"
"    ret\n"

".globl _port_mh_stub_officer_mdl73_ebx\n"
"_port_mh_stub_officer_mdl73_ebx:\n"
"    movzx eax, byte ptr [ebx + 0x0A]\n"
"    cmp   eax, 73\n"
"    je    .L_mh_om_ebx_ok\n"
"    cmp   eax, 0x2E\n"
".L_mh_om_ebx_ok:\n"
"    ret\n"

/* MH-M4h: Inline call @ 0x004FB215 (14B) in RG_CActList_CBullet_100_Update_R154
 * Replaces: shr eax, 8; test al, 1; jnz +0Bh; push esi; push ebx; call 0x004FBF80.
 * Entry: eax=f40 (bit4=0), esi=p_bullet, ebx=p_list, xmm3/xmm6 live. Return: al=1 if destroyed, 0 if alive.
 * Adds radial/forward prop-hit probing for Meng Huo shockwaves (0x2100, 0 vanilla bullets) and
 * bone-attached charge bullets (0x22000, e.g. act 350 Dash Heavy BUL199) when zero-radius trace misses. */
".globl _port_mh_stub_bullet_prop_probe\n"
"_port_mh_stub_bullet_prop_probe:\n"
"    test eax, 0x00000100\n"
"    jnz  .L_mh_bp_shockwave\n"
"    push esi\n"
"    push ebx\n"
"    call dword ptr [_g_sm5_mh_va_bullet_probe]\n"
"    test al, al\n"
"    jnz  .L_mh_bp_done\n"
"    mov  edx, dword ptr [esi + 0x70]\n"
"    mov  edx, dword ptr [edx + 0x40]\n"
"    and  edx, 0x00022000\n"
"    cmp  edx, 0x00022000\n"
"    jne  .L_mh_bp_ret0\n"
"    cmp  dword ptr [esi + 0x64], 0\n"
"    jne  .L_mh_bp_ret0\n"
"    jmp  .L_mh_bp_call_c\n"
".L_mh_bp_shockwave:\n"
"    test eax, 0x00002000\n"
"    jz   .L_mh_bp_ret0\n"
"    cmp  dword ptr [esi + 0x64], 0\n"
"    jne  .L_mh_bp_ret0\n"
".L_mh_bp_call_c:\n"
"    sub    esp, 128\n"
"    movups oword ptr [esp + 0],   xmm0\n"
"    movups oword ptr [esp + 16],  xmm1\n"
"    movups oword ptr [esp + 32],  xmm2\n"
"    movups oword ptr [esp + 48],  xmm3\n"
"    movups oword ptr [esp + 64],  xmm4\n"
"    movups oword ptr [esp + 80],  xmm5\n"
"    movups oword ptr [esp + 96],  xmm6\n"
"    movups oword ptr [esp + 112], xmm7\n"
"    push   esi\n"
"    call   _port_mh_bullet_probe_prop_c\n"
"    add    esp, 4\n"
"    movups xmm0, oword ptr [esp + 0]\n"
"    movups xmm1, oword ptr [esp + 16]\n"
"    movups xmm2, oword ptr [esp + 32]\n"
"    movups xmm3, oword ptr [esp + 48]\n"
"    movups xmm4, oword ptr [esp + 64]\n"
"    movups xmm5, oword ptr [esp + 80]\n"
"    movups xmm6, oword ptr [esp + 96]\n"
"    movups xmm7, oword ptr [esp + 112]\n"
"    add    esp, 128\n"
".L_mh_bp_ret0:\n"
"    xor  eax, eax\n"
".L_mh_bp_done:\n"
"    ret\n"

/* M7.3 MH-S2a: Inline call @ 0x0055E58B (10B) in RG_CharaSel_LayoutFactionEyeStripRibbon_R294
 * Replaces: mov byte ptr [esi-7], 5; mov eax, [edi+480h]. Preserves edx (alpha for 0x55E6B5)!
 * For cid=41 (Meng Huo), binds #5 tex[37] right-side 2x HD vertical strip (768,0,128,368)
 * without touching #5 tex[31] (0 _hdmod conflict & preserves cell 41 cursor glow frame!). */
".globl _port_mh_stub_ribbon_cell_mh\n"
"_port_mh_stub_ribbon_cell_mh:\n"
"    mov  byte ptr [esi - 7], 5\n"
"    mov  eax, dword ptr [edi + 0x4A0]\n"
"    imul eax, eax, 13\n"
"    add  eax, ecx\n"
"    cmp  dword ptr [edi + eax*4 + 0x7C0], 41\n"
"    jne  .L_mh_rcm_done\n"
"    mov  eax, dword ptr [_g_sm5_mh_va_gamemode_mgr_ptr]\n"
"    mov  eax, dword ptr [eax]\n"
"    mov  eax, dword ptr [eax]\n"
"    push ecx\n"
"    mov  ecx, dword ptr [_g_sm5_mh_station_tex_idx]\n"
"    cmp  dword ptr [eax + 8], ecx\n"
"    pop  ecx\n"
"    jle  .L_mh_rcm_done\n"
"    mov  eax, dword ptr [eax + 0x10]\n"
"    add  eax, dword ptr [_g_sm5_mh_station_tex_off]\n"
"    mov  eax, dword ptr [eax]\n"
"    mov  dword ptr [esi - 4],  eax\n"
"    mov  dword ptr [esi + 0],  0x3F400000\n"
"    mov  dword ptr [esi + 4],  0x00000000\n"
"    mov  dword ptr [esi + 8],  0x3F600000\n"
"    mov  dword ptr [esi + 12], 0x3F380000\n"
".L_mh_rcm_done:\n"
"    mov  eax, dword ptr [edi + 0x480]\n"
"    ret\n"

/* M7.3 MH-S2b: Inline call @ 0x0055E6B5 (13B) in RG_CharaSel_LayoutFactionEyeStripRibbon_R294
 * Replaces: mov [edi+767h], dl; cmp dword ptr [edi+480h], 2.
 * Overrides selected-slot sprite [edi+750h..760h] to #5 tex[37] 2x HD strip when cid=41. */
".globl _port_mh_stub_ribbon_sel_mh\n"
"_port_mh_stub_ribbon_sel_mh:\n"
"    mov  byte ptr [edi + 0x767], dl\n"
"    push eax\n"
"    mov  eax, dword ptr [edi + 0x4A0]\n"
"    imul eax, eax, 13\n"
"    add  eax, ecx\n"
"    cmp  dword ptr [edi + eax*4 + 0x7C0], 41\n"
"    jne  .L_mh_rsm_done\n"
"    mov  eax, dword ptr [_g_sm5_mh_va_gamemode_mgr_ptr]\n"
"    mov  eax, dword ptr [eax]\n"
"    mov  eax, dword ptr [eax]\n"
"    push ecx\n"
"    mov  ecx, dword ptr [_g_sm5_mh_station_tex_idx]\n"
"    cmp  dword ptr [eax + 8], ecx\n"
"    pop  ecx\n"
"    jle  .L_mh_rsm_done\n"
"    mov  eax, dword ptr [eax + 0x10]\n"
"    add  eax, dword ptr [_g_sm5_mh_station_tex_off]\n"
"    mov  eax, dword ptr [eax]\n"
"    mov  dword ptr [edi + 0x750], eax\n"
"    mov  dword ptr [edi + 0x754], 0x3F400000\n"
"    mov  dword ptr [edi + 0x758], 0x00000000\n"
"    mov  dword ptr [edi + 0x75C], 0x3F600000\n"
"    mov  dword ptr [edi + 0x760], 0x3F380000\n"
".L_mh_rsm_done:\n"
"    pop  eax\n"
"    cmp  dword ptr [edi + 0x480], 2\n"
"    ret\n"

/* M7.3 MH-S3a: Replacement for RG_Gallery_FindNextOfficerWithMovieTab_S249 @ 0x005E3A80
 * ABI: __userpurge eax(esi=p_camp_ctx, [esp+4]=n_direction), ret 4. */
".globl _port_mh_stub_gallery_find_next\n"
"_port_mh_stub_gallery_find_next:\n"
"    push dword ptr [esp + 4]\n"
"    push esi\n"
"    call _port_mh_gallery_find_next_c\n"
"    add  esp, 8\n"
"    ret  4\n"

/* M7.3 MH-S3b: Replacement for RG_CampRoutine_BuildOfficerSubMenuRows_R250 @ 0x005E4A00
 * ABI: __usercall eax(eax=n_officer_id, edx=p_camp_ctx). */
".globl _port_mh_stub_camp_build_submenu\n"
"_port_mh_stub_camp_build_submenu:\n"
"    push edx\n"
"    push eax\n"
"    call _port_mh_camp_build_submenu_c\n"
"    add  esp, 8\n"
"    ret\n"

/* M7.3 MH-S9a: Detour @ 0x005FDE40 RG_Challenge_DrawOfficerEyeStrip3Quad_R294
 * ABI: __userpurge eax(eax=p_rank_ui, ecx=p_quad, [esp+4]=n_cell, f_h, n_color, f_x, f_y), ret 20.
 * Maps empty sentinel 42 -> vanilla blank cell 41; routes Meng Huo (41) -> #41 tex[2] 2x HD strip! */
".globl _port_mh_stub_challenge_eye_strip\n"
"_port_mh_stub_challenge_eye_strip:\n"
"    cmp  dword ptr [esp + 4], 42\n"
"    jne  .L_mh_ces_chk41\n"
"    mov  dword ptr [esp + 4], 41\n"
"    jmp  dword ptr [_g_mh_tramp_challenge_eye]\n"
".L_mh_ces_chk41:\n"
"    cmp  dword ptr [esp + 4], 41\n"
"    jne  .L_mh_ces_orig\n"
"    push dword ptr [esp + 20]\n"
"    push dword ptr [esp + 20]\n"
"    push dword ptr [esp + 20]\n"
"    push dword ptr [esp + 20]\n"
"    push ecx\n"
"    push eax\n"
"    call _port_mh_draw_challenge_eye_tex2_c\n"
"    add  esp, 24\n"
"    ret  20\n"
".L_mh_ces_orig:\n"
"    jmp  dword ptr [_g_mh_tramp_challenge_eye]\n"

/* M7.4 MH-S8a: Replacement for Dictionary_RelocateDICCAndCountBuckets
 * TW ABI (0x005D86B0, 7B): __usercall eax(esi=p_dict)
 * EN ABI (0x005D7340, 8B): __usercall eax(ecx=p_dict) */
".globl _port_mh_stub_dict_relocate_dicc\n"
"_port_mh_stub_dict_relocate_dicc:\n"
"    push esi\n"
"    call _port_mh_dict_relocate_dicc_c\n"
"    add  esp, 4\n"
"    ret\n"

".globl _port_mh_stub_dict_relocate_dicc_ecx\n"
"_port_mh_stub_dict_relocate_dicc_ecx:\n"
"    push ecx\n"
"    call _port_mh_dict_relocate_dicc_c\n"
"    pop  ecx\n"
"    ret\n"
);

/* ============================================================================
 * Installation
 * ============================================================================ */

static int install_core_tables(void) {
    /* MH-T1: #8 unittype stays strictly 467 rows (Meng Huo=[41], Yi Ji=[331], 0 sentinel conflicts!)
     * Only patch 0x0042402E voiceless (-1 -> 54) sentinel to 55 to release voice_group 54 for Meng Huo. */
    {
        static const uint8_t sig_novoice[7] = { 0xC7, 0x40, 0x08, 0x36, 0x00, 0x00, 0x00 };
        if (!mh_patch_u8(g_va.menghuo.va_novoice_sent, sig_novoice, sizeof(sig_novoice), 3u, 55u)) return 0;
    }

    /* MH-T2: #9 skill.bin 41 -> 42 */
    {
        static const uint8_t sig_skrow[7]  = { 0x6A, 0xFF, 0x68, 0x00, 0x00, 0x00, 0x00 };
        static const uint8_t msk_skrow[7]  = { 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
        static const uint8_t sig_skloop[3] = { 0x83, 0xFE, 0x29 };

        memset(g_mh_skill_table_ext, 0, sizeof(g_mh_skill_table_ext));
        if (!cnt_verify_masked(g_va.menghuo.fn_skill_row_stub, sig_skrow, msk_skrow, sizeof(sig_skrow))) return 0;
        if (!mh_install_detour(g_va.menghuo.fn_skill_row_stub, 7u, (void *)port_mh_get_skill_row_c, NULL)) return 0;
        if (!mh_patch_u8(g_va.menghuo.va_skill_loop_cap, sig_skloop, sizeof(sig_skloop), 2u, 0x2Au)) return 0;
    }

    /* MH-T3: Officer Names [41]="孟獲", [331]="伊籍" + SpecialSkillTable[41]=1 */
    {
        const char **names = (const char **)(uintptr_t)g_va.scenario.dat_officer_names;
        if ((uintptr_t)names[41] != g_va.menghuo.dat_officer_name_41_ex || (uintptr_t)names[331] != g_va.menghuo.dat_officer_name_331_ex) {
            SM5_LOGE("menghuo", "[T3]: officer_names[41]=0x%08X [331]=0x%08X unexpected",
                      (unsigned)(uintptr_t)names[41], (unsigned)(uintptr_t)names[331]);
            return 0;
        }
        names[41]  = content_i18n_menghuo_name();
        names[331] = content_i18n_yiji_name();

        /* RVG_OfficerSpecialSkillTable_R163[41] @ 0x0070FA55 (verified PSP EBOOT 0x2C20F8+41 = 1 Qiangxi)
         * + OfficerInfo DefaultIconA/B/C[41] @ 0x00719435/0x00719531/0x0071955D (verified PSP EBOOT
         *   0x2C2B50/B7C/BA8[41] = {11, 4, 0}, occupying exact 3-byte .rdata alignment padding after [40])
         * + RG_OfficerInfo_FillDefaultIcons (0x004306B7: <= 0x28 -> <= 0x29). */
        static const uint8_t sig_sp_pad[3]  = { 0x00, 0x00, 0x00 };
        static const uint8_t sig_deficon[3] = { 0x83, 0xFE, 0x28 };
        if (!mh_patch_u8(g_va.menghuo.dat_sp_pad_41, sig_sp_pad,  sizeof(sig_sp_pad),  0u, 1u)  ||
            !mh_patch_u8(g_va.menghuo.dat_def_icon_a41, sig_sp_pad,  sizeof(sig_sp_pad),  0u, 11u) ||
            !mh_patch_u8(g_va.menghuo.dat_def_icon_b41, sig_sp_pad,  sizeof(sig_sp_pad),  0u, 4u)  ||
            !mh_patch_u8(g_va.menghuo.dat_def_icon_c41, sig_sp_pad,  sizeof(sig_sp_pad),  0u, 0u)  ||
            !mh_patch_u8(g_va.menghuo.va_def_icon_cap, sig_deficon, sizeof(sig_deficon), 2u, 0x29u)) {
            return 0;
        }

        /* MH-T3b: Relocate 0x0070FA58 41x8B base stat table (Atk, Def, HP, Musou) -> 42x8B!
         * Vanilla cid=41 read OOB {0, 0, 1000, 0} -> 0 Musou gauge, 0 Atk, 0 Def (1-hit death).
         * Official PSP Special EBOOT.elf @ 0x2C1FA8[41] = {296, 290, 300, 240} (0..40 bit-exact). */
        memcpy(g_mh_base_stats_ext, (const void *)(uintptr_t)g_va.menghuo.dat_base_stats_41, 41u * 8u);
        g_mh_base_stats_ext[41u * 4u + 0u] = 296u;
        g_mh_base_stats_ext[41u * 4u + 1u] = 290u;
        g_mh_base_stats_ext[41u * 4u + 2u] = 300u;
        g_mh_base_stats_ext[41u * 4u + 3u] = 240u;

        static const uint8_t sig_bs_hp[8]  = { 0x0F, 0xB7, 0x04, 0xF5, 0x5C, 0xFA, 0x70, 0x00 };
        static const uint8_t sig_bs_ms[8]  = { 0x0F, 0xB7, 0x04, 0xF5, 0x5E, 0xFA, 0x70, 0x00 };
        static const uint8_t sig_bs_atk[8] = { 0x0F, 0xB7, 0x04, 0xF5, 0x58, 0xFA, 0x70, 0x00 };
        static const uint8_t sig_bs_def[8] = { 0x0F, 0xB7, 0x04, 0xF5, 0x5A, 0xFA, 0x70, 0x00 };
        if (!mh_patch_u32(g_va.menghuo.va_base_stats_refs[0], sig_bs_hp,  8u, 4u, (uint32_t)(uintptr_t)&g_mh_base_stats_ext[2]) ||
            !mh_patch_u32(g_va.menghuo.va_base_stats_refs[1], sig_bs_ms,  8u, 4u, (uint32_t)(uintptr_t)&g_mh_base_stats_ext[3]) ||
            !mh_patch_u32(g_va.menghuo.va_base_stats_refs[2], sig_bs_atk, 8u, 4u, (uint32_t)(uintptr_t)&g_mh_base_stats_ext[0]) ||
            !mh_patch_u32(g_va.menghuo.va_base_stats_refs[3], sig_bs_def, 8u, 4u, (uint32_t)(uintptr_t)&g_mh_base_stats_ext[1])) {
            return 0;
        }
    }

    /* MH-T4: Relocate 0x751528 WeaponNameStringTable 123 -> 175 (inherits M1 W-H6!)
     * + M7.2c: Open all 5 <= 0x7A (122) upper-bound gates so weapon_ids 144..146 display names!
     * Slot [174] = "" guards empty-weapon draws in 0x56FB10 & 0x571440 with 0 ns/frame overhead. */
    {
        const char **orig_wpn = (const char **)(uintptr_t)PORT_VA_WEAPON_NAME_TBL;
        for (uint32_t i = 0u; i < 123u; ++i) {
            g_mh_weapon_names_ext[i] = orig_wpn[i];
        }
        for (uint32_t i = 123u; i < 175u; ++i) {
            g_mh_weapon_names_ext[i] = (const char *)(uintptr_t)g_va.menghuo.dat_officer_name_331_ex; /* "" */
        }
        g_mh_weapon_names_ext[144] = content_i18n_menghuo_weapon_name(0u);
        g_mh_weapon_names_ext[145] = content_i18n_menghuo_weapon_name(1u);
        g_mh_weapon_names_ext[146] = content_i18n_menghuo_weapon_name(2u);

        uint32_t new_va = (uint32_t)(uintptr_t)&g_mh_weapon_names_ext[0];
        static const uint8_t s_ref_m[7] = { 0x8B, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
        static const uint8_t m_ref[7]   = { 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
        for (uint32_t i = 0u; i < 5u; ++i) {
            uintptr_t rva = g_va.menghuo.va_wpn_name_refs[i];
            uint32_t cur_va = 0u;
            if (!cnt_verify_masked(rva, s_ref_m, m_ref, 7u)) {
                SM5_LOGE("menghuo", "[T4] wpn_name_ref[%u] opcode mismatch @ 0x%08X", i, (unsigned)rva);
                return 0;
            }
            memcpy(&cur_va, (const void *)(rva + 3u), 4u);
            if ((uintptr_t)cur_va != PORT_VA_WEAPON_NAME_TBL) {
                SM5_LOGE("menghuo", "[T4] wpn_name_ref[%u] imm32 0x%08X != 0x%08X",
                         i, (unsigned)cur_va, (unsigned)PORT_VA_WEAPON_NAME_TBL);
                return 0;
            }
            if (!mh_write_bytes(rva + 3u, &new_va, 4u)) return 0;
        }

        /* Gates [0..3]: TW uses `76 07 (jbe +7); mov reg, ""` -> patch `76->EB`;
         * EN [0,3] invert polarity to `77 07 (ja +7); mov eax, [reg*4+tbl]` -> patch `77 07->90 90`. */
        static const uint8_t k_jbe7[2] = { 0x76, 0x07 };
        static const uint8_t k_ja7[2]  = { 0x77, 0x07 };
        static const uint8_t k_eb[1]   = { 0xEB };
        static const uint8_t k_nop2[2] = { 0x90, 0x90 };
        for (uint32_t i = 0u; i < 4u; ++i) {
            uintptr_t gva = g_va.menghuo.va_wpn_name_gates[i];
            if (cnt_verify_bytes(gva, k_jbe7, 2u)) {
                if (!mh_write_bytes(gva, k_eb, 1u)) return 0;
            } else if (cnt_verify_bytes(gva, k_ja7, 2u)) {
                if (!mh_write_bytes(gva, k_nop2, 2u)) return 0;
            } else {
                SM5_LOGE("menghuo", "[T4] wpn_name_gate[%u] unexpected branch @ 0x%08X", i, (unsigned)gva);
                return 0;
            }
        }

        /* Gate [4]: verify hoisted `cmp esi/ecx, 0x7A` at va_wpn_name_gates[4] and NOP the
         * `ja +7` (77 07) immediately before va_wpn_name_refs[3] (TW 0x5EA8AB / EN 0x5E946D).
         * Matches gates [0..3] without 0x83/7 imm8 sign-extension issues; empty slot 174 maps to "". */
        static const uint8_t g_cmp7a[3] = { 0x83, 0x00, 0x7A };
        static const uint8_t m_cmp7a[3] = { 0xFF, 0x00, 0xFF };
        uintptr_t ja_va = g_va.menghuo.va_wpn_name_refs[3] - 2u;
        if (!cnt_verify_masked(g_va.menghuo.va_wpn_name_gates[4], g_cmp7a, m_cmp7a, 3u) ||
            !cnt_verify_bytes(ja_va, k_ja7, 2u) ||
            !mh_write_bytes(ja_va, k_nop2, 2u)) {
            return 0;
        }
    }

    /* MH-T5: 0x719014 FactionGroupTable sentinel 41 -> 42 + row 3 appends 41 */
    {
        static const uint8_t orig_fgt[52] = {
             0,  1,  2,  3,  4, 17, 18, 19, 20, 21, 22, 38, 41,
             5,  6,  7,  8,  9, 23, 24, 25, 26, 27, 28, 29, 39,
            10, 11, 12, 13, 14, 30, 31, 32, 33, 34, 40, 41, 41,
            15, 16, 35, 36, 37, 41, 41, 41, 41, 41, 41, 41, 41
        };
        static const uint8_t new_fgt[52] = {
             0,  1,  2,  3,  4, 17, 18, 19, 20, 21, 22, 38, 42,
             5,  6,  7,  8,  9, 23, 24, 25, 26, 27, 28, 29, 39,
            10, 11, 12, 13, 14, 30, 31, 32, 33, 34, 40, 42, 42,
            15, 16, 35, 36, 37, 41, 42, 42, 42, 42, 42, 42, 42
        };
        static const uint8_t sig_f423533[4] = { 0x80, 0x3C, 0x0E, 0x29 };

        if (!cnt_verify_bytes(g_va.gallery.dat_gallery_order_41, orig_fgt, sizeof(orig_fgt))) return 0;
        if (!mh_write_bytes(g_va.gallery.dat_gallery_order_41, new_fgt, sizeof(new_fgt))) return 0;
        if (!mh_patch_u8(g_va.menghuo.va_fgt_cap_423533, sig_f423533, sizeof(sig_f423533), 3u, 0x2Au)) return 0;
    }

    /* MH-T6: Relocate CharRefHeightTable (72->74) & MotionBaseCharIndex (65->66) (inherits M1 W-H4!) */
    {
        memcpy(g_mh_char_ref_height_ext, (const void *)(uintptr_t)PORT_VA_CHAR_REF_HEIGHT_TBL, 72u * sizeof(float));
        g_mh_char_ref_height_ext[72] = 117.645f;
        g_mh_char_ref_height_ext[73] = 117.645f; /* Verified PSP 0x2D7BC4[41] & PS3 0x625150[41] */

        memcpy(g_mh_motion_base_ext, (const void *)(uintptr_t)PORT_VA_MOTION_BASE_CHAR_TBL, 65u * sizeof(uint32_t));
        g_mh_motion_base_ext[65] = MH_MODEL_ID;  /* 73 -> height[73] / height[mbase[65]] = 1.0000! */

        uint32_t h_va = (uint32_t)(uintptr_t)&g_mh_char_ref_height_ext[0];
        uint32_t m_va = (uint32_t)(uintptr_t)&g_mh_motion_base_ext[0];
        static const uint8_t sh1[7] = { 0xD9, 0x04, 0x85, 0xC0, 0x72, 0x75, 0x00 };
        static const uint8_t sh2[7] = { 0xD9, 0x04, 0x8D, 0xC0, 0x72, 0x75, 0x00 };
        static const uint8_t sm1[7] = { 0x8B, 0x04, 0x95, 0x48, 0x77, 0x75, 0x00 };
        static const uint8_t sm2[7] = { 0x8B, 0x0C, 0x85, 0x48, 0x77, 0x75, 0x00 };
        if (!mh_patch_u32(g_va.menghuo.va_char_height_refs[0], sh1, 7u, 3u, h_va) ||
            !mh_patch_u32(g_va.menghuo.va_char_height_refs[1], sh1, 7u, 3u, h_va) ||
            !mh_patch_u32(g_va.menghuo.va_char_height_refs[2], sh1, 7u, 3u, h_va) ||
            !mh_patch_u32(g_va.menghuo.va_char_height_refs[3], sh2, 7u, 3u, h_va) ||
            !mh_patch_u32(g_va.menghuo.va_mot_base_refs[0], sm1, 7u, 3u, m_va) ||
            !mh_patch_u32(g_va.menghuo.va_mot_base_refs[1], sm2, 7u, 3u, m_va)) {
            return 0;
        }
    }

    /* MH-T7: 0x50A31D PtnMotionIndex_ResolveMotionPack (motion_id=65 -> horse/swim/ladder) */
    {
        static const uint8_t sig_ptn[8] = { 0x8B, 0x54, 0x24, 0x0C, 0x8B, 0x4C, 0x97, 0x04 };
        if (!cnt_verify_bytes(g_va.menghuo.va_ptn_resolve_row, sig_ptn, sizeof(sig_ptn))) return 0;
        if (!mh_install_inline_call(g_va.menghuo.va_ptn_resolve_row, 8u, (void *)port_mh_stub_ptn_resolve_row)) return 0;
    }

    return 1;
}

static int install_models_and_battle_core(void) {
    /* MH-M1: Body VID 2110, 1P/2P Tex VID 2111/2112, 0x11 Flags, Dual-Costume & SpawnAct */
    {
        static const uint8_t sig_mct[10]  = { 0x83, 0xF9, 0x28, 0x0F, 0xB6, 0x81, 0x00, 0x00, 0x00, 0x00 };
        static const uint8_t msk_mct[10]  = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
        uint8_t sig_emod[6]  = { 0x8D, 0xB5, 0, 0, 0, 0 };
        uint8_t sig_etex[6]  = { 0x8D, 0xB5, 0, 0, 0, 0 };
        uint32_t id_emod = 0x3A5u + g_sm5_mh_link_id_delta;
        uint32_t id_etex = 0x3EDu + g_sm5_mh_link_id_delta;
        memcpy(sig_emod + 2, &id_emod, 4u);
        memcpy(sig_etex + 2, &id_etex, 4u);
        static const uint8_t sig_t11[9]   = { 0x83, 0xC3, 0x01, 0x81, 0xFB, 0xA1, 0x00, 0x00, 0x00 };
        static const uint8_t sig_wlod[7]  = { 0xC1, 0xE8, 0x1F, 0x33, 0xC9, 0x03, 0xC2 };
        static const uint8_t sig_cpm[6]   = { 0x8B, 0x0D, 0x00, 0x00, 0x00, 0x00 };
        static const uint8_t msk_cpm[6]   = { 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
        static const uint8_t sig_lsm73[5] = { 0x83, 0xFE, 0x42, 0x75, 0x09 };
        static const uint8_t sig_sa73[9]  = { 0x83, 0xFF, 0x28, 0x8B, 0x54, 0x24, 0x34, 0x77, 0x7E };
        static const uint8_t sig_lbu[7]   = { 0x8B, 0x9C, 0x01, 0x8C, 0x00, 0x00, 0x00 };
        static const uint8_t sig_cl84[3]  = { 0x83, 0xF8, 0x48 };
        static const uint8_t sig_cl30[3]  = { 0x83, 0xFA, 0x41 };

        if (!cnt_verify_masked(g_va.menghuo.fn_map_char_tex, sig_mct, msk_mct, sizeof(sig_mct))) return 0;
        if (!mh_install_detour(g_va.menghuo.fn_map_char_tex, 10u, (void *)port_mh_stub_map_char_tex, &g_mh_tramp_map_char_tex)) return 0;

        if (!cnt_verify_bytes(g_va.menghuo.va_ensure_char_mdl, sig_emod, sizeof(sig_emod))) return 0;
        if (!mh_install_inline_call(g_va.menghuo.va_ensure_char_mdl, 6u, (void *)port_mh_stub_ensure_char_model_vid)) return 0;

        if (!cnt_verify_bytes(g_va.menghuo.va_ensure_char_tex, sig_etex, sizeof(sig_etex))) return 0;
        if (!mh_install_inline_call(g_va.menghuo.va_ensure_char_tex, 6u, (void *)port_mh_stub_ensure_char_tex_vid)) return 0;

        if (!cnt_verify_bytes(g_va.menghuo.va_char_tex_flags, sig_t11, sizeof(sig_t11))) return 0;
        if (!mh_install_inline_call(g_va.menghuo.va_char_tex_flags, 9u, (void *)port_mh_stub_char_tex_flags_next)) return 0;

        if (!cnt_verify_bytes(g_va.menghuo.va_wpn_lod_group, sig_wlod, sizeof(sig_wlod))) return 0;
        if (!mh_install_inline_call(g_va.menghuo.va_wpn_lod_group, 7u, (void *)port_mh_stub_wpn_lod_group)) return 0;

        if (!cnt_verify_masked(g_va.menghuo.va_copy_p_mdl_bank, sig_cpm, msk_cpm, sizeof(sig_cpm))) return 0;
        if (!mh_install_detour(g_va.menghuo.va_copy_p_mdl_bank, 6u, (void *)port_mh_stub_copy_player_to_model_bank, NULL)) return 0;

        if (!cnt_verify_masked(g_va.menghuo.va_copy_p_mot_bank, sig_cpm, msk_cpm, sizeof(sig_cpm))) return 0;
        if (!mh_install_detour(g_va.menghuo.va_copy_p_mot_bank, 6u, (void *)port_mh_stub_copy_player_to_motion_bank, NULL)) return 0;

        if (!cnt_verify_bytes(g_va.menghuo.va_load_stg_hero73, sig_lsm73, sizeof(sig_lsm73))) return 0;
        if (!mh_install_detour(g_va.menghuo.va_load_stg_hero73, 5u, (void *)port_mh_stub_load_stage_models_hero73, NULL)) return 0;

        if (!cnt_verify_bytes(g_va.menghuo.va_spawn_act_cost73, sig_sa73, sizeof(sig_sa73))) return 0;
        if (!mh_install_detour(g_va.menghuo.va_spawn_act_cost73, 9u, (void *)port_mh_stub_spawn_act_costume73, NULL)) return 0;

        if (!cnt_verify_bytes(g_va.menghuo.va_load_btl_cid, sig_lbu, sizeof(sig_lbu))) return 0;
        if (!mh_install_inline_call(g_va.menghuo.va_load_btl_cid, 7u, (void *)port_mh_stub_load_battle_unit_cid)) return 0;

        if (!cnt_verify_rel_call(g_va.menghuo.va_load_btl_mot)) return 0;
        if (!mh_patch_rel_call(g_va.menghuo.va_load_btl_mot, (void *)port_mh_stub_load_battle_unit_motion, &g_mh_orig_ensure_unit_motion)) return 0;

        if (!mh_patch_u8(g_va.menghuo.va_cap_mdl74, sig_cl84, sizeof(sig_cl84), 2u, 74u)) return 0;
        if (!mh_patch_u8(g_va.menghuo.va_cap_mot66, sig_cl30, sizeof(sig_cl30), 2u, 66u)) return 0;
    }

    /* MH-M2: Moveset VID 2113 & Preview VID 2114 */
    {
        uint8_t sig_umot[6] = { 0x8D, 0xB5, 0, 0, 0, 0 };
        uint8_t sig_pmot[6] = { 0x8D, 0xB5, 0, 0, 0, 0 };
        uint32_t id_umot = 0x4A6u + g_sm5_mh_link_id_delta;
        uint32_t id_pmot = 0x4E7u + g_sm5_mh_link_id_delta;
        memcpy(sig_umot + 2, &id_umot, 4u);
        memcpy(sig_pmot + 2, &id_pmot, 4u);
        if (!cnt_verify_bytes(g_va.menghuo.va_ensure_unit_mot, sig_umot, sizeof(sig_umot))) return 0;
        if (!mh_install_inline_call(g_va.menghuo.va_ensure_unit_mot, 6u, (void *)port_mh_stub_ensure_unit_motion_vid)) return 0;
        if (!cnt_verify_bytes(g_va.menghuo.va_ensure_prev_mot, sig_pmot, sizeof(sig_pmot))) return 0;
        if (!mh_install_inline_call(g_va.menghuo.va_ensure_prev_mot, 6u, (void *)port_mh_stub_ensure_preview_motion_vid)) return 0;
    }

    /* MH-M3b: Preload W205_Coconut0 (190), W203_Palm (148), W204_Mushroom (149) in LoadCommonWeaponModels */
    {
        static const uint8_t sig_cw1[6] = { 0x8A, 0x83, 0x74, 0xFB, 0x71, 0x00 };
        static const uint8_t sig_cw2[7] = { 0x0F, 0xB6, 0x93, 0x74, 0xFB, 0x71, 0x00 };
        static const uint8_t sig_cw3[3] = { 0x83, 0xFB, 0x0A };
        uint32_t cw_va = (uint32_t)(uintptr_t)&g_mh_common_wpn_models_13[0];
        if (!mh_patch_u32(g_va.menghuo.va_common_wpn_refs[0], sig_cw1, sizeof(sig_cw1), 2u, cw_va) ||
            !mh_patch_u32(g_va.menghuo.va_common_wpn_refs[1], sig_cw2, sizeof(sig_cw2), 3u, cw_va) ||
            !mh_patch_u8 (g_va.menghuo.va_common_wpn_refs[2], sig_cw3, sizeof(sig_cw3), 2u, 13u)) {
            return 0;
        }
    }

    /* MH-M3c (M7.4c fix): RG_CAct_UpdateActionWeaponOverride_R165 (0x004E44AE, 10B):
     * For Meng Huo (motion_id==65), extend MOV+0x11 override switch with 4->177 (Mushroom 149) & 5->180 (Palm Tree 148). */
    {
        static const uint8_t sig_wov[10] = {
            0x83, 0xF9, 0x03, 0x75, 0x05, 0xB8, 0xA8, 0x00, 0x00, 0x00
        };
        if (!cnt_verify_bytes(g_va.menghuo.va_wpn_override_4_5, sig_wov, sizeof(sig_wov))) return 0;
        if (!mh_install_inline_call(g_va.menghuo.va_wpn_override_4_5, 10u, (void *)port_mh_stub_weapon_override_4_5)) return 0;
    }

    /* MH-M4: Arbitrate_SpecialSkillActive (0x00474008/0D: 28h/29h -> 29h/2Ah),
     * StageCond officer bitmask (0x00432438 ResetState & 0x00432774 RebuildOfficerMasks: 28h -> 29h),
     * NPC Meng Huo loading char list & briefing sort (0x42AFBE/5FB01E: 28h -> 29h; 0x428B40/42AA30 already 42-slot in port_bugfix M-T22),
     * M7.2d 700-pool sort keys (0x507AC7 inline: 0..71->72-id, 73->73 > horses 8..12; weapons+96),
     * All 9/9 [actor+0x0A] <= 0x2E human-officer combat/visibility gates (One-Flash, ChargeRam,
     * HorseTrample, AI-vs-AI 0.5x, VisibilityBudget, Skill60 leech, Deadlock WeaponClash),
     * bullet prop-hit probe (0x4FB215), kill cam (model 73), NPC horse (motion 65),
     * NPC motion RAM opt (motion 65) & OOM sem guard. */
    {
        static const uint8_t sig_arb[10] = {
            0x83, 0xFE, 0x28, 0x77, 0x54, 0x83, 0xFE, 0x29, 0x7D, 0x4F
        };
        static const uint8_t sig_screset[3]  = { 0x83, 0xFF, 0x28 };
        static const uint8_t sig_scmask[5]   = { 0x83, 0xFE, 0x28, 0x76, 0xD7 };
        static const uint8_t sig_wpnvar3[3]  = { 0x83, 0xFE, 0x28 };
        static const uint8_t sig_cmdsort[4]  = { 0x83, 0x3C, 0x1F, 0x28 };
        static const uint8_t sig_sort_w1[3]  = { 0x8D, 0x7B, 0x48 };
        static const uint8_t sig_sort_ch[7]  = { 0xBF, 0x48, 0x00, 0x00, 0x00, 0x2B, 0xFB };
        static const uint8_t sig_sort_w2[4]  = { 0x66, 0x83, 0xC2, 0x48 };
        static const uint8_t sig_om_esi[7]   = { 0x0F, 0xB6, 0x46, 0x0A, 0x83, 0xF8, 0x2E };
        static const uint8_t sig_om_esix[10] = { 0x0F, 0xB6, 0x46, 0x0A, 0x0F, 0x57, 0xC0, 0x83, 0xF8, 0x2E };
        static const uint8_t sig_om_ecx[7]   = { 0x0F, 0xB6, 0x41, 0x0A, 0x83, 0xF8, 0x2E };
        static const uint8_t sig_om_ebx[7]   = { 0x0F, 0xB6, 0x43, 0x0A, 0x83, 0xF8, 0x2E };
        static const uint8_t sig_bprobe[14]  = {
            0xC1, 0xE8, 0x08, 0xA8, 0x01, 0x75, 0x0B, 0x56, 0x53, 0xE8, 0x00, 0x00, 0x00, 0x00
        };
        static const uint8_t msk_bprobe[14]  = {
            0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00
        };
        static const uint8_t sig_kcam[7]     = { 0x0F, 0xB6, 0x45, 0x0A, 0x83, 0xF8, 0x28 };
        static const uint8_t sig_nhorse[8]   = { 0x83, 0xF8, 0x2F, 0x7E, 0x09, 0x83, 0xF8, 0x3B };
        static const uint8_t sig_nmot[11]    = { 0x83, 0xFA, 0x28, 0x8B, 0x51, 0x04, 0x0F, 0x96, 0x44, 0x24, 0x0B };
        static const uint8_t sig_bhoom[10]   = { 0x5F, 0x5E, 0x5D, 0x32, 0xC0, 0x5B, 0x83, 0xC4, 0x28, 0xC3 };

        if (!cnt_verify_bytes(g_va.menghuo.va_arb_cap_474008, sig_arb, sizeof(sig_arb))) return 0;
        uint8_t b29 = 0x29u, b2a = 0x2Au;
        if (!mh_write_bytes((g_va.menghuo.va_arb_cap_474008 + 2u), &b29, 1u) ||
            !mh_write_bytes((g_va.menghuo.va_arb_cap_474008 + 7u), &b2a, 1u)) {
            return 0;
        }
        if (!mh_patch_u8(g_va.menghuo.va_stage_cond_caps[0], sig_screset, sizeof(sig_screset), 2u, 0x29u) ||
            !mh_patch_u8(g_va.menghuo.va_stage_cond_caps[1], sig_scmask,  sizeof(sig_scmask),  2u, 0x29u) ||
            !mh_patch_u8(g_va.menghuo.va_wpnvar3_42afbe, sig_wpnvar3, sizeof(sig_wpnvar3), 2u, 0x29u) ||
            !mh_patch_u8(g_va.menghuo.va_cmdsort_5fb01e, sig_cmdsort, sizeof(sig_cmdsort), 3u, 0x29u) ||
            !mh_patch_u8(g_va.menghuo.va_cloth_sort_w[0], sig_sort_w1, sizeof(sig_sort_w1), 2u, 0x60u) ||
            !mh_patch_u8(g_va.menghuo.va_cloth_sort_w[1], sig_sort_w2, sizeof(sig_sort_w2), 3u, 0x60u)) {
            return 0;
        }
        if (!cnt_verify_bytes(g_va.menghuo.va_cloth_sort_key73, sig_sort_ch, sizeof(sig_sort_ch)) ||
            !cnt_verify_bytes(g_va.menghuo.va_officer_mdl73[0], sig_om_esix, sizeof(sig_om_esix)) ||
            !cnt_verify_bytes(g_va.menghuo.va_officer_mdl73[1], sig_om_esi,  sizeof(sig_om_esi))  ||
            !cnt_verify_bytes(g_va.menghuo.va_officer_mdl73[2], sig_om_esi,  sizeof(sig_om_esi))  ||
            !cnt_verify_bytes(g_va.menghuo.va_officer_mdl73[3], sig_om_esi,  sizeof(sig_om_esi))  ||
            !cnt_verify_bytes(g_va.menghuo.va_officer_mdl73[4], sig_om_esi,  sizeof(sig_om_esi))  ||
            !cnt_verify_bytes(g_va.menghuo.va_officer_mdl73[5], sig_om_esi,  sizeof(sig_om_esi))  ||
            !cnt_verify_bytes(g_va.menghuo.va_officer_mdl73[6], sig_om_ecx,  sizeof(sig_om_ecx))  ||
            !cnt_verify_bytes(g_va.menghuo.va_officer_mdl73[7], sig_om_ecx,  sizeof(sig_om_ecx))  ||
            !cnt_verify_bytes(g_va.menghuo.va_officer_mdl73_ebx, sig_om_ebx,  sizeof(sig_om_ebx))  ||
            !cnt_verify_masked(g_va.menghuo.va_bullet_prop_probe, sig_bprobe, msk_bprobe, sizeof(sig_bprobe)) ||
            !cnt_verify_bytes(g_va.menghuo.va_kill_cam_73, sig_kcam,    sizeof(sig_kcam))    ||
            !cnt_verify_bytes(g_va.menghuo.va_npc_horse_65, sig_nhorse,  sizeof(sig_nhorse))  ||
            !cnt_verify_bytes(g_va.menghuo.va_npc_mot_mem_65, sig_nmot,    sizeof(sig_nmot))    ||
            !cnt_verify_bytes(g_va.menghuo.va_bheap_oom_unlock, sig_bhoom,   sizeof(sig_bhoom))) {
            return 0;
        }
        if (!mh_install_inline_call(g_va.menghuo.va_cloth_sort_key73, 7u,  (void *)port_mh_stub_cloth_sort_key_73)      ||
            !mh_install_inline_call(g_va.menghuo.va_officer_mdl73[0], 10u, (void *)port_mh_stub_officer_mdl73_esi_xmm0) ||
            !mh_install_inline_call(g_va.menghuo.va_officer_mdl73[1], 7u,  (void *)port_mh_stub_officer_mdl73_esi)      ||
            !mh_install_inline_call(g_va.menghuo.va_officer_mdl73[2], 7u,  (void *)port_mh_stub_officer_mdl73_esi)      ||
            !mh_install_inline_call(g_va.menghuo.va_officer_mdl73[3], 7u,  (void *)port_mh_stub_officer_mdl73_esi)      ||
            !mh_install_inline_call(g_va.menghuo.va_officer_mdl73[4], 7u,  (void *)port_mh_stub_officer_mdl73_esi)      ||
            !mh_install_inline_call(g_va.menghuo.va_officer_mdl73[5], 7u,  (void *)port_mh_stub_officer_mdl73_esi)      ||
            !mh_install_inline_call(g_va.menghuo.va_officer_mdl73[6], 7u,  (void *)port_mh_stub_officer_mdl73_ecx)      ||
            !mh_install_inline_call(g_va.menghuo.va_officer_mdl73[7], 7u,  (void *)port_mh_stub_officer_mdl73_ecx)      ||
            !mh_install_inline_call(g_va.menghuo.va_officer_mdl73_ebx, 7u,  (void *)port_mh_stub_officer_mdl73_ebx)      ||
            !mh_install_inline_call(g_va.menghuo.va_bullet_prop_probe, 14u, (void *)port_mh_stub_bullet_prop_probe)      ||
            !mh_install_inline_call(g_va.menghuo.va_kill_cam_73, 7u,  (void *)port_mh_stub_kill_cam_73)            ||
            !mh_install_inline_call(g_va.menghuo.va_npc_horse_65, 8u,  (void *)port_mh_stub_npc_horse_65)           ||
            !mh_install_inline_call(g_va.menghuo.va_npc_mot_mem_65, 11u, (void *)port_mh_stub_npc_mot_mem_65)         ||
            !mh_install_detour     (g_va.menghuo.va_bheap_oom_unlock, 10u, (void *)port_mh_stub_bheap_oom_unlock, NULL)) {
            return 0;
        }
    }

    return 1;
}

static int install_flow_and_save_gates(void) {
    /* MH-S1: LoadPlayerOfficerSave (0x004041C0) -> sidecar v3 + optional M7.2 debug overrides */
    {
        static const uint8_t sig_lpos[5] = { 0x53, 0x8B, 0x5C, 0x24, 0x0C };
        if (!cnt_verify_bytes(g_va.menghuo.fn_load_player_save, sig_lpos, sizeof(sig_lpos))) return 0;
        if (!mh_install_detour(g_va.menghuo.fn_load_player_save, 5u, (void *)port_mh_load_player_officer_save_c, NULL)) return 0;
    }

    /* MH-S1/Result: Protect RG_Result_CommitSaveAndUnlocks (0x0042CCD0) officer writeback */
    {
        static const uint8_t sig_rc[10] = {
            0x8B, 0x88, 0x88, 0x00, 0x00, 0x00, 0x83, 0xF9, 0x29, 0x7C
        };
        if (!cnt_verify_bytes(g_va.menghuo.va_result_commit_copy, sig_rc, sizeof(sig_rc))) return 0;
        if (!mh_install_inline_call(g_va.menghuo.va_result_commit_copy, 35u, (void *)port_mh_stub_result_commit_copy)) return 0;
    }

    /* MH-S1: RG_MusouOfficerSave_Init_R166 (0x0060F4C8) starter weapon 144 for cid=41 */
    {
        static const uint8_t sig_ios[5] = { 0x8D, 0x0C, 0x7F, 0x3B, 0xCE };
        if (!cnt_verify_bytes(g_va.menghuo.va_init_officer_wpn, sig_ios, sizeof(sig_ios))) return 0;
        if (!mh_install_inline_call(g_va.menghuo.va_init_officer_wpn, 5u, (void *)port_mh_stub_init_officer_save_wpn)) return 0;
    }

    /* MH-S1: All verified 1P/2P sentinel 0x29 -> 0x2A patches (profile-driven) */
    for (uint32_t i = 0u; i < g_va.mh_s1_count; ++i) {
        const sm5_mh_u8_site_t *s = &g_va.mh_s1_sites[i];
        if (!mh_patch_u8(mh_rebase_va(s->va), s->sig, s->sig_len, s->imm_off, s->new_val)) {
            return 0;
        }
    }

    /* Update live GameModeManager singleton if already constructed before DLL boot */
    {
        uint8_t *p_gm = *(uint8_t *const *)(uintptr_t)g_va.menghuo.dat_gamemode_mgr_sgl;
        if (p_gm) {
            if (*(int32_t *)(p_gm + 0x18) == 41) *(int32_t *)(p_gm + 0x18) = 42;
            if (*(int32_t *)(p_gm + 0x1C) == 41) *(int32_t *)(p_gm + 0x1C) = 42;
        }
    }

    return 1;
}

static int install_2d_ui_hooks(void) {
    /* MH-S6: #5 station_t.lzp tex[37] 2x HD routing (zero _hdmod conflict) */
    static const uint8_t sig_pro6[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8 };
    if (!cnt_verify_bytes(g_va.menghuo.fn_draw_select_icon, sig_pro6, sizeof(sig_pro6)) ||
        !cnt_verify_bytes(g_va.menghuo.fn_draw_face_icon, sig_pro6, sizeof(sig_pro6)) ||
        !cnt_verify_bytes(g_va.menghuo.fn_draw_nameplate, sig_pro6, sizeof(sig_pro6))) {
        return 0;
    }
    if (!mh_install_detour(g_va.menghuo.fn_draw_select_icon, 6u, (void *)port_mh_stub_select_icon, &g_mh_tramp_select_icon) ||
        !mh_install_detour(g_va.menghuo.fn_draw_face_icon, 6u, (void *)port_mh_stub_face_icon,   &g_mh_tramp_face_icon) ||
        !mh_install_detour(g_va.menghuo.fn_draw_nameplate, 6u, (void *)port_mh_stub_nameplate,   &g_mh_tramp_nameplate)) {
        return 0;
    }
    return 1;
}

static int install_audio_and_dialogue_hooks(void) {
    /* MH-S7a: Voice group 54 & Bank 67 range gates (profile-driven) */
    for (uint32_t i = 0u; i < g_va.mh_s7_count; ++i) {
        const sm5_mh_u8_site_t *s = &g_va.mh_s7_sites[i];
        if (!mh_patch_u8(mh_rebase_va(s->va), s->sig, s->sig_len, s->imm_off, s->new_val)) {
            return 0;
        }
    }

    /* Port 4 routing for Bank 67 in CheckBankRange & ReleaseBankSlot */
    {
        static const uint8_t sig_cbp[15] = {
            0x83, 0xFF, 0x36, 0xBE, 0x05, 0x00, 0x00, 0x00, 0x7D, 0x05, 0xBE, 0x04, 0x00, 0x00, 0x00
        };
        static const uint8_t sig_rbp[18] = {
            0x8D, 0x46, 0xF3, 0x83, 0xF8, 0x28, 0xBA, 0x05, 0x00, 0x00, 0x00, 0x77, 0x05, 0xBA, 0x04, 0x00, 0x00, 0x00
        };
        if (!cnt_verify_bytes(g_va.menghuo.va_check_bank_port4, sig_cbp, sizeof(sig_cbp)) ||
            !cnt_verify_bytes(g_va.menghuo.va_release_bank_port4, sig_rbp, sizeof(sig_rbp))) {
            return 0;
        }
        if (!mh_install_inline_call(g_va.menghuo.va_check_bank_port4, 15u, (void *)port_mh_stub_check_bank_port4) ||
            !mh_install_inline_call(g_va.menghuo.va_release_bank_port4, 18u, (void *)port_mh_stub_release_bank_port4)) {
            return 0;
        }
    }

    /* Zero-collision SE IDs 1343..1361 (0x53F..0x551) + col 15/16 voice shouts (4652..4653) */
    {
        static const uint8_t sig_v2d15[12] = {
            0x83, 0xF8, 0x2E, 0x7F, 0x76, 0x8D, 0x84, 0x41, 0x4E, 0x0E, 0x00, 0x00
        };
        static const uint8_t sig_v3d15[12] = {
            0x83, 0xF9, 0x2E, 0x7F, 0x69, 0x8D, 0x8C, 0x4A, 0x4E, 0x0E, 0x00, 0x00
        };
        static const uint8_t sig_se2d[19] = {
            0x6B, 0xC0, 0x13, 0x8D, 0x84, 0x08, 0x3C, 0x01, 0x00, 0x00,
            0x85, 0xC0, 0x7C, 0x2E, 0x3D, 0x3E, 0x05, 0x00, 0x00
        };
        static const uint8_t sig_se3d[20] = {
            0x6B, 0xC9, 0x13, 0x8D, 0x8C, 0x11, 0x3C, 0x01, 0x00, 0x00,
            0x85, 0xC9, 0x7C, 0x29, 0x81, 0xF9, 0x3E, 0x05, 0x00, 0x00
        };
        static const uint8_t sig_cse[9] = { 0x53, 0x8B, 0x58, 0x10, 0x55, 0x8B, 0x6C, 0x24, 0x0C };

        if (!cnt_verify_bytes(g_va.menghuo.va_voice2d_col15_16, sig_v2d15, sizeof(sig_v2d15)) ||
            !cnt_verify_bytes(g_va.menghuo.va_voice3d_col15_16, sig_v3d15, sizeof(sig_v3d15)) ||
            !cnt_verify_bytes(g_va.menghuo.va_dispatch_se2d_id, sig_se2d,  sizeof(sig_se2d))  ||
            !cnt_verify_bytes(g_va.menghuo.va_dispatch_se3d_id, sig_se3d,  sizeof(sig_se3d))  ||
            !cnt_verify_bytes(g_va.menghuo.fn_can_play_se, sig_cse,   sizeof(sig_cse))) {
            return 0;
        }
        if (!mh_install_inline_call(g_va.menghuo.va_voice2d_col15_16, 12u, (void *)port_mh_stub_voice2d_col15_16) ||
            !mh_install_inline_call(g_va.menghuo.va_voice3d_col15_16, 12u, (void *)port_mh_stub_voice3d_col15_16) ||
            !mh_install_inline_call(g_va.menghuo.va_dispatch_se2d_id, 19u, (void *)port_mh_stub_dispatch_se2d_id) ||
            !mh_install_inline_call(g_va.menghuo.va_dispatch_se3d_id, 20u, (void *)port_mh_stub_dispatch_se3d_id) ||
            !mh_install_detour(g_va.menghuo.fn_can_play_se, 9u, (void *)port_mh_stub_can_play_se, &g_mh_tramp_can_play_se)) {
            return 0;
        }
    }

    /* #14 message_t.bin group 47 (voice_group 54 -> 47); unittype stays 467 rows (Yi Ji=331) */
    {
        static const uint8_t sig_d3[6]    = { 0x8B, 0x40, 0x08, 0x83, 0xF8, 0x2E };
        static const uint8_t sig_d4[6]    = { 0x8B, 0x68, 0x08, 0x83, 0xFD, 0x2E };
        static const uint8_t sig_d5[6]    = { 0x8B, 0x58, 0x08, 0x83, 0xFB, 0x2E };

        if (!cnt_verify_bytes(g_va.menghuo.va_dlg_sub3_vgrp, sig_d3, 6u) ||
            !cnt_verify_bytes(g_va.menghuo.va_dlg_sub4_vgrp, sig_d4, 6u) ||
            !cnt_verify_bytes(g_va.menghuo.va_dlg_sub5_vgrp, sig_d5, 6u)) {
            return 0;
        }
        if (!mh_install_inline_call(g_va.menghuo.va_dlg_sub3_vgrp, 6u, (void *)port_mh_stub_dlg_sub3_vgrp) ||
            !mh_install_inline_call(g_va.menghuo.va_dlg_sub4_vgrp, 6u, (void *)port_mh_stub_dlg_sub4_vgrp) ||
            !mh_install_inline_call(g_va.menghuo.va_dlg_sub5_vgrp, 6u, (void *)port_mh_stub_dlg_sub5_vgrp)) {
            return 0;
        }
    }

    /* Stage End Victory/Defeat Voice (0x0040AE3C / 0x0040AF5E -> 4652/4653, delay=90) */
    {
        static const uint8_t sig_vic[14] = {
            0x8D, 0x9C, 0x00, 0x5D, 0x0E, 0x00, 0x00,
            0x8B, 0x04, 0x85, 0x00, 0x00, 0x00, 0x00
        };
        static const uint8_t msk_vic[14] = {
            0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
            0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00
        };
        static const uint8_t sig_def[14] = {
            0x8B, 0x0C, 0x85, 0x00, 0x00, 0x00, 0x00,
            0x8D, 0x9C, 0x00, 0x5E, 0x0E, 0x00, 0x00
        };
        static const uint8_t msk_def[14] = {
            0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00,
            0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
        };
        if (!cnt_verify_masked(g_va.menghuo.va_victory_voice, sig_vic, msk_vic, sizeof(sig_vic)) ||
            !cnt_verify_masked(g_va.menghuo.va_defeat_voice, sig_def, msk_def, sizeof(sig_def))) {
            return 0;
        }
        if (!mh_install_inline_call(g_va.menghuo.va_victory_voice, 14u, (void *)port_mh_stub_victory_voice) ||
            !mh_install_inline_call(g_va.menghuo.va_defeat_voice, 14u, (void *)port_mh_stub_defeat_voice)) {
            return 0;
        }
    }

    /* Gallery Voice Test 4601..4651 mapping & <= 0x1FFF gate */
    {
        static const uint8_t sig_gvm[8]  = { 0x83, 0xEC, 0x24, 0xA1, 0x00, 0x00, 0x00, 0x00 };
        static const uint8_t msk_gvm[8]  = { 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
        static const uint8_t sig_gvf[5]  = { 0x3D, 0xAF, 0x0F, 0x00, 0x00 };
        /* Note: port_scenario.c may already have patched 0x005E7F1F to 0x1FFF; handle both cleanly */
        uint32_t cur_lim = *(const uint32_t *)(uintptr_t)(g_va.menghuo.va_gal_voice_lim + 1u);
        if (cur_lim != 0x1FFFu) {
            if (!mh_patch_u32(g_va.menghuo.va_gal_voice_lim, sig_gvf, sizeof(sig_gvf), 1u, 0x1FFFu)) return 0;
        }
        if (!cnt_verify_masked(g_va.menghuo.fn_gal_voice_map, sig_gvm, msk_gvm, sizeof(sig_gvm))) return 0;
        if (!mh_install_detour(g_va.menghuo.fn_gal_voice_map, 8u, (void *)port_mh_stub_gallery_voice_map, &g_mh_tramp_gallery_voice_map)) {
            return 0;
        }
    }

    return 1;
}

static int install_save_disp32_relocations(void) {
    /* M7.3 Safe 41-site KsgTableSet + 0xB58 static disp32 relocation (0 trampolines, 0 ns/frame):
     * Relocates all main-singleton (0x007B5A98) officer_save accesses directly to unified
     * g_sm5_ext_officer_saves[49] via 32-bit modulo arithmetic (delta = &g_sm5_ext_officer_saves - 0x7B5A98).
     * Strictly EXCLUDES:
     *   - 0x0060FCC0 (4 sites: 0x60FCF2/D5A/D9D/DE0) -> dual-instance (0x7B5A98 + 0x781B08) OOB hazard!
     *   - 0x0042CCE3 -> already replaced by port_mh_stub_result_commit_copy (which also flushes sidecar). */
    const uint32_t reloc_delta = (uint32_t)((uintptr_t)&g_sm5_ext_officer_saves[0] - (uintptr_t)g_va.ui_save.dat_tableset_main);

    /* Seed & activate g_sm5_ext_officer_saves[49] BEFORE switching live instructions over to it */
    content_save_activate_ext_officer_table();

    for (uint32_t i = 0u; i < g_va.mh_save_disp32_count; ++i) {
        const sm5_mh_save_disp32_site_t *s = &g_va.mh_save_disp32_sites[i];
        if (!mh_patch_u32(mh_rebase_va(s->va), s->sig, s->sig_len,
                          s->disp_off, reloc_delta + (uint32_t)s->field_off)) {
            return 0;
        }
    }
    return 1;
}

static int install_m73_ui_camp_skill_challenge_hooks(void) {
    /* MH-S2: #32 charasel_t.lzp 42-entry portrait UV & AnchorX table relocation (tex[9] 2x HD 1360x1024) */
    {
        memcpy(g_mh_charasel_uv_ext, (const void *)(uintptr_t)g_va.menghuo.dat_charasel_uv_41, 41u * 16u);
        g_mh_charasel_uv_ext[41][0] = 9u;    /* #32 charasel_t tex[9] (0 _hdmod conflict!) */
        g_mh_charasel_uv_ext[41][1] = 43u;
        g_mh_charasel_uv_ext[41][2] = 0u;
        g_mh_charasel_uv_ext[41][3] = 0u;
        g_mh_charasel_uv_ext[41][4] = 1360u; /* 2x HD of 680 */
        g_mh_charasel_uv_ext[41][5] = 1024u; /* 2x HD of 512 */
        g_mh_charasel_uv_ext[41][6] = 2048u;
        g_mh_charasel_uv_ext[41][7] = 1024u;

        memcpy(g_mh_charasel_anchor_ext, (const void *)(uintptr_t)g_va.menghuo.dat_charasel_anchor_41, 41u * sizeof(float));
        g_mh_charasel_anchor_ext[41] = 0.4664f;

        static const uint8_t sig_cs_anc[9] = { 0xF3, 0x0F, 0x10, 0x0C, 0xBD, 0xA0, 0x2F, 0x71, 0x00 };
        static const uint8_t sig_cs_uv[5]  = { 0x05, 0x10, 0x2D, 0x71, 0x00 };
        if (!mh_patch_u32(g_va.menghuo.va_charasel_anc_ref, sig_cs_anc, sizeof(sig_cs_anc), 5u, (uint32_t)(uintptr_t)&g_mh_charasel_anchor_ext[0]) ||
            !mh_patch_u32(g_va.menghuo.va_charasel_uv_ref, sig_cs_uv,  sizeof(sig_cs_uv),  1u, (uint32_t)(uintptr_t)&g_mh_charasel_uv_ext[0])) {
            return 0;
        }
    }

    /* MH-S2: #5 tex[37] right-side 2x HD CharaSel vertical eye-strip in 0x0055DED0 (0 _hdmod conflict!) */
    {
        static const uint8_t sig_rib_cell[10] = { 0xC6, 0x46, 0xF9, 0x05, 0x8B, 0x87, 0x80, 0x04, 0x00, 0x00 };
        static const uint8_t sig_rib_sel[13]  = { 0x88, 0x97, 0x67, 0x07, 0x00, 0x00, 0x83, 0xBF, 0x80, 0x04, 0x00, 0x00, 0x02 };
        if (!cnt_verify_bytes(g_va.menghuo.va_ribbon_cell, sig_rib_cell, sizeof(sig_rib_cell)) ||
            !cnt_verify_bytes(g_va.menghuo.va_ribbon_sel, sig_rib_sel,  sizeof(sig_rib_sel))) {
            return 0;
        }
        if (!mh_install_inline_call(g_va.menghuo.va_ribbon_cell, 10u, (void *)port_mh_stub_ribbon_cell_mh) ||
            !mh_install_inline_call(g_va.menghuo.va_ribbon_sel, 13u, (void *)port_mh_stub_ribbon_sel_mh)) {
            return 0;
        }
    }

    /* MH-S3: Gallery 42-officer externalized nav (0x005E3A80) & submenu (0x005E4A00) (fixes M7-G2!) */
    {
        const sm5_content_offsets_t *co = &cnt_exe_profile()->content_offs;
        uint32_t tab_off = (co->camp_gal_base_off ? co->camp_gal_base_off : 0x10460u) + 8u;
        uint8_t sig_gfn[6] = { 0x8B, 0x8E, 0, 0, 0, 0 };
        memcpy(sig_gfn + 2, &tab_off, 4u);
        static const uint8_t sig_cbs[6] = { 0x53, 0x55, 0x56, 0x57, 0x33, 0xFF };
        if (!cnt_verify_bytes(g_va.menghuo.fn_gal_find_next, sig_gfn, sizeof(sig_gfn)) ||
            !cnt_verify_bytes(g_va.menghuo.fn_camp_build_submenu, sig_cbs, sizeof(sig_cbs))) {
            return 0;
        }
        if (!mh_install_detour(g_va.menghuo.fn_gal_find_next, 6u, (void *)port_mh_stub_gallery_find_next, NULL) ||
            !mh_install_detour(g_va.menghuo.fn_camp_build_submenu, 6u, (void *)port_mh_stub_camp_build_submenu, NULL)) {
            return 0;
        }
    }

    /* MH-S9: Challenge Mode 2x HD #41 tex[2] eye-strip (0x005FDE40) & 42-officer random enemy pool (0x00430480) */
    {
        static const uint8_t sig_ceye[5] = { 0x83, 0xEC, 0x10, 0x8B, 0x10 };
        static const uint8_t sig_filt[6] = { 0x81, 0xEC, 0xC0, 0x00, 0x00, 0x00 };
        if (!cnt_verify_bytes(g_va.menghuo.fn_challenge_eye_strip, sig_ceye, sizeof(sig_ceye)) ||
            !cnt_verify_bytes(g_va.menghuo.fn_officer_info_filter, sig_filt, sizeof(sig_filt))) {
            return 0;
        }
        if (!mh_install_detour(g_va.menghuo.fn_challenge_eye_strip, 5u, (void *)port_mh_stub_challenge_eye_strip, &g_mh_tramp_challenge_eye) ||
            !mh_install_detour(g_va.menghuo.fn_officer_info_filter, 6u, (void *)port_mh_officer_info_filter_list_c, NULL)) {
            return 0;
        }
    }

    /* MH-S1/S2/S3/S4/S5/S6/S9: All verified 0x29 -> 0x2A officer sentinel & cap patches (profile-driven) */
    for (uint32_t i = 0u; i < g_va.mh_caps_count; ++i) {
        const sm5_mh_u8_site_t *s = &g_va.mh_caps_sites[i];
        if (!mh_patch_u8(mh_rebase_va(s->va), s->sig, s->sig_len, s->imm_off, s->new_val)) {
            return 0;
        }
    }

    /* MH-S5b (M8.5): PSP Special Meng Huo unlock parity (Hanzhong Shu scen 36, Battle Target 1):
     *   1) 0x0042C988 in RG_StageResult_CheckUnlocks_R159: cmp eax, 28h (40) -> cmp eax, 29h (41)
     *      so the cid=17..N officer unlock loop actually visits cid=41 (Meng Huo).
     *   2) 0x0070FCF2 (.rdata byte_70FCA0 + 41*2): 2B alignment padding { 0x00, 0x00 } (0 XREFs,
     *      immediately before float array @ 0x0070FCF4) -> { 0x24 (36), 0x00 (target 0) },
     *      exact match to PSP EBOOT.elf @ 0x002C21CC + 41*2. */
    {
        static const uint8_t sig_loop_42c988[3] = { 0x83, 0xF8, 0x28 };
        static const uint8_t sig_tbl_70fcf2[2]  = { 0x00, 0x00 };
        static const uint8_t new_tbl_70fcf2[2]  = { 0x24, 0x00 };
        if (!mh_patch_u8(g_va.menghuo.va_unlock_loop_42c988, sig_loop_42c988, sizeof(sig_loop_42c988), 2u, 0x29u)) {
            return 0;
        }
        if (!cnt_verify_bytes(g_va.menghuo.dat_unlock_cond_41, sig_tbl_70fcf2, sizeof(sig_tbl_70fcf2)) ||
            !mh_write_bytes(g_va.menghuo.dat_unlock_cond_41, new_tbl_70fcf2, sizeof(new_tbl_70fcf2))) {
            return 0;
        }
    }

    return 1;
}

static int install_m74_dictionary_hooks(void) {
    /* MH-S8a: Dynamic DICC relocation + 4 x dict_tab_count bucket count
     * TW ABI (0): esi=p_dict, 7B prologue; EN ABI (1): ecx=p_dict, 8B prologue.
     * NEVER skip on non-CP950 EXEs: skipping leaves DICC entries 325..330 unrelocated (guaranteed crash)! */
    if (g_va.menghuo.fn_dict_relocate_dicc) {
        const sm5_content_offsets_t *co = &cnt_exe_profile()->content_offs;
        if (co->dict_reloc_abi == 1u) {
            static const uint8_t sig_dicc_en[8] = { 0x56, 0x57, 0x8B, 0x41, 0x08, 0x83, 0xC0, 0x10 };
            if (!cnt_verify_bytes(g_va.menghuo.fn_dict_relocate_dicc, sig_dicc_en, sizeof(sig_dicc_en))) {
                SM5_LOGE("menghuo", "[S8a] EN dict_relocate_dicc byte mismatch @ 0x%08X",
                         (unsigned)g_va.menghuo.fn_dict_relocate_dicc);
                return 0;
            }
            if (!mh_install_detour(g_va.menghuo.fn_dict_relocate_dicc, 8u, (void *)port_mh_stub_dict_relocate_dicc_ecx, NULL)) {
                return 0;
            }
        } else {
            static const uint8_t sig_dicc_tw[7] = { 0x8B, 0x56, 0x08, 0x57, 0x83, 0xC2, 0x10 };
            if (!cnt_verify_bytes(g_va.menghuo.fn_dict_relocate_dicc, sig_dicc_tw, sizeof(sig_dicc_tw))) {
                SM5_LOGE("menghuo", "[S8a] TW dict_relocate_dicc byte mismatch @ 0x%08X",
                         (unsigned)g_va.menghuo.fn_dict_relocate_dicc);
                return 0;
            }
            if (!mh_install_detour(g_va.menghuo.fn_dict_relocate_dicc, 7u, (void *)port_mh_stub_dict_relocate_dicc, NULL)) {
                return 0;
            }
        }
    }

    /* MH-S8b: Externalize #38 dictionary_t.lzp officer portrait UV table (0x007117D0, 41 -> 42 entries).
     *   [0..40] verbatim -> #38 tex[3] (_hdmod 4096x4096 untouched!)
     *   [41]    -> #38 tex[30] (1024x512 BGRA8, 2x HD 528x448 Meng Huo sepia-gold ink portrait;
     *              logical quad 264x224 with tw=512, th=256 -> exact UV 528/1024 x 448/512, 0 ns/frame!) */
    {
        memcpy(g_mh_dict_portrait_uv_ext, (const void *)(uintptr_t)g_va.menghuo.dat_dict_portrait_uv, 41u * 16u);
        g_mh_dict_portrait_uv_ext[41][0] = 30u;   /* #38 tex[30] */
        g_mh_dict_portrait_uv_ext[41][1] = 93u;
        g_mh_dict_portrait_uv_ext[41][2] = 0u;    /* u = 0 */
        g_mh_dict_portrait_uv_ext[41][3] = 0u;    /* v = 0 */
        g_mh_dict_portrait_uv_ext[41][4] = 264u;  /* logical w = 264 -> 528px @ 2x HD */
        g_mh_dict_portrait_uv_ext[41][5] = 224u;  /* logical h = 224 -> 448px @ 2x HD */
        g_mh_dict_portrait_uv_ext[41][6] = 512u;  /* logical tw = 512 -> 1024px @ 2x HD */
        g_mh_dict_portrait_uv_ext[41][7] = 256u;  /* logical th = 256 -> 512px @ 2x HD */

        static const uint8_t sig_dp0[7] = { 0x0F, 0xB7, 0x8E, 0xD0, 0x17, 0x71, 0x00 };
        static const uint8_t sig_dp1[6] = { 0x8D, 0x86, 0xD0, 0x17, 0x71, 0x00 };
        if (!mh_patch_u32(g_va.menghuo.va_dict_portrait_refs[0], sig_dp0, sizeof(sig_dp0), 3u, (uint32_t)(uintptr_t)&g_mh_dict_portrait_uv_ext[0][0]) ||
            !mh_patch_u32(g_va.menghuo.va_dict_portrait_refs[1], sig_dp1, sizeof(sig_dp1), 2u, (uint32_t)(uintptr_t)&g_mh_dict_portrait_uv_ext[0][0])) {
            return 0;
        }
    }

    /* MH-S8c: Externalize #38 dictionary_t.lzp battle thumbnail UV table (0x00711D40, 19 -> 29 entries).
     *   [0..18] verbatim -> #38 tex[29] (_hdmod 2048x1024 untouched!)
     *   [19..23] safe fallback copy of [19]
     *   [24..28] -> #38 tex[31] (2048x256 BGRA8, 5x 2x HD 384x224 Special Battle thumbnails:
     *               24=Jiangdong, 25=Hebei, 26=Tongguan, 27=Ruxukou, 28=Jieting; 0 ns/frame!) */
    {
        memcpy(g_mh_dict_battle_uv_ext, (const void *)(uintptr_t)g_va.menghuo.dat_dict_battle_uv, 20u * 16u);
        for (uint32_t k = 20u; k < 24u; ++k) {
            memcpy(g_mh_dict_battle_uv_ext[k], g_mh_dict_battle_uv_ext[19], 16u);
        }
        for (uint32_t i = 0u; i < 5u; ++i) {
            uint32_t slot = 24u + i;
            g_mh_dict_battle_uv_ext[slot][0] = 31u;                 /* #38 tex[31] */
            g_mh_dict_battle_uv_ext[slot][1] = (uint16_t)(158u + i);
            g_mh_dict_battle_uv_ext[slot][2] = (uint16_t)(i * 192u);/* logical u -> i*384 @ 2x HD */
            g_mh_dict_battle_uv_ext[slot][3] = 0u;                  /* logical v = 0 */
            g_mh_dict_battle_uv_ext[slot][4] = 192u;                /* logical w = 192 -> 384px @ 2x HD */
            g_mh_dict_battle_uv_ext[slot][5] = 112u;                /* logical h = 112 -> 224px @ 2x HD */
            g_mh_dict_battle_uv_ext[slot][6] = 1024u;               /* logical tw = 1024 -> 2048px @ 2x HD */
            g_mh_dict_battle_uv_ext[slot][7] = 128u;                /* logical th = 128 -> 256px @ 2x HD */
        }

        static const uint8_t sig_db0[7] = { 0x0F, 0xB7, 0xB1, 0x40, 0x1D, 0x71, 0x00 };
        static const uint8_t sig_db1[6] = { 0x8D, 0x89, 0x40, 0x1D, 0x71, 0x00 };
        if (!mh_patch_u32(g_va.menghuo.va_dict_battle_refs[0], sig_db0, sizeof(sig_db0), 3u, (uint32_t)(uintptr_t)&g_mh_dict_battle_uv_ext[0][0]) ||
            !mh_patch_u32(g_va.menghuo.va_dict_battle_refs[1], sig_db1, sizeof(sig_db1), 2u, (uint32_t)(uintptr_t)&g_mh_dict_battle_uv_ext[0][0])) {
            return 0;
        }
    }

    /* MH-S8d: Externalize Chronology officer bust map (0x00722874, 41 -> 42 bytes, [41]=23 none) */
    {
        memcpy(g_mh_dict_chronology_bust_ext, (const void *)(uintptr_t)g_va.menghuo.dat_dict_chron_bust, 41u);
        g_mh_dict_chronology_bust_ext[41] = 23u;
        static const uint8_t sig_cb[7] = { 0x0F, 0xB6, 0x81, 0x74, 0x28, 0x72, 0x00 };
        if (!mh_patch_u32(g_va.menghuo.va_dict_chron_ref, sig_cb, sizeof(sig_cb), 3u, (uint32_t)(uintptr_t)&g_mh_dict_chronology_bust_ext[0])) {
            return 0;
        }
    }

    /* MH-S8e: All 46 IDA-verified 1-byte immediate patches for CDictionaryRoutine (0 ns/frame):
     *   - 14x DICC count/sentinel 0x145 (325) -> 0x14B (331)
     *   -  8x DICB count/wrap     0x13/0x12 (19/18) -> 0x18/0x17 (24/23)
     *   - 20x MAP  pin sentinel   0xAA (170) -> 0xAF (175)
     *   -  4x Officer ID cap      0x29 (41)  -> 0x2A (42) */
    /* M7.4 MH-S8: Verified Dictionary count patches (profile-driven) */
    for (uint32_t i = 0u; i < g_va.mh_dict_count; ++i) {
        const sm5_mh_u8_site_t *s = &g_va.mh_dict_sites[i];
        if (!mh_patch_u8(mh_rebase_va(s->va), s->sig, s->sig_len, s->imm_off, s->new_val)) {
            return 0;
        }
    }

    return 1;
}

/* Audit B-1: Safe officer_names[331] Yi Ji fallback executed ONLY on inactive early-return
 * paths of content_menghuo_install() (never in content_scenario_install(), which runs earlier
 * and would violate install_core_tables() T3 assertion on active 3-ISO boots). */
static void mh_apply_inactive_yiji_name_fallback(void) {
    if (!g_va.scenario.dat_officer_names || !g_va.menghuo.dat_officer_name_331_ex)
        return;
    /* 3-ISO scenarios_<lang>.portpak overrides 11 vanilla stages (incl. scen #20 = TW entry 220)
     * to remap Yi Ji 41->331; 2-ISO scenarios never override entry 220. */
    uint32_t sc20_sz = 0u;
    if (!vfs_portpak_has_entry(sm5_exe_remap_tw_entry_id(200u + 20u), &sc20_sz) || sc20_sz == 0u)
        return;
    const char *yiji = content_i18n_yiji_name();
    if (!yiji)
        return;
    const char **names = (const char **)(uintptr_t)g_va.scenario.dat_officer_names;
    if ((uintptr_t)names[331] == g_va.menghuo.dat_officer_name_331_ex) {
        DWORD old_prot = 0u;
        if (VirtualProtect(&names[331], sizeof(names[331]), PAGE_READWRITE, &old_prot)) {
            names[331] = yiji;
            VirtualProtect(&names[331], sizeof(names[331]), old_prot, &old_prot);
            SM5_LOGI("menghuo", "inactive fallback: restored officer_names[331] = Yi Ji for mounted 3-ISO scenarios");
        }
    }
}

void content_menghuo_install(void) {
    if (!g_cfg_enable_menghuo) {
        SM5_LOGI("menghuo", "disabled via config (EnableMengHuo=0)");
        mh_apply_inactive_yiji_name_fallback();
        return;
    }
    if (!sm5_exe_has_cap(SM5_CAP_CONTENT_B3)) {
        SM5_LOGI("menghuo", "skipped cleanly (SM5_CAP_CONTENT_B3 not set on active EXE profile)");
        mh_apply_inactive_yiji_name_fallback();
        return;
    }

    if (!g_va.scenario.dat_officer_names || !g_va.menghuo.dat_base_stats_41 ||
        !g_va.menghuo.dat_weapon_name_tbl || !g_va.menghuo.dat_char_ref_height ||
        !g_va.menghuo.dat_motion_base_char || !g_va.menghuo.dat_gamemode_mgr_sgl ||
        !g_va.menghuo.va_gal_voice_lim || !g_va.ui_save.dat_tableset_main ||
        !g_va.menghuo.dat_charasel_uv_41 || !g_va.menghuo.dat_charasel_anchor_41 ||
        !g_va.menghuo.dat_dict_portrait_uv || !g_va.menghuo.dat_dict_battle_uv ||
        !g_va.menghuo.dat_dict_chron_bust || !g_va.menghuo.va_novoice_sent) {
        SM5_LOGW("menghuo", "skipping Meng Huo port (incomplete EXE profile VAs)");
        mh_apply_inactive_yiji_name_fallback();
        return;
    }

    /* Populate ASM-accessible VA caches & per-EXE deltas from active profile */
    {
        const sm5_content_offsets_t *co = &cnt_exe_profile()->content_offs;
        uint32_t station_base = co->station_ext_tex_base ? co->station_ext_tex_base : 35u;
        uint32_t mh_tex = station_base + 2u; /* TW: 37, EN: 41 */
        g_sm5_mh_link_id_delta   = sm5_exe_remap_tw_entry_id(154u) - 154u;
        g_sm5_mh_station_tex_idx = mh_tex;
        g_sm5_mh_station_tex_off = mh_tex * 4u;
        g_mh_tex_diamond_rect[0]   = g_mh_tex_diamond_rect[1]   = (uint16_t)mh_tex;
        g_mh_tex_dialog_rect[0]    = g_mh_tex_dialog_rect[1]    = (uint16_t)mh_tex;
        g_mh_tex_nameplate_rect[0] = g_mh_tex_nameplate_rect[1] = (uint16_t)mh_tex;
    }
    g_sm5_mh_va_player_rec_ptr   = g_va.scenario.dat_player_rec_ptr;
    g_sm5_mh_va_gamemode_mgr_ptr = g_va.ui_save.dat_gamemode_mgr_ptr;
    g_sm5_mh_va_hero73_yes       = g_va.menghuo.va_load_stg_hero73_yes;
    g_sm5_mh_va_hero73_no        = g_va.menghuo.va_load_stg_hero73_no;
    g_sm5_mh_va_hero73_ok        = g_va.menghuo.va_load_stg_hero73_ok;
    g_sm5_mh_va_cost73_yes       = g_va.menghuo.va_spawn_act_cost73_yes;
    g_sm5_mh_va_cost73_no        = g_va.menghuo.va_spawn_act_cost73_no;
    g_sm5_mh_va_ret_hud_np       = g_va.menghuo.va_ret_hud_nameplate;
    g_sm5_mh_va_ret_offinfo      = g_va.menghuo.va_ret_offinfo_panel;
    g_sm5_mh_va_ret_dlg1         = g_va.menghuo.va_ret_dlg_face_1;
    g_sm5_mh_va_ret_dlg2         = g_va.menghuo.va_ret_dlg_face_2;
    g_sm5_mh_va_asyncio_rel      = g_va.menghuo.fn_asyncio_release_sem;
    g_sm5_mh_va_npc_mot_a        = g_va.menghuo.dat_npc_mot_tbl_a;
    g_sm5_mh_va_npc_mot_b        = g_va.menghuo.dat_npc_mot_tbl_b;
    g_sm5_mh_va_bullet_probe     = g_va.menghuo.fn_bullet_van_probe;

    /* Require core M7.1/M7.3/M7.4 menghuo entries + movesets_hd #9/#1564 (TW stock IDs auto-remapped) */
    {
        uint32_t missing_vid = 0u;
        if (!mh_has_required_assets(&missing_vid)) {
            if (!mh_has_any_assets()) {
                InterlockedExchange(&g_stat_mh_pack_absent, 1);
                InterlockedExchange(&g_stat_mh_missing_assets, 0);
                InterlockedExchange(&g_stat_mh_missing_vid, 0);
                SM5_LOGI("menghuo", "optional PSP Meng Huo pack not installed -> running standard 2-ISO 41-officer Special mode");
            } else {
                InterlockedExchange(&g_stat_mh_pack_absent, 0);
                InterlockedExchange(&g_stat_mh_missing_assets, 1);
                InterlockedExchange(&g_stat_mh_missing_vid, (LONG)missing_vid);
                SM5_LOGW("menghuo", "missing required asset VID %u -> skipping M7 runtime hooks",
                          missing_vid);
            }
            mh_apply_inactive_yiji_name_fallback();
            return;
        }
    }

    if (!install_core_tables())                      { SM5_LOGE("menghuo", "install_core_tables failed"); mh_apply_inactive_yiji_name_fallback(); return; }
    if (!install_models_and_battle_core())           { SM5_LOGE("menghuo", "install_models_and_battle_core failed"); return; }
    if (!install_flow_and_save_gates())              { SM5_LOGE("menghuo", "install_flow_and_save_gates failed"); return; }
    if (!install_2d_ui_hooks())                      { SM5_LOGE("menghuo", "install_2d_ui_hooks failed"); return; }
    if (!install_audio_and_dialogue_hooks())         { SM5_LOGE("menghuo", "install_audio_and_dialogue_hooks failed"); return; }
    if (!install_save_disp32_relocations())          { SM5_LOGE("menghuo", "install_save_disp32_relocations failed"); return; }
    if (!install_m73_ui_camp_skill_challenge_hooks()) { SM5_LOGE("menghuo", "install_m73_ui_camp_skill_challenge_hooks failed"); return; }
    if (!install_m74_dictionary_hooks())             { SM5_LOGE("menghuo", "install_m74_dictionary_hooks failed"); return; }

    /* Audit M-5: With native 299-row BulletData (or runtime-relocated 266->299),
     * Meng Huo's 33 bullets live permanently at 266..298 and require W-H20 remap.
     * If EnableMovesetExt=0 (or moveset failed to install), arm minimal W-H20
     * Meng-Huo-only bullet remap and emit an explicit warning. */
    if (!content_moveset_is_installed()) {
        if (content_moveset_install_mh_bullet_remap_only()) {
            SM5_LOGW("menghuo", "content_moveset inactive (EnableMovesetExt=0 or skipped) while EnableMengHuo=1: "
                                "installed minimal W-H20 Meng Huo bullet remap "
                                "(note: Meng Huo weapon models/UI cards still require active moveset hooks)");
        } else {
            SM5_LOGW("menghuo", "content_moveset inactive (EnableMovesetExt=0 or skipped) while EnableMengHuo=1 "
                                "and minimal W-H20 install failed: Meng Huo bullets (266..298) will not remap");
        }
    }

    g_stat_mh_active = 1u;
    InterlockedExchange(&g_stat_mh_pack_absent, 0);
    InterlockedExchange(&g_stat_mh_missing_assets, 0);
    InterlockedExchange(&g_stat_mh_missing_vid, 0);
    SM5_LOGI("menghuo", "M7.4 full Free/Camp/Gallery/SkillTree/Result/Challenge/Dictionary runtime ACTIVE (%u save_disp32 + %u caps42 + %u dict + 2x HD UI + DICC=331/DICB=24/MAP=175)",
              (unsigned)g_va.mh_save_disp32_count,
              (unsigned)g_va.mh_caps_count,
              (unsigned)g_va.mh_dict_count);
}

int content_menghuo_is_active(void) {
    return (g_stat_mh_active != 0u) ? 1 : 0;
}

void content_menghuo_log_stats(void) {
    if (!g_stat_mh_active) return;
    SM5_LOGI("menghuo", "stats: body=%ld tex=%ld mot=%ld se=%ld dlg=%ld icon=%ld",
              (long)g_sm5_mh_stat_model_loads,
              (long)g_sm5_mh_stat_tex_loads,
              (long)g_sm5_mh_stat_motion_loads,
              (long)g_sm5_mh_stat_se_plays,
              (long)g_sm5_mh_stat_dialogue_hits,
              (long)g_sm5_mh_stat_icon_draws);
}

void content_menghuo_get_status(content_menghuo_status_t *out) {
    if (!out) return;
    out->enabled_cfg    = g_cfg_enable_menghuo;
    out->active         = (g_stat_mh_active != 0u);
    out->pack_absent    = (InterlockedCompareExchange(&g_stat_mh_pack_absent, 0, 0) != 0);
    out->missing_assets = (InterlockedCompareExchange(&g_stat_mh_missing_assets, 0, 0) != 0);
    out->missing_vid    = (uint32_t)InterlockedCompareExchange(&g_stat_mh_missing_vid, 0, 0);
}
