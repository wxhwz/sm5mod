/* ============================================================================
 * content_scenario.c - P3: PS2 Special Scenario Engine, 18 New Event Opcodes,
 *                       20-Faction Expansion, Voice & BGM Expansion
 *
 * Implements per doc/STAGE_MAP_AND_SCENARIO_PORT_PLAN_V2.md (§5, §6.4, §7.2):
 *   - M-H2 (scenario): 0x429DF2 scen>=50 -> Virtual ID 2260+(scen-50)
 *   - M-T8           : 0x53CED0 (5 new cond ops 340..380) &
 *                      0x540070 (13 new act ops 620..740 + deferred movie op60>=192)
 *                      + 0x43086E / 0x42FF1E original player row132 tracker (op 700/710)
 *   - M-T9           : 5 scenario control tables expanded 50 -> 64 entries
 *                      (0x719048, 0x71907C, 0x7190B0, 0x719148, 0x71917C + 0x572CB7 loop)
 *   - M-T10          : FactionNameTable 17->20 (0x7509F8, 10 refs), StageNameTable 24->36
 *                      (0x750A78 + cmp 18h->24h), and all 13 faction bound checks
 *   - M-H17          : Voice index bounds 0xFAF -> 0x1FFF (5 sites: 0x5A0288, 0x5A0335,
 *                      0x59F110, 0x59F1B0, 0x5E7F1F)
 *   - M-H18 (BGM)    : BGMLink_ext.g1l dynamic header patch (0x59C74D..0x59C7C3) +
 *                      Tick/Resume bounds (0x59C8A2, 0x59CE18) for tracks 40..42+
 *   - M-T12 (guard)  : 0x42CDDE result save guard routing scen>=45 to g_sm5_ext_stage_records[]
 *                      so completing new scenarios never overwrites 00 Yellow Turban!
 *
 * Zero per-frame / DrawLoop hooks. Every patch byte-verified before write.
 * ============================================================================ */

#include "content_scenario.h"
#include "gfx/unit/unit_cap.h"
#include "content_common.h"
#include "content_i18n.h"
#include "content_map.h"
#include "content_ui_save.h"
#include "sm5_va.h"
#include "sm5_param.h"
#include "vfs/vfs_portpak.h"
#include "video/video_movie.h"
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define PORT_MAP_COUNT_EXT 35u
#define PORT_VA_GAMEDATA_GET (g_va.vfs.fn_gamedata_get)

static inline int scen_write_bytes(uintptr_t va, const void *data, size_t len)
{ return cnt_write_bytes(va, data, len, "scen"); }
static inline int scen_install_detour(uintptr_t va, size_t len, void *fn, void **tramp)
{ return cnt_install_detour(va, len, fn, tramp, "scen"); }
static inline int scen_install_inline_call(uintptr_t va, size_t len, void *fn)
{ return cnt_install_inline_call(va, len, fn, "scen"); }
static inline int scen_patch_rel_call(uintptr_t va, void *fn, uintptr_t *orig)
{ return cnt_patch_rel_call(va, fn, orig, "scen"); }

/* Config parameters (registered under [Content]) */
static int  g_cfg_enable_scenario_ext  = 1;
static int  g_cfg_vanilla_scenario_mode = 0; /* 0=Hybrid, 1=PurePC, 2=ForceSP */
static char g_cfg_bgm_ext_file[MAX_PATH] = "packs\\BGMLink_ext.g1l";

/* Runtime diagnostics */
static volatile LONG g_stat_scen_ext_hits      = 0;
static volatile LONG g_stat_scen_hybrid_sp     = 0;
static volatile LONG g_stat_scen_hybrid_pc     = 0;
static volatile LONG g_stat_scen_cond_hits     = 0;
static volatile LONG g_stat_scen_act_hits      = 0;
static volatile LONG g_stat_scen_act_unhandled = 0;
static volatile LONG g_stat_scen_gim_disp      = 0;
static volatile LONG g_stat_scen_gim_chk       = 0;
static volatile LONG g_stat_scen_gim_tick      = 0;
static volatile LONG g_stat_scen_hud_gate      = 0;
static volatile LONG g_stat_win_type6_hits     = 0;
static volatile LONG g_stat_win_type7_hits     = 0;
static volatile LONG g_stat_s27_rocks_spawned  = 0;
static volatile LONG g_stat_s27_gim_dispatches = 0;
static volatile LONG g_stat_scen_movie_ext     = 0;
static volatile LONG g_stat_scen_movie_skipped = 0;
static uint32_t      g_stat_scen_active        = 0;
static uint32_t      g_stat_bgm_ext_tracks     = 0;

/* ASM-accessible counters & cached VAs (non-static to avoid GCC mangling) */
volatile LONG g_sm5_scen_save_guarded    = 0;
volatile LONG g_sm5_scen_cond290_oob     = 0;
uintptr_t     g_sm5_scen_va_mt9_ret      = 0;
uintptr_t     g_sm5_scen_va_act_get_slot = 0;
uintptr_t     g_sm5_scen_va_base_burn    = 0;
uintptr_t     g_sm5_scen_va_scen_mgr_ptr = 0;
uintptr_t     g_sm5_scen_va_wm_case5     = 0;
uintptr_t     g_sm5_scen_va_wm_case0     = 0;
uintptr_t     g_sm5_scen_va_wm_done      = 0;
uintptr_t     g_sm5_scen_va_mm_zero_resume = 0;
uintptr_t     g_sm5_scen_va_mm_zero_skip   = 0;
uint32_t      g_sm5_scen_stock_mov_cnt   = 192u;

void content_scenario_register_params(void)
{
    static const char *const k_vmode_names[] = { "Hybrid", "PurePC", "ForceSP" };
    static const sm5_param_t k_params[] = {
        {
            .section = "Content", .key = "EnableScenarioExt", .env_alias = "SM5PORT_SCEN",
            .label = "PS2 Special Scenario Engine",
            .tooltip = "Enable 63-slot PS2 Special scenario engine, 18 opcodes, 20 factions & S23/25/26/27 gimmicks",
            .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
            .value_ptr = &g_cfg_enable_scenario_ext, .def_val = 1.0
        },
        {
            .section = "Content", .key = "VanillaScenarioMode", .env_alias = "SM5PORT_VANILLA_SCEN",
            .label = "Vanilla Scenario Routing",
            .tooltip = "Scenario routing for vanilla stages 0..44 (0=Hybrid, 1=PurePC, 2=ForceSP)",
            .type = SM5_PARAM_ENUM, .apply = SM5_APPLY_STAGE_RELOAD, .flags = SM5_PF_NONE,
            .value_ptr = &g_cfg_vanilla_scenario_mode, .def_val = 0.0, .min_val = 0.0, .max_val = 2.0, .step = 1.0,
            .enum_names = k_vmode_names, .enum_count = 3
        },
        {
            .section = "Content", .key = "BgmExtFile", .env_alias = "SM5PORT_BGM_EXT",
            .label = "Extended BGM Archive",
            .tooltip = "Relative path to 43-track extended BGMLink_ext.g1l archive",
            .type = SM5_PARAM_STRING, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED | SM5_PF_NO_BULK_RESET,
            .value_ptr = g_cfg_bgm_ext_file, .str_cap = sizeof(g_cfg_bgm_ext_file),
            .def_str = "packs\\BGMLink_ext.g1l"
        },
    };
    sm5_param_register_list(k_params, SM5_ARRAY_LEN(k_params));
}

#define VID_SCENARIO_BASE   2260
#define VID_VANILLA_SP_BASE 3600
#define SCEN_COUNT_EXT      64u
#define FACTION_COUNT_EXT   20u
#define STAGE_NAME_EXT      36u

/* ---- Game global pointer VAs (verified TW PC SM5_clean_fix7.exe) ---- */
#define VA_STAGE_CTX_PTR    g_va.scenario.dat_stage_ctx_ptr /* RVG_StageCtxPtrDirect_R130 */
#define VA_PLAYER_REC_PTR   g_va.scenario.dat_player_rec_ptr /* RVG_PlayerBattleRecordTablePtr (2x248B + count@+496) */
#define VA_BATTLE_SGL_PTR   g_va.scenario.dat_battle_sgl_ptr /* RVG_BattleSingletonPtr_R125 (+0x30C24 frame_clock) */
#define VA_OPLW_PTR         g_va.scenario.dat_oplw_ptr /* RVG_COplwPtr_R164 */
#define VA_SCENE_PTR        g_va.scenario.dat_scene_ptr /* RVG_ScenePtr_R94 */
#define VA_BASE_MGR_PTR     g_va.scenario.dat_base_mgr_ptr /* RVG_CStageBaseManagerPtr_R164 */
#define VA_GIMMICK_MGR_PTR  g_va.scenario.dat_gimmick_mgr_ptr /* RVG_CStageGimmickManagerPtr_R136 */
#define VA_ACTION_MGR_PTR   g_va.scenario.dat_action_mgr_ptr /* RVG_CActionMgrPtr_R106 */
#define VA_IF_ACT_MGR_PTR   g_va.scenario.dat_if_act_mgr_ptr /* RVG_CInterfaceActMgrPtr_R162 */
#define VA_DIRECTOR_PTR     g_va.scenario.dat_director_ptr /* RVG_DirectorPtr_R159 (+0x18C0 pending_queue, +0x80 a_script_vars[16]) */
#define VA_OFFICER_NAMES    g_va.scenario.dat_officer_names /* RVG_pOfficerNameTable_R148 (writable .data, 394 ptrs) */
#define VA_GET_STAGE_RT     g_va.scenario.fn_get_stage_rt /* RG_GetStageRuntime_R16 (__cdecl -> uint32_t *) */
#define VA_ACT_GET_SLOT     g_va.scenario.fn_act_get_slot /* RG_CActListData_GetSlotById_R149 (eax=id, ecx=container) */
#define VA_MAT_EULER_TRANS  g_va.scenario.fn_mat_euler_trans /* GG_Matrix4_BuildEulerTranslate_R167 (__cdecl) */
#define VA_BASE_SET_BURN    g_va.scenario.fn_base_set_burn /* RG_Base_SetSceneObjectsBurning_R230 (__userpurge esi=base_mgr, ret 8) */
#define VA_SPAWN_BULLET_SIM g_va.scenario.fn_spawn_bullet_sim /* RG_CActionMgr_SpawnBulletIfSimAllowed_R170 (__cdecl) */
#define VA_CALL_GIM_TICK    g_va.scenario.va_call_gim_tick /* E8 AC 2E 00 00 -> call RG_CStageGimmickManager_Tick_S230 (0x4C3FD0) */

/* ============================================================================
 * M-T9: Relocated 64-Entry Scenario Control Tables
 * Stock 0..49 copied verbatim from PE .rdata at install; 50..62 from PS2 SLAJ_350.07
 * ============================================================================ */

/* 0x719048: ScenarioToBattleGroup[64] */
static uint8_t __attribute__((used)) g_scen_to_bgroup_64[SCEN_COUNT_EXT] = {
    /* 0..49 overwritten from 0x719048 at install */
    0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,
    /* 50..62 PS2 SLAJ_350.07 0x3ACD90 */
    24, 5, 25, 26, 9, 10, 27, 28, 28, 6, 16, 18, 2,
    /* 63 pad */
    0
};

/* P4 M-H16: GameModeManager btl slot per scenario (0..23 stock -> #89..112;
 * 24..28 new maps -> VID 2240..2244; 29..35 reused-map Special overlays -> VID 2245..2251) */
static uint8_t __attribute__((used)) g_scen_btl_slot_64[SCEN_COUNT_EXT] = {
    /* 0..49 overwritten from 0x719048 at install */
    0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,
    /* 50..62:
     * 50=24(JD), 51=29(GD-YS), 52=25(HB), 53=26(TG), 54=30(CD-LZ), 55=31(JZ-SH),
     * 56=27(RXK), 57=28(JT-W), 58=28(JT-S), 59=32(XD-W), 60=33(ST-CP), 61=34(WZY-CP), 62=35(XP-SC) */
    24, 29, 25, 26, 30, 31, 27, 28, 28, 32, 33, 34, 35,
    /* 63 sentinel */
    36
};

/* 0x71907C: ScenarioToMapId[64] */
static uint8_t __attribute__((used)) g_scen_to_map_64[SCEN_COUNT_EXT] = {
    /* 0..49 overwritten from 0x71907C at install */
    0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,
    /* 50..62 PS2 SLAJ_350.07 0x3ACDD0 */
    23, 4, 24, 25, 8, 9, 26, 27, 27, 5, 15, 17, 2,
    /* 63 pad */
    0
};

/* 0x7190B0: ScenarioFactionTriples[64][3] (empty sentinel normalized 17 -> 20) */
static uint8_t __attribute__((used)) g_scen_factions_64[SCEN_COUNT_EXT][3];

static const uint8_t k_ps2_scen_factions_50_62[13][3] = {
    /* 50 Jiangdong  */ { 19,  7, 20 },
    /* 51 Guandu YS  */ { 12,  5, 20 },
    /* 52 Hebei      */ {  5, 12, 18 },
    /* 53 Tongguan   */ {  1,  5, 20 },
    /* 54 Chengdu LZ */ { 14,  9, 20 },
    /* 55 Jingzhou S */ {  4,  3, 20 },
    /* 56 Ruxukou    */ {  3,  2, 20 },
    /* 57 Jieting W  */ {  2,  4, 20 },
    /* 58 Jieting S  */ {  4,  2, 20 },
    /* 59 Xudu Wei   */ {  2, 16,  1 },
    /* 60 Shiting CP */ { 17,  3, 20 },
    /* 61 WZY CP     */ { 17,  4, 20 },
    /* 62 Xiapi SC   */ {  7, 11, 20 },
};

/* 0x719148: ScenarioStarRank[64] */
static uint8_t __attribute__((used)) g_scen_star_64[SCEN_COUNT_EXT] = {
    0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,
    /* 50..62 PS2 SLAJ_350.07 0x3ACED0 */
    1, 0, 1, 0, 1, 2, 3, 4, 5, 5, 3, 5, 2,
    0
};

/* 0x71917C: ScenarioSoldierVariantFlag[64] */
static uint8_t __attribute__((used)) g_scen_soldier_var_64[SCEN_COUNT_EXT] = {
    0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,
    /* 50..62 PS2 SLAJ_350.07 0x3ACF10: all 0 */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0
};

/* ============================================================================
 * M-T10: Relocated Faction (20) & Stage Name (36) Big5 String Tables
 * Exact Big5 byte sequences verified from PS2 SLAJ_350.07 (0x3766B0 / 0x376700)
 * ============================================================================ */

static const char k_empty_str[]  = "";

static const char *g_faction_names_20[FACTION_COUNT_EXT];
static const char *g_stage_names_36[STAGE_NAME_EXT];
static const char *g_gate_names_35[PORT_MAP_COUNT_EXT][2];

/* M-T12: g_sm5_ext_stage_records[64] is owned and persisted by port_ui_save.c (declared in port_common.h) */

/* ============================================================================
 * M-H18: Extended BGM Path Buffer (passed to RG_BGM_OpenLink & LoadLinkSub)
 * ============================================================================ */

static char g_bgm_ext_path_buf[MAX_PATH];

/* ============================================================================
 * M-T8: Event Script New Opcodes State & Trampolines
 * ============================================================================ */

static void     *g_tramp_eval_cond   = NULL;
static void     *g_tramp_exec_act    = NULL;
static void     *g_tramp_gim_disp    = NULL;
static void     *g_tramp_gim_chk     = NULL;
static void     *g_tramp_hud_gate    = NULL;
static uintptr_t g_orig_layout_rows  = 0;
static uintptr_t g_orig_find_slot    = 0;
static uintptr_t g_orig_gim_tick     = 0;

/* Mirrors PS2 StageCtx+0x737E8/+0x737EC (473064/473068) for op 700 & op 710 */
static int32_t   g_player_orig_row132[2] = { 80, 80 };
static uint32_t  g_layout_player_idx     = 0;

/* ============================================================================
 * S25 (Tongguan) Native Gimmick State (PS2 #1057 sub[10] ACT[0..13] Parity)
 *   - Sluice gate leaves: sr[195] & sr[196] (shared p_prop_state, HP=500)
 *   - River ship fleet  : 57 objects total across 5 Opl2 groups in SE Wei River:
 *       grp109 sr[175] (4), grp114 sr[180..188] (36), grp117 sr[191] (14),
 *       grp118 sr[192] (1), grp119 sr[193] (2) -> n_action_state (+352) 0/3
 *       toggles both rendering and collision/walkable height natively!
 *   - Flood state flag  : ACT 6/7 toggles flooded flag & n_state_3C0 bit 0
 *       (no artificial water-plane raise; PS2 sweeps ships away via ACT 8)
 * ============================================================================ */
typedef struct port_s25_gimmick_s {
    void     *scene_ptr;        /* detects new battle / retry automatically */
    uint8_t  *sluice_objs[2];   /* sr 195, 196 (RSG_StageSceneObject_R, stride 640) */
    uint32_t  sluice_cnt;
    uint8_t  *sluice_prop;      /* shared RSG_MapProp20_R (+12=hp, +16=max, +24=owner) */
    uint8_t  *ship_objs[64];    /* all 57 SE fleet objs: sr 175, 180..188, 191..193 */
    uint32_t  ship_cnt;
    uint8_t   unlocked;         /* PS2 byte_6AC770 bit6 (ACT 3 sets, ACT 2 clears) */
    uint8_t   broken;           /* PS2 byte_6AC770 bit7 (ACT 5 / hp<1 sets, ACT 4 clears) */
    uint8_t   flooded;          /* PS2 byte_6AC770 bit3 (ACT 7 sets, ACT 6 clears) */
    uint8_t   ships_visible;    /* ACT 9 sets, ACT 8 clears */
} port_s25_gimmick_t;

static port_s25_gimmick_t g_s25_gim;

/* ============================================================================
 * S26 (Ruxukou) Native Gimmick State (PS2 ruxukou GimTbl ACT[0..13] Parity)
 *   - ACT 0..5  : 3 rockfall zones (OFF=0/2/4, ON=1/3/5)
 *   - ACT 6..9  : SE dock ship sr[113] @ (52250, 3300, 67500) (depart/reset)
 *   - ACT 10..13: North dock ship sr[113] @ (39500, 3300, 12500)
 *                 ACT 11 sails west 8600u over 344 battle frames -> C270(11,1)
 *                 unlocks EV[34] Gan Ning surprise raid!
 * ============================================================================ */
typedef struct port_s26_gimmick_s {
    void     *scene_ptr;
    uint8_t  *se_ship;
    uint8_t  *n_ship;
    float     n_ship_base_x;
    float     n_ship_bbox_dx_min;
    float     n_ship_bbox_dx_max;
    uint32_t  n_sail_start_frame;
    uint8_t   rockfall_on[3];
    uint8_t   se_docked;
    uint8_t   se_sailing;
    uint8_t   n_docked;
    uint8_t   n_sailing;
    uint8_t   n_arrived;
} port_s26_gimmick_t;

static port_s26_gimmick_t g_s26_gim;

/* Forward declarations for ASM trampolines/bridges */
extern void port_detour_eval_cond(void);
extern void port_detour_exec_act(void);
extern void port_detour_gim_disp(void);
extern void port_detour_gim_chk(void);
extern void port_detour_hud_gate(void);
extern void port_detour_assign_win_lose_slots(void);
extern void port_fix_win_marks_stub(void);
extern void port_fix_cond290_chief_stub(void);
extern void port_minimap_zero_pos_filter_stub(void);
extern int * __cdecl port_call_orig_eval_cond(void *p_this, int32_t *p_cond, uint32_t *p_res);
extern int * __cdecl port_call_orig_exec_act(void *p_out_dir, void *p_dir, int32_t *p_cmd);
extern void * __cdecl port_call_act_get_slot(int ent_id, void *p_container);
extern uint8_t __cdecl port_call_base_set_burning(void *p_base_mgr, int base_idx, int b_burning);

/* ---- Shared helper: patch imm32 / jmp_rel32 ---- */

static int patch_imm32(uintptr_t insn_va, const uint8_t *expected, size_t len,
                       size_t imm_off, uint32_t new_val) {
    return cnt_patch_imm32_ex(insn_va, expected, len, imm_off, new_val, "scen");
}

static int patch_u8(uintptr_t insn_va, const uint8_t *expected, size_t len,
                    size_t imm_off, uint8_t new_val) {
    if (!cnt_verify_bytes(insn_va, expected, len)) {
        SM5_LOGE("scen", "byte mismatch at 0x%08X", (unsigned)insn_va);
        return 0;
    }
    return scen_write_bytes(insn_va + imm_off, &new_val, 1);
}

static int patch_jmp_rel32_masked(uintptr_t va, const uint8_t *expected, const uint8_t *mask,
                                  size_t patch_len, void *target) {
    if (patch_len < 5) return 0;
    if (!cnt_verify_masked(va, expected, mask, patch_len)) {
        SM5_LOGE("scen", "byte mismatch at 0x%08X", (unsigned)va);
        return 0;
    }
    uint8_t buf[24];
    if (patch_len > sizeof(buf)) return 0;
    int32_t rel = (int32_t)((uintptr_t)target - (va + 5));
    buf[0] = 0xE9;
    memcpy(buf + 1, &rel, 4);
    for (size_t i = 5; i < patch_len; i++) buf[i] = 0x90;
    return scen_write_bytes(va, buf, patch_len);
}

/* ============================================================================
 * M-H2 + M8.2 (scenario): 0x429DF2 add eax, 0xC8
 *   - scen >= 50       -> Special scenario VID 2260 + (scen - 50)
 *   - 45 <= scen < 50  -> Stock PC 200 + scen (tutorial / camp / test stages)
 *   - 0  <= scen < 45  -> Dynamic Hybrid Routing (VanillaScenarioMode):
 *       0 = Hybrid (default): route to PC-Enhanced SP Hybrid VID 3600 + scen
 *           iff 1P or 2P is one of the 6 SP officers with SP Musou/c50 dialogue
 *           on that stage (k_sp_hybrid_char_mask[scen]); otherwise pure PC 200+scen.
 *       1 = PurePC: always stock PC 200 + scen (with M7 Yi Ji 41->331 patch).
 *       2 = ForceSP: always PC-Enhanced SP Hybrid VID 3600 + scen.
 *
 * 6-bit SP officer mask (union of SP Musou stages + SP c50_entries intersect SP6):
 *   bit0(0x01)=Zhang He(20), bit1(0x02)=Cao Pi(22), bit2(0x04)=Taishi Ci(23),
 *   bit3(0x08)=Ling Tong(27), bit4(0x10)=Ma Chao(30), bit5(0x20)=Yueying(40)
 * ============================================================================ */

static const uint8_t k_sp_hybrid_char_mask[45] = {
    /* 00..04 */ 0x04u, 0x00u, 0x00u, 0x02u, 0x00u,
    /* 05..09 */ 0x00u, 0x00u, 0x00u, 0x01u, 0x00u,
    /* 10..14 */ 0x04u, 0x00u, 0x01u, 0x01u, 0x20u,
    /* 15..19 */ 0x01u, 0x28u, 0x00u, 0x00u, 0x0Cu,
    /* 20..24 */ 0x00u, 0x00u, 0x00u, 0x0Cu, 0x00u,
    /* 25..29 */ 0x00u, 0x01u, 0x30u, 0x00u, 0x0Eu,
    /* 30..34 */ 0x00u, 0x00u, 0x00u, 0x08u, 0x10u,
    /* 35..39 */ 0x03u, 0x20u, 0x00u, 0x00u, 0x08u,
    /* 40..44 */ 0x00u, 0x02u, 0x00u, 0x03u, 0x20u,
};

static uint8_t sp_char_to_bit(uint32_t char_id) {
    switch (char_id) {
        case 20u: return 0x01u; /* Zhang He */
        case 22u: return 0x02u; /* Cao Pi */
        case 23u: return 0x04u; /* Taishi Ci */
        case 27u: return 0x08u; /* Ling Tong */
        case 30u: return 0x10u; /* Ma Chao */
        case 40u: return 0x20u; /* Yueying */
        default:  return 0x00u;
    }
}

static uint32_t __cdecl __attribute__((used)) port_resolve_scenario_link_id(uint32_t scen_id) {
    uint32_t stock_base = sm5_exe_remap_tw_entry_id(200u);
    if (scen_id >= 50u) {
        return VID_SCENARIO_BASE + (scen_id - 50u);
    }
    if (scen_id >= 45u) {
        return stock_base + scen_id;
    }
    {
        typedef uint32_t * (__cdecl *fn_gd_get_t)(void);
        int mode = g_cfg_vanilla_scenario_mode;
        uint32_t sp_vid = VID_VANILLA_SP_BASE + scen_id;
        uint32_t p1 = 0xFFFFFFFFu;
        uint32_t p2 = 0xFFFFFFFFu;
        uint32_t *gd = PORT_VA_GAMEDATA_GET ? ((fn_gd_get_t)PORT_VA_GAMEDATA_GET)() : NULL;
        int use_sp = 0;

        if (gd != NULL) {
            p1 = gd[423]; /* +0x69C: 1P officer ID */
            p2 = gd[424]; /* +0x6A0: 2P officer ID */
        }

        if (mode == 2) {
            use_sp = vfs_portpak_has_entry(sp_vid, NULL) ? 1 : 0;
        } else if (mode == 0) {
            uint8_t mask = k_sp_hybrid_char_mask[scen_id];
            uint8_t p_bits = (uint8_t)(sp_char_to_bit(p1) | sp_char_to_bit(p2));
            if ((mask & p_bits) != 0u && vfs_portpak_has_entry(sp_vid, NULL)) {
                use_sp = 1;
            }
        }

        if (use_sp) {
            InterlockedIncrement(&g_stat_scen_hybrid_sp);
            SM5_LOGD("scen", "scen: M8.2 route scen=%u -> SP hybrid VID %u (mode=%d p1=%u p2=%u)",
                      (unsigned)scen_id, (unsigned)sp_vid, mode, (unsigned)p1, (unsigned)p2);
            return sp_vid;
        }
        InterlockedIncrement(&g_stat_scen_hybrid_pc);
        SM5_LOGD("scen", "scen: M8.2 route scen=%u -> PC vanilla #%u (mode=%d p1=%u p2=%u)",
                  (unsigned)scen_id, (unsigned)(stock_base + scen_id), mode, (unsigned)p1, (unsigned)p2);
        return stock_base + scen_id;
    }
}

static void __attribute__((naked)) stub_mh2_scenario(void) {
    __asm__ __volatile__ (
        "push ecx\n\t"
        "push edx\n\t"
        "push eax\n\t"
        "call _port_resolve_scenario_link_id\n\t"
        "add esp, 4\n\t"
        "pop edx\n\t"
        "pop ecx\n\t"
        "ret\n\t"
    );
}

/* ============================================================================
 * M-T9: Replacement loop for RG_GameModeMgr_LoadStageAndOfficerTexPacks_R166
 * Replaces 0x572CB7..0x572D7A (uses g_scen_to_bgroup_64[0..62], clean & exact)
 * Entry: ecx = n_scenario_id, edx = n_p2_officer_id, esi = p_mode_mgr
 * Exit @ 0x572D7B: ebp = n_battle_group, [esp+0x18] = edx, [esi+0x14] = rank
 * ============================================================================ */

static void __attribute__((naked)) stub_mt9_gamemodemgr_bgroup(void) {
    __asm__ __volatile__ (
        "mov dword ptr [esp + 0x18], edx\n\t" /* original 0x572CE0: save n_p2_officer_id */
        "mov ebp, 36\n\t"                      /* P4 empty sentinel (replaces 24 which collided with Jiangdong!) */
        "xor edx, edx\n\t"                     /* rank = 0 */
        "cmp ecx, 63\n\t"
        "jae 3f\n\t"
        "movzx ebp, byte ptr [_g_scen_to_bgroup_64 + ecx]\n\t"
        "xor eax, eax\n\t"                     /* i = 0 */
        "1:\n\t"
        "movzx ebx, byte ptr [_g_scen_to_bgroup_64 + eax]\n\t"
        "cmp ebx, ebp\n\t"
        "jne 2f\n\t"
        "cmp eax, ecx\n\t"
        "je 4f\n\t"
        "inc edx\n\t"
        "2:\n\t"
        "inc eax\n\t"
        "cmp eax, 63\n\t"
        "jb 1b\n\t"
        "4:\n\t"
        "movzx ebp, byte ptr [_g_scen_btl_slot_64 + ecx]\n\t" /* 0..23 stock, 24..28 new, 29..35 reused Special */
        "3:\n\t"
        "mov dword ptr [esi + 0x14], edx\n\t"
        "jmp dword ptr [_g_sm5_scen_va_mt9_ret]\n\t"
    );
}

/* ============================================================================
 * M-T12 (Early Save Guard): 0x42CDDE..0x42CDEE in RG_Result_CommitSaveAndUnlocks_R166
 * Original (17B):
 *   cmp eax, 2Ch; jbe +2; xor eax, eax; lea edx, [eax+eax*4]; lea edx, [ebx+edx*4+2640h]
 * Guarded:
 *   if (eax <= 44): edx = ebx + eax*20 + 0x2640 (100% vanilla)
 *   else:           edx = &g_sm5_ext_stage_records[eax - 45] (never touches slot 0!)
 * ============================================================================ */

static void __attribute__((naked)) stub_mt12_save_guard(void) {
    __asm__ __volatile__ (
        "cmp eax, 44\n\t"
        "ja 1f\n\t"
        "lea edx, [eax + eax*4]\n\t"
        "lea edx, [ebx + edx*4 + 0x2640]\n\t"
        "ret\n\t"
        "1:\n\t"
        "lock inc dword ptr [_g_sm5_scen_save_guarded]\n\t" /* scen_save_guarded */
        "sub eax, 45\n\t"
        "cmp eax, 64\n\t"
        "jb 2f\n\t"
        "mov eax, 63\n\t"
        "2:\n\t"
        "lea edx, [eax + eax*4]\n\t"
        "lea edx, [_g_sm5_ext_stage_records + edx*4]\n\t"
        "ret\n\t"
    );
}

/* ============================================================================
 * M-T8: Player Original Row132 Tracker (0x43086E & 0x42FF1E) for op 700 / 710
 * ============================================================================ */

static int * __stdcall port_layout_rows_wrapper(int *p_info) {
    typedef int * (__stdcall *fn_layout_t)(int *);
    g_player_orig_row132[0] = 80;
    g_player_orig_row132[1] = 80;
    g_layout_player_idx     = 0;
    return ((fn_layout_t)g_orig_layout_rows)(p_info);
}

static int __stdcall port_find_slot_wrapper(int p_info, int n_target, uint32_t *p_row_out, uint32_t *p_sub_out) {
    typedef int (__stdcall *fn_find_t)(int, int, uint32_t *, uint32_t *);
    int ret = ((fn_find_t)g_orig_find_slot)(p_info, n_target, p_row_out, p_sub_out);
    if (g_layout_player_idx < 2u && p_row_out) {
        g_player_orig_row132[g_layout_player_idx] = (*p_row_out < 80u) ? (int32_t)(*p_row_out) : 80;
        SM5_LOGD("scen", "scen: recorded player[%u] orig_row132=%d (tpl=%d)",
                  (unsigned)g_layout_player_idx, (int)g_player_orig_row132[g_layout_player_idx], n_target);
        g_layout_player_idx++;
    }
    return ret;
}

/* ============================================================================
 * M-T8: Helper Functions for PS2 Special 18 New Event Opcodes
 * ============================================================================ */

/* Matches PS2: if (StageCtx->commander[slot].flags_hi & 8) slot = (slot != pbr[0].unit_slot); */
static inline int32_t remap_player_slot(int32_t slot) {
    if (slot >= 0 && slot < 80) {
        uint8_t *sctx = *(uint8_t *volatile *)VA_STAGE_CTX_PTR;
        uint8_t *pbr  = *(uint8_t *volatile *)VA_PLAYER_REC_PTR;
        if (sctx && pbr) {
            uint16_t hi_flags = *(const uint16_t *)(sctx + 248u * (uint32_t)slot + 766u);
            if ((hi_flags & 8u) != 0u) {
                int32_t p1_slot = *(const int32_t *)(pbr + 152u);
                return (slot != p1_slot) ? 1 : 0;
            }
        }
    }
    return slot;
}

/* Matches PS2 op 700/710: if (slot == orig_row132[0]) -> 0; else if (slot == orig_row132[1]) -> 1; */
static inline int32_t remap_orig_row132(int32_t slot) {
    if (slot == g_player_orig_row132[0]) return 0;
    if (slot == g_player_orig_row132[1]) return 1;
    return slot;
}

static inline int32_t get_player_ko(int32_t mode) {
    uint8_t *pbr = *(uint8_t *volatile *)VA_PLAYER_REC_PTR;
    if (!pbr) return 0;
    if (mode == 2) {
        return *(const int32_t *)(pbr + 172u) + *(const int32_t *)(pbr + 420u);
    }
    if (mode == 0 || mode == 1) {
        return *(const int32_t *)(pbr + 248u * (uint32_t)mode + 172u);
    }
    return 0;
}

/* ---- C handler for PS2 new condition opcodes 340..380 ---- */
int32_t * __cdecl port_eval_cond_ext_c(void *p_this, int32_t *p_cond, uint32_t *p_result) {
    int32_t op = p_cond[0];
    InterlockedIncrement(&g_stat_scen_cond_hits);

    if (op == 340) {
        /* cond 340 (len 6): KO delta vs Director->a_script_vars[p[3]] */
        uint8_t *dir = *(uint8_t *volatile *)VA_DIRECTOR_PTR;
        int32_t saved = 0;
        if (dir && p_cond[3] >= 0 && p_cond[3] < 16) {
            saved = *(const int32_t *)(dir + 0x18C0u + 128u + 4u * (uint32_t)p_cond[3]);
        }
        int32_t diff   = get_player_ko(p_cond[2]) - saved;
        int32_t target = p_cond[4];
        int32_t cmp_op = p_cond[5];
        int matched = 0;
        switch (cmp_op) {
            case 0: matched = (diff <  target); break;
            case 1: matched = (diff <= target); break;
            case 2: matched = (diff == target); break;
            case 3: matched = (diff >= target); break;
            case 4: matched = (diff >  target); break;
            default: matched = 0; break;
        }
        uint32_t res = matched ? 3u : 0u;
        typedef uint8_t *(__cdecl *fn_rt_t)(void);
        uint8_t rt0 = *((fn_rt_t)VA_GET_STAGE_RT)();
        if (p_cond[1] != 0) {
            res ^= 3u;
            if ((rt0 & 1u) != 0u && res != 3u && res != 0u) res = 0u;
        }
        if ((rt0 & 1u) == 0u) res &= ~2u;
        *p_result = res;
        return p_cond + 6;
    }

    if (op == 380) {
        /* cond 380 (len 5): [380, inv, slot, target_cell_x, target_cell_z]
         * Verified PS2 SLAJ_350.07 sub_2C5430 + sub_34A010: exact 1000-unit cell match!
         * (NOT HP% cond 90! PC world Z is non-inverted per RG_StageGrid_WorldPosToCellXZ_R168.) */
        uint8_t *sctx = *(uint8_t *volatile *)VA_STAGE_CTX_PTR;
        uint8_t *pbr  = *(uint8_t *volatile *)VA_PLAYER_REC_PTR;
        int32_t  slot = remap_player_slot(p_cond[2]);
        int32_t  tx   = p_cond[3];
        int32_t  tz   = p_cond[4];
        uint32_t res  = 0u;

        if (sctx) {
            if (slot == 36) {
                if (pbr) {
                    uint32_t pcnt = *(const uint32_t *)(pbr + 496u);
                    if (pcnt > 2u) pcnt = 2u;
                    for (uint32_t i = 0; i < pcnt; i++) {
                        int32_t pslot = *(const int32_t *)(pbr + 248u * i + 152u);
                        if (pslot >= 0 && pslot < 80) {
                            const uint8_t *cmd = sctx + 672u + 248u * (uint32_t)pslot;
                            uint16_t flags = *(const uint16_t *)(cmd + 92u);
                            if ((flags & 0x12u) == 0u) {
                                float fx = *(const float *)(cmd + 24u);
                                float fz = *(const float *)(cmd + 32u);
                                uint32_t cx = (uint32_t)(int64_t)fx / 1000u;
                                uint32_t cz = (uint32_t)(int64_t)fz / 1000u;
                                if ((int32_t)cx == tx && (int32_t)cz == tz) {
                                    res |= (1u << i);
                                }
                            }
                        }
                    }
                }
            } else if (slot >= 0 && slot < 80) {
                const uint8_t *cmd = sctx + 672u + 248u * (uint32_t)slot;
                uint16_t flags = *(const uint16_t *)(cmd + 92u);
                if ((flags & 0x12u) == 0u) {
                    float fx = *(const float *)(cmd + 24u);
                    float fz = *(const float *)(cmd + 32u);
                    uint32_t cx = (uint32_t)(int64_t)fx / 1000u;
                    uint32_t cz = (uint32_t)(int64_t)fz / 1000u;
                    if ((int32_t)cx == tx && (int32_t)cz == tz) {
                        res = 3u;
                    }
                }
            }
        }

        typedef uint8_t *(__cdecl *fn_rt_t)(void);
        uint8_t rt0 = *((fn_rt_t)VA_GET_STAGE_RT)();
        if (p_cond[1] != 0) {
            res ^= 3u;
            if ((rt0 & 1u) != 0u && res != 3u && res != 0u) res = 0u;
        }
        if ((rt0 & 1u) == 0u) res &= ~2u;
        *p_result = res;
        return p_cond + 5;
    }

    int32_t mapped_op = 0;
    int32_t len = 0;
    switch (op) {
        case 350: mapped_op =  80; len = 4; break;
        case 360: mapped_op = 110; len = 8; break;
        case 370: mapped_op = 130; len = 7; break;
        default:  return port_call_orig_eval_cond(p_this, p_cond, p_result);
    }

    int32_t tmp[8];
    for (int32_t i = 0; i < len; i++) tmp[i] = p_cond[i];
    tmp[0] = mapped_op;
    tmp[2] = remap_player_slot(tmp[2]);
    port_call_orig_eval_cond(p_this, tmp, p_result);
    return p_cond + len;
}

/* ---- C handler for PS2 new action opcodes 620..740 (+ deferred movie op 60 >= 192) ---- */
int32_t * __cdecl port_exec_act_ext_c(void **p_out_dir, void *p_dir, int32_t *p_cmd) {
    *p_out_dir = p_dir;
    int32_t op = p_cmd[0];

    /* P4 M-H18 Movie playback for Special IDs >= stock_movie_count (in-battle 253/254/255):
     * Uses vid_movie_has_override_file() which checks <mod_dir>\movies_<lang>\movieNNN.mp4 first,
     * then <game_dir>\movie\movieNNN.mp4. Otherwise forwards no-movie sentinel (256 or stock_mov). */
    if (op == 60 && p_cmd[1] >= (int32_t)g_sm5_scen_stock_mov_cnt) {
        int32_t mid = p_cmd[1];
        if (content_ui_save_is_active() && mid < 256 && vid_movie_has_override_file((uint32_t)mid)) {
            InterlockedIncrement(&g_stat_scen_movie_ext);
            SM5_LOGD("scen", "scen: op60 movie_id=%d -> PLAYING override movie", (int)mid);
            return port_call_orig_exec_act(p_out_dir, p_dir, p_cmd);
        }
        int32_t sentinel = content_ui_save_is_active() ? 256 : (int32_t)g_sm5_scen_stock_mov_cnt;
        int32_t tmp[2] = { 60, sentinel };
        InterlockedIncrement(&g_stat_scen_movie_skipped);
        SM5_LOGD("scen", "scen: op60 movie_id=%d (no override on disk) -> native ~1s black-screen cutscene (sentinel %d)",
                  (int)mid, (int)sentinel);
        port_call_orig_exec_act(p_out_dir, p_dir, tmp);
        return p_cmd + 2;
    }

    InterlockedIncrement(&g_stat_scen_act_hits);

    /* Direct-execution PS2 actions (630, 720, 740) */
    if (op == 630) {
        /* act 630 (len 3): snapshot player KO count into Director->a_script_vars[p[1]] */
        uint8_t *dir = *(uint8_t *volatile *)VA_DIRECTOR_PTR;
        if (dir && p_cmd[1] >= 0 && p_cmd[1] < 16) {
            *(int32_t *)(dir + 0x18C0u + 128u + 4u * (uint32_t)p_cmd[1]) = get_player_ko(p_cmd[2]);
        }
        return p_cmd + 3;
    }

    if (op == 720) {
        /* act 720 (len 3): verified PS2 sub_297890(clear)/sub_2978B0(set) polarity!
         * p[2] != 0 -> CLEAR cmd.n_status_flags 0x4000 & matching time_rows[0..299]+0x50 0x10
         * p[2] == 0 -> SET   cmd.n_status_flags 0x4000 & matching time_rows[0..299]+0x50 0x10 */
        uint8_t *sctx = *(uint8_t *volatile *)VA_STAGE_CTX_PTR;
        int32_t slot = p_cmd[1];
        if (sctx && slot >= 0 && slot < 80) {
            uint16_t *p_flags = (uint16_t *)(sctx + 672u + 248u * (uint32_t)slot + 92u);
            if (p_cmd[2] != 0) *p_flags &= (uint16_t)~0x4000u;
            else               *p_flags |= 0x4000u;

            for (uint32_t i = 0; i < 300u; i++) {
                uint8_t *row = sctx + 20512u + 616u * i;
                if (*(const int32_t *)(row + 68u) == slot) {
                    if (p_cmd[2] != 0) row[80] &= (uint8_t)~0x10u;
                    else               row[80] |= 0x10u;
                }
            }
        }
        return p_cmd + 3;
    }

    if (op == 740) {
        /* act 740 (len 2): verified PS2 sub_2978B0 -> SET cmd.n_status_flags |= 0x0100 */
        uint8_t *sctx = *(uint8_t *volatile *)VA_STAGE_CTX_PTR;
        int32_t slot = p_cmd[1];
        if (sctx && slot >= 0 && slot < 80) {
            uint16_t *p_flags = (uint16_t *)(sctx + 672u + 248u * (uint32_t)slot + 92u);
            *p_flags |= 0x0100u;
        }
        return p_cmd + 2;
    }

    /* Remap-and-forward PS2 actions */
    int32_t mapped_op = 0;
    int32_t len = 0;
    int use_orig_row132 = 0;
    switch (op) {
        case 620: mapped_op =  30; len =  3; break;
        case 640: mapped_op = 200; len =  2; break;
        case 650: mapped_op = 210; len =  4; break;
        case 660: mapped_op = 220; len = 12; break;
        case 670: mapped_op = 230; len =  4; break;
        case 680: mapped_op = 300; len =  5; break;
        case 690: mapped_op = 260; len =  4; break;
        case 700: mapped_op = 440; len =  3; use_orig_row132 = 1; break;
        case 710: mapped_op = 560; len =  3; use_orig_row132 = 1; break;
        case 730: mapped_op = 410; len =  2; break;
        default:  return port_call_orig_exec_act(p_out_dir, p_dir, p_cmd);
    }

    int32_t tmp[12];
    for (int32_t i = 0; i < len; i++) tmp[i] = p_cmd[i];
    tmp[0] = mapped_op;
    tmp[1] = use_orig_row132 ? remap_orig_row132(tmp[1]) : remap_player_slot(tmp[1]);
    port_call_orig_exec_act(p_out_dir, p_dir, tmp);
    return p_cmd + len;
}

/* ============================================================================
 * S25 (Tongguan) Native Gimmick Handlers (0x4CF710, 0x4CF8B0, 0x539290)
 * ============================================================================ */

static void s25_ensure_objects(void) {
    uint8_t *scene = *(uint8_t *volatile *)VA_SCENE_PTR;
    if (!scene) return;
    if (g_s25_gim.scene_ptr == (void *)scene && g_s25_gim.sluice_cnt > 0) return;

    memset(&g_s25_gim, 0, sizeof(g_s25_gim));
    g_s25_gim.scene_ptr = (void *)scene;

    uint32_t n_obj = *(const uint32_t *)(scene + 0x27F20u + 104u);
    uint8_t *objs  = *(uint8_t **)(scene + 91368u);
    if (!objs || n_obj == 0 || n_obj > 16384u) return;

    for (uint32_t i = 0; i < n_obj; i++) {
        uint8_t *p = objs + i * 640u;
        uint32_t sr = *(const uint32_t *)(p + 224u);
        if ((sr == 195u || sr == 196u) && g_s25_gim.sluice_cnt < 2u) {
            g_s25_gim.sluice_objs[g_s25_gim.sluice_cnt++] = p;
            uint8_t *prop = *(uint8_t **)(p + 356u);
            if (prop) g_s25_gim.sluice_prop = prop;
        } else if ((sr == 175u || (sr >= 180u && sr <= 188u) ||
                    (sr >= 191u && sr <= 193u)) && g_s25_gim.ship_cnt < 64u) {
            g_s25_gim.ship_objs[g_s25_gim.ship_cnt++] = p;
        }
    }

    if (g_s25_gim.sluice_prop) {
        /* PS2 Special SLAJ_350.07.i64 sub_2996E0: map_id==25 explicitly sets type-71 sluice HP=800.0f */
        *(float *)(g_s25_gim.sluice_prop + 12u) = 800.0f; /* f_durability */
        *(float *)(g_s25_gim.sluice_prop + 16u) = 800.0f; /* f_durability_max */
        *(float *)(g_s25_gim.sluice_prop + 20u) = 1.0f;   /* scale/defense (matches RG_Gimmick_InitModels) */
        *(int32_t *)(g_s25_gim.sluice_prop + 24u) = 3;    /* owner=3 (neutral/locked until ACT 3) */
    }
    SM5_LOGD("scen", "scen: S25 gimmick bound scene=%p sluice=%u prop=%p ships=%u",
              (void *)scene, (unsigned)g_s25_gim.sluice_cnt,
              (void *)g_s25_gim.sluice_prop, (unsigned)g_s25_gim.ship_cnt);
}

static void s25_set_ship_deck_heightfield(int vis) {
    /* Sync CPU RSG_KsgLandscape_R::height_field (RVG_LandscapePtr_R97 = 0x0075D524) on the 4 ship
     * rectangles so ships have walkable deck height Y=4200.0 (y_raw=1541) while visible, and flat
     * riverbed height Y=3049.8 (y_raw=1119) while hidden (GPU terrain VB is permanently flattened). */
    static const uint16_t k_peds[4][4] = {
        { 185u, 211u, 185u, 199u },
        { 209u, 235u, 205u, 219u },
        { 221u, 247u, 185u, 199u },
        { 257u, 283u, 185u, 199u },
    };
    uint8_t *land = *(uint8_t *const *)g_va.scenario.dat_landscape_ptr;
    if (!land) return;
    uint32_t limit_x = *(const uint32_t *)(land + 0x18u);
    uint32_t limit_z = *(const uint32_t *)(land + 0x1Cu);
    uint16_t *hf     = *(uint16_t *const *)(land + 0xA4u);
    uint32_t stride  = *(const uint32_t *)(land + 0xA8u);
    if (!hf || limit_x != 320u || limit_z != 256u || stride != 321u) return;

    uint16_t y_raw = vis ? 1541u : 1119u;
    for (int p = 0; p < 4; p++) {
        for (uint32_t gz = k_peds[p][2]; gz <= k_peds[p][3]; gz++) {
            uint16_t *row = hf + gz * stride;
            for (uint32_t gx = k_peds[p][0]; gx <= k_peds[p][1]; gx++) {
                row[gx] = y_raw;
            }
        }
    }
}

static void s25_set_ships_visible(int vis) {
    uint32_t state = vis ? 0u : 3u;
    for (uint32_t i = 0; i < g_s25_gim.ship_cnt; i++) {
        if (g_s25_gim.ship_objs[i]) {
            *(uint32_t *)(g_s25_gim.ship_objs[i] + 352u) = state; /* n_action_state */
        }
    }
    s25_set_ship_deck_heightfield(vis);
    g_s25_gim.ships_visible = (uint8_t)(vis ? 1 : 0);
}

uint8_t __cdecl port_s25_gim_dispatch_c(int act_id, void *p_scen_mgr) {
    (void)p_scen_mgr;
    s25_ensure_objects();

    switch (act_id) {
        case 0: /* Sluice gate intact & locked */
            g_s25_gim.unlocked = 0;
            g_s25_gim.broken   = 0;
            if (g_s25_gim.sluice_prop) {
                *(float *)(g_s25_gim.sluice_prop + 12u) = 800.0f;
                *(float *)(g_s25_gim.sluice_prop + 16u) = 800.0f;
                *(float *)(g_s25_gim.sluice_prop + 20u) = 1.0f;
                *(int32_t *)(g_s25_gim.sluice_prop + 24u) = 3;
            }
            for (uint32_t i = 0; i < g_s25_gim.sluice_cnt; i++) {
                *(uint32_t *)(g_s25_gim.sluice_objs[i] + 344u) = 0u; /* n_hit_state */
                *(uint32_t *)(g_s25_gim.sluice_objs[i] + 352u) = 0u; /* n_action_state */
            }
            break;

        case 1: /* Sluice gate broken (flood event EV[49]) */
            g_s25_gim.broken = 1;
            if (g_s25_gim.sluice_prop) {
                *(float *)(g_s25_gim.sluice_prop + 12u) = 0.0f;
            }
            for (uint32_t i = 0; i < g_s25_gim.sluice_cnt; i++) {
                *(uint32_t *)(g_s25_gim.sluice_objs[i] + 344u) = 2u;
                *(uint32_t *)(g_s25_gim.sluice_objs[i] + 352u) = 3u;
            }
            break;

        case 2: /* Lock water gate (invulnerable) */
            g_s25_gim.unlocked = 0;
            if (g_s25_gim.sluice_prop) {
                *(int32_t *)(g_s25_gim.sluice_prop + 24u) = 3;
            }
            break;

        case 3: /* Unlock water gate (EV[41]: attackable by Allied faction 0!) */
            g_s25_gim.unlocked = 1;
            if (g_s25_gim.sluice_prop && !g_s25_gim.broken) {
                *(int32_t *)(g_s25_gim.sluice_prop + 24u) = 1; /* Cao Cao faction 1 */
                if (*(float *)(g_s25_gim.sluice_prop + 12u) <= 0.0f) {
                    *(float *)(g_s25_gim.sluice_prop + 12u) = 800.0f;
                }
            }
            SM5_LOGD("scen", "scen: S25 water gate UNLOCKED (owner=1, hp=%.0f)",
                      g_s25_gim.sluice_prop ? (double)*(float *)(g_s25_gim.sluice_prop + 12u) : -1.0);
            break;

        case 4:
            g_s25_gim.broken = 0;
            break;

        case 5:
            g_s25_gim.broken = 1;
            break;

        case 6: /* Normal river state (PS2 ACT 6: clear flood flag, no artificial water raise) */
            g_s25_gim.flooded = 0;
            break;

        case 7: /* Flood event active (PS2 ACT 7: set flood flag; ships swept away by ACT 8) */
            g_s25_gim.flooded = 1;
            break;

        case 8: /* Hide Cao Cao river ship fleet */
            s25_set_ships_visible(0);
            break;

        case 9: /* Show Cao Cao river ship fleet (EV[34]) */
            s25_set_ships_visible(1);
            SM5_LOGD("scen", "scen: S25 river ship fleet VISIBLE (%u objs)", (unsigned)g_s25_gim.ship_cnt);
            break;

        default:
            break;
    }
    return 1;
}

uint8_t __cdecl port_s25_gim_check_c(int act_id, void *p_scen_mgr) {
    (void)p_scen_mgr;
    s25_ensure_objects();

    /* Detect live sluice gate destruction (shared p_prop_state->f_durability < 1.0f) */
    if (g_s25_gim.unlocked && !g_s25_gim.broken && g_s25_gim.sluice_prop) {
        if (*(const float *)(g_s25_gim.sluice_prop + 12u) < 1.0f) {
            g_s25_gim.broken = 1;
            for (uint32_t i = 0; i < g_s25_gim.sluice_cnt; i++) {
                if (g_s25_gim.sluice_objs[i]) {
                    *(uint32_t *)(g_s25_gim.sluice_objs[i] + 344u) = 2u;
                    *(uint32_t *)(g_s25_gim.sluice_objs[i] + 352u) = 3u;
                }
            }
            SM5_LOGI("scen", "scen: S25 water gate DESTROYED -> triggering flood events!");
        }
    }

    switch (act_id) {
        case 0:  return g_s25_gim.broken ? 0u : 1u;
        case 1:  return g_s25_gim.broken ? 1u : 0u;
        case 2:  return g_s25_gim.unlocked ? 0u : 1u;
        case 3:  return g_s25_gim.unlocked ? 1u : 0u;
        case 4:  return g_s25_gim.broken ? 0u : 1u;
        case 5:  return g_s25_gim.broken ? 1u : 0u; /* EV[48] & EV[49] cond 270(5, 1) */
        case 6:  return g_s25_gim.flooded ? 0u : 1u;
        case 7:  return g_s25_gim.flooded ? 1u : 0u;
        case 8:  return g_s25_gim.ships_visible ? 0u : 1u;
        case 9:  return g_s25_gim.ships_visible ? 1u : 0u;
        default: return 1u;
    }
}

/* ============================================================================
 * S26 (Ruxukou) Native Gimmick Handlers (0x4CF710, 0x4CF8B0)
 * ============================================================================ */

static uint32_t s26_get_battle_frame_clock(void) {
    uint8_t *bs = *(uint8_t *volatile *)VA_BATTLE_SGL_PTR;
    return bs ? *(const uint32_t *)(bs + 0x30C24u) : 0u;
}

static void s26_set_n_ship_x(float new_x) {
    uint8_t *obj = g_s26_gim.n_ship;
    if (!obj) return;
    *(float *)(obj + 0x30u)  = new_x; /* world matrix row 3 X */
    *(float *)(obj + 0x110u) = new_x; /* translation X */
    *(float *)(obj + 0x60u)  = new_x + g_s26_gim.n_ship_bbox_dx_min;
    *(float *)(obj + 0x70u)  = new_x + g_s26_gim.n_ship_bbox_dx_max;
}

static void s26_ensure_objects(void) {
    uint8_t *scene = *(uint8_t *volatile *)VA_SCENE_PTR;
    if (!scene) return;
    if (g_s26_gim.scene_ptr == (void *)scene && (g_s26_gim.se_ship || g_s26_gim.n_ship)) return;

    memset(&g_s26_gim, 0, sizeof(g_s26_gim));
    g_s26_gim.scene_ptr = (void *)scene;
    g_s26_gim.se_docked = 1u;
    g_s26_gim.n_docked  = 1u;

    uint32_t n_obj = *(const uint32_t *)(scene + 0x27F20u + 104u);
    uint8_t *objs  = *(uint8_t **)(scene + 91368u);
    if (!objs || n_obj == 0 || n_obj > 16384u) return;

    for (uint32_t i = 0; i < n_obj; i++) {
        uint8_t *p = objs + i * 640u;
        uint32_t sr = *(const uint32_t *)(p + 224u);
        if (sr == 113u) {
            float x = *(const float *)(p + 0x30u);
            float z = *(const float *)(p + 0x38u);
            if (z > 40000.0f && !g_s26_gim.se_ship) {
                g_s26_gim.se_ship = p;
            } else if (z <= 40000.0f && !g_s26_gim.n_ship) {
                g_s26_gim.n_ship = p;
                g_s26_gim.n_ship_base_x = x;
                g_s26_gim.n_ship_bbox_dx_min = *(const float *)(p + 0x60u) - x;
                g_s26_gim.n_ship_bbox_dx_max = *(const float *)(p + 0x70u) - x;
            }
        }
    }
    SM5_LOGD("scen", "scen: S26 gimmick bound scene=%p se_ship=%p n_ship=%p (base_x=%.0f)",
              (void *)scene, (void *)g_s26_gim.se_ship, (void *)g_s26_gim.n_ship,
              (double)g_s26_gim.n_ship_base_x);
}

static uint8_t port_s26_gim_dispatch_c(int act_id) {
    s26_ensure_objects();

    switch (act_id) {
        case 0: case 2: case 4: /* Rockfall zone 0..2 OFF (EV[40]) */
            g_s26_gim.rockfall_on[act_id / 2] = 0u;
            break;

        case 1: case 3: case 5: /* Rockfall zone 0..2 ON (EV[37]) */
            g_s26_gim.rockfall_on[act_id / 2] = 1u;
            break;

        case 6: /* SE sailing ship reset (EV[0], EV[31]) */
            g_s26_gim.se_sailing = 0u;
            break;

        case 7: /* SE ship departs dock (EV[29]) */
            g_s26_gim.se_sailing = 1u;
            SM5_LOGD("scen", "scen: S26 SE ship DEPARTED (ACT 7)");
            break;

        case 8: /* Show SE docked ship (EV[31]) */
            g_s26_gim.se_docked = 1u;
            if (g_s26_gim.se_ship) *(uint32_t *)(g_s26_gim.se_ship + 352u) = 0u;
            break;

        case 9: /* Hide SE docked ship (EV[29]) */
            g_s26_gim.se_docked = 0u;
            if (g_s26_gim.se_ship) *(uint32_t *)(g_s26_gim.se_ship + 352u) = 3u;
            break;

        case 10: /* North sailing ship reset (EV[0]) */
            g_s26_gim.n_sailing = 0u;
            g_s26_gim.n_arrived = 0u;
            break;

        case 11: /* North ship sails west 8600u over 344 frames (EV[33] -> C270(11,1) EV[34]) */
            g_s26_gim.n_sailing = 1u;
            g_s26_gim.n_arrived = 0u;
            g_s26_gim.n_sail_start_frame = s26_get_battle_frame_clock();
            if (g_s26_gim.n_ship) {
                s26_set_n_ship_x(g_s26_gim.n_ship_base_x + 8600.0f);
                *(uint32_t *)(g_s26_gim.n_ship + 352u) = 0u;
            }
            SM5_LOGD("scen", "scen: S26 north ship SAILING IN (ACT 11, start_frame=%u, 344f -> EV[34])",
                      (unsigned)g_s26_gim.n_sail_start_frame);
            break;

        case 12: /* Show North docked ship (EV[34]) */
            g_s26_gim.n_docked  = 1u;
            g_s26_gim.n_sailing = 0u;
            g_s26_gim.n_arrived = 1u;
            if (g_s26_gim.n_ship) {
                s26_set_n_ship_x(g_s26_gim.n_ship_base_x);
                *(uint32_t *)(g_s26_gim.n_ship + 352u) = 0u;
            }
            break;

        case 13: /* Hide North docked ship (EV[0]) */
            g_s26_gim.n_docked = 0u;
            if (g_s26_gim.n_ship && !g_s26_gim.n_sailing) {
                *(uint32_t *)(g_s26_gim.n_ship + 352u) = 3u;
            }
            break;

        default:
            break;
    }
    return 1u;
}

static uint8_t port_s26_gim_check_c(int act_id) {
    s26_ensure_objects();

    /* Advance North ship docking animation lazily whenever polled by EV[34] C270(11,1) */
    if (g_s26_gim.n_sailing && !g_s26_gim.n_arrived) {
        uint32_t now = s26_get_battle_frame_clock();
        uint32_t elapsed = (now >= g_s26_gim.n_sail_start_frame)
                         ? (now - g_s26_gim.n_sail_start_frame) : 344u;
        if (elapsed >= 344u) {
            g_s26_gim.n_arrived = 1u;
            g_s26_gim.n_sailing = 0u;
            if (g_s26_gim.n_ship) {
                s26_set_n_ship_x(g_s26_gim.n_ship_base_x);
                *(uint32_t *)(g_s26_gim.n_ship + 352u) = 0u;
            }
            SM5_LOGI("scen", "scen: S26 north ship ARRIVED at dock -> unlocking EV[34] Gan Ning raid!");
        } else if (g_s26_gim.n_ship) {
            float t = (float)elapsed / 344.0f;
            s26_set_n_ship_x(g_s26_gim.n_ship_base_x + 8600.0f * (1.0f - t));
        }
    }

    switch (act_id) {
        case 0: case 2: case 4: return g_s26_gim.rockfall_on[act_id / 2] ? 0u : 1u;
        case 1: case 3: case 5: return g_s26_gim.rockfall_on[act_id / 2] ? 1u : 0u;
        case 6:  return g_s26_gim.se_sailing ? 0u : 1u;
        case 7:  return g_s26_gim.se_sailing ? 1u : 0u;
        case 8:  return g_s26_gim.se_docked  ? 1u : 0u;
        case 9:  return g_s26_gim.se_docked  ? 0u : 1u;
        case 10: return g_s26_gim.n_arrived  ? 0u : 1u;
        case 11: return g_s26_gim.n_arrived  ? 1u : 0u; /* EV[34] cond 270(11, 1) */
        case 12: return g_s26_gim.n_docked   ? 1u : 0u;
        case 13: return g_s26_gim.n_docked   ? 0u : 1u;
        default: return 1u;
    }
}

/* ============================================================================
 * S23 Jiangdong Reinforcement Fleet Gimmick Emulation (ACT 0..3)
 *   - ACT 0 / 1 : Hide / Show Sun Ce main fleet (2 Wu warships @ Z=21000,15000, EV[0/2/48])
 *   - ACT 2 / 3 : Hide / Show Zhou Yu fleet     (2 Wu warships @ Z=32000,27000, EV[0/2/24])
 *   Transplanted at S23-Opl2 tail sr=223 (mid=190). Zero per-frame overhead.
 * ============================================================================ */

typedef struct {
    void     *scene_ptr;
    uint8_t  *grp_a[2]; /* Sun Ce fleet (z < 24000) */
    uint8_t  *grp_b[2]; /* Zhou Yu fleet (z >= 24000) */
    uint8_t   n_a;
    uint8_t   n_b;
    uint8_t   vis_a;
    uint8_t   vis_b;
} s23_gimmick_state_t;

static s23_gimmick_state_t g_s23_gim;

static void s23_ensure_objects(void) {
    uint8_t *scene = *(uint8_t *volatile *)VA_SCENE_PTR;
    if (!scene) return;
    if (g_s23_gim.scene_ptr == (void *)scene && (g_s23_gim.n_a || g_s23_gim.n_b)) return;

    memset(&g_s23_gim, 0, sizeof(g_s23_gim));
    g_s23_gim.scene_ptr = (void *)scene;
    g_s23_gim.vis_a = 1u;
    g_s23_gim.vis_b = 1u;

    uint32_t n_obj = *(const uint32_t *)(scene + 0x27F20u + 104u);
    uint8_t *objs  = *(uint8_t **)(scene + 91368u);
    if (!objs || n_obj == 0 || n_obj > 16384u) return;

    for (uint32_t i = 0; i < n_obj; i++) {
        uint8_t *p = objs + i * 640u;
        uint32_t sr = *(const uint32_t *)(p + 224u);
        if (sr == 223u) {
            float z = *(const float *)(p + 0x38u);
            if (z < 24000.0f && g_s23_gim.n_a < 2u) {
                g_s23_gim.grp_a[g_s23_gim.n_a++] = p;
            } else if (z >= 24000.0f && g_s23_gim.n_b < 2u) {
                g_s23_gim.grp_b[g_s23_gim.n_b++] = p;
            }
        }
    }
    SM5_LOGD("scen", "scen: S23 gimmick bound scene=%p grp_a=%u grp_b=%u",
              (void *)scene, (unsigned)g_s23_gim.n_a, (unsigned)g_s23_gim.n_b);
}

static void s23_set_ship_group_vis(uint8_t **arr, uint8_t cnt, uint8_t visible) {
    for (uint8_t i = 0; i < cnt; i++) {
        uint8_t *p = arr[i];
        if (!p) continue;
        *(uint32_t *)(p + 344u) = visible ? 0u : 2u;
        *(uint32_t *)(p + 352u) = visible ? 0u : 3u;
    }
}

static uint8_t port_s23_gim_dispatch_c(int act_id) {
    s23_ensure_objects();
    switch (act_id) {
        case 0: /* Hide Sun Ce main fleet (EV[0], EV[2]) */
            g_s23_gim.vis_a = 0u;
            s23_set_ship_group_vis(g_s23_gim.grp_a, g_s23_gim.n_a, 0u);
            break;
        case 1: /* Show Sun Ce main fleet (EV[48]) */
            g_s23_gim.vis_a = 1u;
            s23_set_ship_group_vis(g_s23_gim.grp_a, g_s23_gim.n_a, 1u);
            SM5_LOGD("scen", "scen: S23 Sun Ce fleet SHOWN (ACT 1)");
            break;
        case 2: /* Hide Zhou Yu fleet (EV[0], EV[2]) */
            g_s23_gim.vis_b = 0u;
            s23_set_ship_group_vis(g_s23_gim.grp_b, g_s23_gim.n_b, 0u);
            break;
        case 3: /* Show Zhou Yu fleet (EV[24]) */
            g_s23_gim.vis_b = 1u;
            s23_set_ship_group_vis(g_s23_gim.grp_b, g_s23_gim.n_b, 1u);
            SM5_LOGD("scen", "scen: S23 Zhou Yu fleet SHOWN (ACT 3)");
            break;
        default:
            break;
    }
    return 1u;
}

static uint8_t port_s23_gim_check_c(int act_id) {
    s23_ensure_objects();
    switch (act_id) {
        case 0: return g_s23_gim.vis_a ? 0u : 1u;
        case 1: return g_s23_gim.vis_a ? 1u : 0u;
        case 2: return g_s23_gim.vis_b ? 0u : 1u;
        case 3: return g_s23_gim.vis_b ? 1u : 0u;
        default: return 1u;
    }
}

/* ============================================================================
 * S27 (Jieting / 街亭之戰) Native 10-Gimmick Engine (PS2 #1059 sec[11] Parity)
 *   - ACT 0 / 1   : Extinguish / Ignite base[11] (Shu hilltop Main Camp) 3D fire
 *                   via native RG_Base_SetSceneObjectsBurning_R230 (0x4C2830)
 *                   + full base[11] b_burning (+0x16C) sync (50 structures / 44 fire anchors).
 *   - ACT 2..7    : East-cliff 3 groups x 3 rockfall emitters (OFF=2/4/6, ON=3/5/7)
 *                   spawning native PC 3D rolling boulders (bullet 247/246) with
 *                   authentic PS2 downhill launch velocity & PC slope-bounce physics.
 *                   0.5 ns fast-path check when rockfall_mask == 0; 0 DrawLoop hooks.
 *   - ACT 8 / 9   : Central 2x9 馬防柵 toggle (prop_type 7700: 9 spiked barricades
 *                   vs prop_type 7701: 9x3=27 camouflaged straw mound sub-objects).
 * ============================================================================ */

typedef struct port_s27_rock_emitter_s {
    float x;
    float y;
    float z;
    float vx;
    float vz;
} port_s27_rock_emitter_t;

/* Exact PS2 #1059 sec[11]/sec[7] 3x3 east-cliff emitters converted to PC coords
 * (north-rim grp0[1..2] nudged +342u south onto ny~0.75 slope so boulders roll cleanly). */
static const port_s27_rock_emitter_t k_s27_rock_emitters[9] = {
    /* Group 0 (ACT 3/2, North-East cliff rim) */
    { 66400.0f, 4792.0f, 34532.0f, -8.5f, -1.5f },
    { 66027.0f, 5042.0f, 33450.0f, -1.0f,  8.5f },
    { 64545.0f, 5050.0f, 33250.0f, -1.0f,  8.5f },
    /* Group 1 (ACT 5/4, Mid-East cliff rim) */
    { 63350.0f, 4662.0f, 39619.0f, -7.5f, -4.5f },
    { 63550.0f, 4973.0f, 41497.0f, -8.5f,  0.0f },
    { 63500.0f, 4971.0f, 40479.0f, -8.5f,  2.0f },
    /* Group 2 (ACT 7/6, South-East cliff rim) */
    { 62650.0f, 4774.0f, 45520.0f, -8.5f,  1.5f },
    { 62700.0f, 4909.0f, 44617.0f, -8.5f,  1.0f },
    { 62680.0f, 4841.0f, 46506.0f, -8.5f, -0.8f },
};

typedef struct port_s27_gimmick_s {
    void     *scene_ptr;            /* detects new battle / retry automatically */
    uint8_t  *barricade_on[32];     /* prop_type 7700 (tag=77, sub=0): 9 standing spiked barricades */
    uint32_t  barricade_on_cnt;
    uint8_t  *barricade_off[64];    /* prop_type 7701 (tag=77, sub=1): 27 camouflaged straw mounds */
    uint32_t  barricade_off_cnt;
    uint8_t   fire_on;              /* ACT[1] ON / ACT[0] OFF */
    uint8_t   rockfall_mask;        /* bit 0..2 = groups 0..2 active */
    uint8_t   barricades_active;    /* 0 = hidden/camouflaged (ACT 8), 1 = deployed (ACT 9) */
    uint8_t   barricades_inited;
    uint32_t  rock_tick_accum;
    uint32_t  rock_next_slot;
    uint32_t  rock_rng;
} port_s27_gimmick_t;

static port_s27_gimmick_t g_s27_gim;

static void s27_ensure_objects(void) {
    uint8_t *scene = *(uint8_t *volatile *)VA_SCENE_PTR;
    if (!scene) return;
    if (g_s27_gim.scene_ptr == (void *)scene &&
        (g_s27_gim.barricade_on_cnt > 0u || g_s27_gim.barricade_off_cnt > 0u)) {
        return;
    }

    memset(&g_s27_gim, 0, sizeof(g_s27_gim));
    g_s27_gim.scene_ptr = (void *)scene;
    g_s27_gim.rock_rng  = 0x5271A3C9u;

    uint32_t n_obj = *(const uint32_t *)(scene + 0x27F20u + 104u);
    uint8_t *objs  = *(uint8_t **)(scene + 91368u);
    if (!objs || n_obj == 0u || n_obj > 16384u) return;

    for (uint32_t i = 0; i < n_obj; i++) {
        uint8_t *p = objs + i * 640u;
        int32_t tag = *(const int32_t *)(p + 228u);
        int32_t sub = *(const int32_t *)(p + 232u);
        if (tag == 77) {
            if (sub == 0 && g_s27_gim.barricade_on_cnt < 32u) {
                g_s27_gim.barricade_on[g_s27_gim.barricade_on_cnt++] = p;
            } else if (sub == 1 && g_s27_gim.barricade_off_cnt < 64u) {
                g_s27_gim.barricade_off[g_s27_gim.barricade_off_cnt++] = p;
            }
        }
    }
    SM5_LOGD("scen", "scen: S27 gimmick bound scene=%p bar_on=%u bar_off=%u",
              (void *)scene, (unsigned)g_s27_gim.barricade_on_cnt,
              (unsigned)g_s27_gim.barricade_off_cnt);
}

static void s27_set_hilltop_fire(int burning) {
    uint8_t *base_mgr = *(uint8_t *volatile *)VA_BASE_MGR_PTR;
    uint8_t ok_native = 0u;
    if (base_mgr) {
        ok_native = port_call_base_set_burning(base_mgr, 11, burning ? 1 : 0);
    }

    /* Ensure all base[11] hilltop camp structures (including watchtowers sub=0 & flag sub=5
     * beyond 0x4C2830's sub==10 loop) toggle b_burning (+0x16C) cleanly in unison. */
    uint32_t touched = 0u;
    uint8_t *scene = *(uint8_t *volatile *)VA_SCENE_PTR;
    if (scene) {
        uint32_t n_obj = *(const uint32_t *)(scene + 0x27F20u + 104u);
        uint8_t *objs  = *(uint8_t **)(scene + 91368u);
        if (objs && n_obj > 0u && n_obj <= 16384u) {
            uint32_t val = burning ? 1u : 0u;
            for (uint32_t i = 0; i < n_obj; i++) {
                uint8_t *p = objs + i * 640u;
                if (*(const int32_t *)(p + 228u) == 11) {
                    *(uint32_t *)(p + 0x16Cu) = val;
                    touched++;
                }
            }
        }
    }
    g_s27_gim.fire_on = burning ? 1u : 0u;
    SM5_LOGI("scen", "scen: S27 hilltop fire %s (base[11] native=%u touched=%u objs)",
              burning ? "IGNITED (ACT 1)" : "EXTINGUISHED (ACT 0)",
              (unsigned)ok_native, (unsigned)touched);
}

static void s27_set_barricades(int active) {
    for (uint32_t i = 0; i < g_s27_gim.barricade_on_cnt; i++) {
        uint8_t *p = g_s27_gim.barricade_on[i];
        if (!p) continue;
        *(uint32_t *)(p + 344u) = active ? 0u : 2u; /* n_hit_state */
        *(uint32_t *)(p + 352u) = active ? 0u : 3u; /* n_action_state: 0=visible+solid, 3=hidden */
    }
    for (uint32_t i = 0; i < g_s27_gim.barricade_off_cnt; i++) {
        uint8_t *p = g_s27_gim.barricade_off[i];
        if (!p) continue;
        *(uint32_t *)(p + 344u) = active ? 2u : 0u;
        *(uint32_t *)(p + 352u) = active ? 3u : 0u;
    }
    g_s27_gim.barricades_active = active ? 1u : 0u;
    g_s27_gim.barricades_inited = 1u;
    SM5_LOGD("scen", "scen: S27 central barricades %s (on=%u off=%u)",
              active ? "DEPLOYED (ACT 9)" : "HIDDEN/CAMOUFLAGED (ACT 8)",
              (unsigned)g_s27_gim.barricade_on_cnt,
              (unsigned)g_s27_gim.barricade_off_cnt);
}

static inline uint32_t s27_next_rng(void) {
    uint32_t x = g_s27_gim.rock_rng;
    if (x == 0u) x = 0x5271A3C9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_s27_gim.rock_rng = x;
    return x;
}

static int s27_any_player_near(float ex, float ez, float max_dist_sq) {
    uint8_t *sctx = *(uint8_t *volatile *)VA_STAGE_CTX_PTR;
    uint8_t *pbr  = *(uint8_t *volatile *)VA_PLAYER_REC_PTR;
    if (!sctx || !pbr) return 0;
    uint32_t pcnt = *(const uint32_t *)(pbr + 496u);
    if (pcnt == 0u) pcnt = 1u;
    if (pcnt > 2u) pcnt = 2u;
    for (uint32_t i = 0; i < pcnt; i++) {
        int32_t pslot = *(const int32_t *)(pbr + 248u * i + 152u);
        if (pslot >= 0 && pslot < 80) {
            const uint8_t *cmd = sctx + 672u + 248u * (uint32_t)pslot;
            float dx = *(const float *)(cmd + 24u) - ex;
            float dz = *(const float *)(cmd + 32u) - ez;
            if (dx * dx + dz * dz <= max_dist_sq) return 1;
        }
    }
    return 0;
}

static void s27_rockfall_tick(void) {
    /* Auto-clear on battle exit, retry, or map switch so rockfall never leaks. */
    typedef uint32_t *(__cdecl *fn_rt_t)(void);
    uint32_t *rt = ((fn_rt_t)VA_GET_STAGE_RT)();
    void *scene = *(void *volatile *)VA_SCENE_PTR;
    if (!rt || rt[4] != 27u || !scene || scene != g_s27_gim.scene_ptr) {
        g_s27_gim.rockfall_mask = 0u;
        return;
    }
    /* Skip during cutscenes/pause (same bit 3 check as RG_CActionMgr_SpawnBulletIfSimAllowed_R170). */
    if ((rt[0] & 8u) != 0u) return;

    g_s27_gim.rock_tick_accum++;
    if (g_s27_gim.rock_tick_accum < 20u) return;
    g_s27_gim.rock_tick_accum = 0u;

    uint8_t *act_mgr = *(uint8_t *volatile *)VA_ACTION_MGR_PTR;
    if (!act_mgr) act_mgr = *(uint8_t *volatile *)VA_IF_ACT_MGR_PTR;
    if (!act_mgr) return;
    uint8_t *blist = *(uint8_t **)(act_mgr + 16u);
    if (!blist) return;

    /* Count active rockfall boulders & find first free CBullet slot (matches 0x4FC390 scan). */
    uint32_t active_rocks = 0u;
    uint32_t free_slot    = 100u;
    for (uint32_t s = 0u; s < 100u; s++) {
        const uint8_t *b = blist + s * 156u;
        if (b[0x92u] == 0u) {
            if (free_slot == 100u) free_slot = s;
        } else {
            int16_t bid = *(const int16_t *)(b + 0x74u);
            if (bid >= 245 && bid <= 247) active_rocks++;
        }
    }
    if (free_slot >= 100u || active_rocks >= 12u) return;

    /* Pick next active emitter (round-robin across enabled groups) within 11,000u of a player. */
    uint32_t chosen = 9u;
    for (uint32_t tries = 0u; tries < 9u; tries++) {
        uint32_t idx = (g_s27_gim.rock_next_slot + tries) % 9u;
        uint32_t grp = idx / 3u;
        if ((g_s27_gim.rockfall_mask & (1u << grp)) == 0u) continue;
        const port_s27_rock_emitter_t *em = &k_s27_rock_emitters[idx];
        if (s27_any_player_near(em->x, em->z, 11000.0f * 11000.0f)) {
            chosen = idx;
            g_s27_gim.rock_next_slot = (idx + 1u) % 9u;
            break;
        }
    }
    if (chosen >= 9u) return;

    const port_s27_rock_emitter_t *em = &k_s27_rock_emitters[chosen];
    uint32_t r1 = s27_next_rng();
    uint32_t r2 = s27_next_rng();
    float jx = ((float)(int32_t)(r1 & 0xFFu) - 127.5f) * 1.4f;       /* +/- ~180u */
    float jz = ((float)(int32_t)((r1 >> 8) & 0xFFu) - 127.5f) * 1.4f;
    float jy = 320.0f + (float)((r1 >> 16) & 0xFFu) * 0.9f;          /* +320..+550u drop */
    float sp = 0.85f + (float)(r2 & 0xFFu) * (0.35f / 255.0f);       /* 0.85x..1.20x speed */
    int bullet_id = ((r2 >> 8) % 100u < 65u) ? 247 : 246;            /* 65% large (PS2 247), 35% medium (246) */

    typedef void (__cdecl *fn_spawn_bullet_sim_t)(
        int, uint32_t, int,
        float, float, float, float,
        float, float, float, float);
    fn_spawn_bullet_sim_t fn_spawn = (fn_spawn_bullet_sim_t)(uintptr_t)VA_SPAWN_BULLET_SIM;
    fn_spawn(bullet_id, 0x07u, 3,
             em->x + jx, em->y + jy, em->z + jz, 1.0f,
             0.0f, -1.0f, 0.0f, 0.0f);

    /* Apply authentic PS2 cliff-rim launch velocity onto the freshly spawned CBullet
     * (tech_def[245..247] has spd=0; giving downhill vx/vz ensures every boulder clears
     * the cliff lip and enters PC's native 0x4FD530/0x4FA890 bounce & slope-roll physics!). */
    uint8_t *b = blist + free_slot * 156u;
    if (b[0x92u] != 0u && *(const int16_t *)(b + 0x74u) == (int16_t)bullet_id) {
        *(float *)(b + 0x30u) = em->vx * sp;
        *(float *)(b + 0x34u) = -4.0f;
        *(float *)(b + 0x38u) = em->vz * sp;
        *(float *)(b + 0x3Cu) = 0.0f;
        LONG n_spawned = InterlockedIncrement(&g_stat_s27_rocks_spawned);
        if (n_spawned == 1) {
            SM5_LOGI("scen", "scen: S27 first 3D rockfall boulder spawned (slot=%u id=%d em=%u pos=%.0f,%.0f,%.0f vel=%.1f,%.1f)",
                      (unsigned)free_slot, bullet_id, (unsigned)chosen,
                      (double)(em->x + jx), (double)(em->y + jy), (double)(em->z + jz),
                      (double)(em->vx * sp), (double)(em->vz * sp));
        }
    }
}

static uint8_t __stdcall port_gim_tick_wrapper(void *p_gimmick_mgr) {
    typedef uint8_t (__stdcall *fn_tick_t)(void *);
    uint8_t ret = ((fn_tick_t)g_orig_gim_tick)(p_gimmick_mgr);
    if (g_s27_gim.rockfall_mask != 0u) {
        s27_rockfall_tick();
    }
    return ret;
}

static uint8_t port_s27_gim_dispatch_c(int act_id) {
    s27_ensure_objects();
    InterlockedIncrement(&g_stat_s27_gim_dispatches);

    switch (act_id) {
        case 0: /* Hilltop fire OFF (57sn EV[25], 58sn EV[0/20]) */
            s27_set_hilltop_fire(0);
            break;
        case 1: /* Hilltop fire ON (57sn EV[23], 58sn EV[18]) */
            s27_set_hilltop_fire(1);
            break;
        case 2: case 4: case 6: { /* East cliff rockfall group 0..2 OFF (58sn EV[0/37]) */
            uint8_t bit = (uint8_t)(1u << ((act_id - 2) / 2));
            uint8_t prev = g_s27_gim.rockfall_mask;
            g_s27_gim.rockfall_mask &= (uint8_t)~bit;
            if (prev != g_s27_gim.rockfall_mask) {
                SM5_LOGD("scen", "scen: S27 rockfall grp %d OFF (ACT %d, mask=0x%X)",
                          (act_id - 2) / 2, act_id, (unsigned)g_s27_gim.rockfall_mask);
            }
            break;
        }
        case 3: case 5: case 7: { /* East cliff rockfall group 0..2 ON (57sn EV[39], 58sn EV[36]) */
            uint8_t bit = (uint8_t)(1u << ((act_id - 3) / 2));
            g_s27_gim.rockfall_mask |= bit;
            g_s27_gim.rock_tick_accum = 19u; /* launch first boulder immediately on next tick! */
            SM5_LOGI("scen", "scen: S27 rockfall grp %d ON (ACT %d, mask=0x%X)",
                      (act_id - 3) / 2, act_id, (unsigned)g_s27_gim.rockfall_mask);
            break;
        }
        case 8: /* Central 2x9 barricades initial camouflaged state (57sn/58sn EV[0]) */
            s27_set_barricades(0);
            break;
        case 9: /* Central 2x9 barricades DEPLOYED (58sn EV[25]) */
            s27_set_barricades(1);
            break;
        default:
            break;
    }
    return 1u;
}

static uint8_t port_s27_gim_check_c(int act_id) {
    s27_ensure_objects();
    switch (act_id) {
        case 0: return g_s27_gim.fire_on ? 0u : 1u;
        case 1: return g_s27_gim.fire_on ? 1u : 0u;
        case 2: case 4: case 6:
            return (g_s27_gim.rockfall_mask & (1u << ((act_id - 2) / 2))) ? 0u : 1u;
        case 3: case 5: case 7:
            return (g_s27_gim.rockfall_mask & (1u << ((act_id - 3) / 2))) ? 1u : 0u;
        case 8: return (g_s27_gim.barricades_inited && !g_s27_gim.barricades_active) ? 1u : 0u;
        case 9: return (g_s27_gim.barricades_inited &&  g_s27_gim.barricades_active) ? 1u : 0u;
        default: return 1u;
    }
}

uint8_t __cdecl port_ext_gim_dispatch_c(int act_id, void *p_scen_mgr, uint32_t map_id) {
    if (map_id == 23u) return port_s23_gim_dispatch_c(act_id);
    if (map_id == 25u) return port_s25_gim_dispatch_c(act_id, p_scen_mgr);
    if (map_id == 26u) return port_s26_gim_dispatch_c(act_id);
    if (map_id == 27u) return port_s27_gim_dispatch_c(act_id);
    return 1u;
}

uint8_t __cdecl port_ext_gim_check_c(int act_id, void *p_scen_mgr, uint32_t map_id) {
    if (map_id == 23u) return port_s23_gim_check_c(act_id);
    if (map_id == 25u) return port_s25_gim_check_c(act_id, p_scen_mgr);
    if (map_id == 26u) return port_s26_gim_check_c(act_id);
    if (map_id == 27u) return port_s27_gim_check_c(act_id);
    return 1u;
}

/* Map 7 (Chibi) Fire Boat arrival check for upgraded PS2 Special 16sn/17sn C270(31, 1):
 * PC S07-Act[7] ('E', mode=0) returns state==2 immediately on launch frame 1, whereas PS2
 * sub_18D950 sets arrival bit 0x10 after 1200 frames (20.0s, matching PC vanilla 16sn EV[138]
 * C110(12,7) where FireBoat pE sails west from x=58000 at 5.0u/f -> x=52000). */
uint8_t __cdecl __attribute__((used)) port_s07_fireboat_arrived_c(void) {
    uint8_t *gmgr = *(uint8_t *volatile *)VA_GIMMICK_MGR_PTR;
    if (!gmgr) return 0u;
    uint8_t *p_boat = *(uint8_t **)(gmgr + 0x10u);
    if (!p_boat) return 0u;
    uint32_t st = *(const uint32_t *)(p_boat + 144u);
    if (st == 3u || st == 5u) return 1u;
    if (st == 2u) {
        float x = *(const float *)(p_boat + 64u);
        if (x <= 52000.0f) return 1u;
    }
    return 0u;
}

uint8_t __cdecl port_hud_gate_ext_c(uint32_t map_id, int player_idx,
                                    uint32_t *p_area, int *p_fac,
                                    int *p_hp_cur, uint32_t *p_hp_max) {
    *p_area   = 2u;
    *p_fac    = 3;
    *p_hp_cur = 0;
    *p_hp_max = 1u;

    if (map_id != 25u) return 0u; /* Guards all extended maps 23..34 from OOB 0x720420 read! */

    s25_ensure_objects();
    if (!g_s25_gim.unlocked || g_s25_gim.broken || !g_s25_gim.sluice_prop) return 0u;

    float hp_cur = *(const float *)(g_s25_gim.sluice_prop + 12u);
    float hp_max = *(const float *)(g_s25_gim.sluice_prop + 16u);
    if (hp_cur <= 0.0f) return 0u;

    /* Fetch player world position via exact same chain as stock 0x5392CF..0x53931B,
     * honoring native gfx/unitcap P1 (StageCtx+0x32200) externalization & cap bounds. */
    uint8_t *pbr  = *(uint8_t *volatile *)VA_PLAYER_REC_PTR;
    uint8_t *sctx = *(uint8_t *volatile *)VA_STAGE_CTX_PTR;
    if (!pbr || !sctx || player_idx < 0 || player_idx > 1) return 0u;

    uint32_t uc_cap = 150u;
    uint8_t *uc_p1  = sctx + 0x32200u;
    content_scenario_get_unitcap_p1(sctx, &uc_cap, &uc_p1);

    uint32_t sub_idx = *(const uint32_t *)(pbr + (uint32_t)player_idx * 0xF8u + 0xA0u);
    if (sub_idx >= uc_cap) return 0u;
    int32_t  ent_id  = *(const int32_t *)(uc_p1 + sub_idx * 0x2Cu + 0x0Cu);
    if (ent_id < 0 || (uint32_t)ent_id >= uc_cap) return 0u;

    uint8_t *act_mgr = *(uint8_t *volatile *)VA_ACTION_MGR_PTR;
    if (!act_mgr) act_mgr = *(uint8_t *volatile *)VA_IF_ACT_MGR_PTR;
    if (!act_mgr) return 0u;
    void *container = *(void **)(act_mgr + 8u);
    if (!container) return 0u;

    void *p_act = port_call_act_get_slot(ent_id, container);
    if (!p_act) return 0u;

    uintptr_t vtbl = *(const uintptr_t *)p_act;
    if (!vtbl) return 0u;
    typedef const float *(__thiscall *fn_get_pos_t)(void *);
    fn_get_pos_t fn_pos = *(const fn_get_pos_t *)(vtbl + 0x78u);
    if (!fn_pos) return 0u;
    const float *pos = fn_pos(p_act);
    if (!pos) return 0u;

    /* Approach box around sluice gate doors (center 15090, 15500) */
    if (pos[0] >= 14000.0f && pos[0] <= 16400.0f &&
        pos[2] >= 14200.0f && pos[2] <= 16800.0f) {
        *p_area   = 0u;
        *p_fac    = *(const int32_t *)(g_s25_gim.sluice_prop + 24u);
        *p_hp_cur = (int)hp_cur;
        uint32_t imax = (uint32_t)hp_max;
        *p_hp_max = (imax <= 1u) ? 1u : imax;
        return 1u;
    }
    return 0u;
}

/* ============================================================================
 * M-T23: PS2 Special Victory Condition Types 6 & 7 + cond 290 OOB Guard
 *   - M-T23a @ 0x00433360 (RG_StageCond_AssignVictoryDefeatSlots_R159):
 *       Exact PS2 SLAJ_350.07 0x00280E70 parity: adds win_type == 6
 *       (SP 51 Guandu Yuan Shao: defeat Cao Cao OR capture Base 9 -> chief[1]=15)
 *       and win_type == 7 (SP 52 Hebei: defeat 4 Yuan officers -> assign 4 slots).
 *       Prevents vanilla default branch from clobbering chief[1] = 80, which made
 *       cond 290 (0x53C9A0) read OOB StageCtx+0x507C (MSB of StageCtx+0x5254 ptr)!
 *   - M-T23b @ 0x00431DF5 (RG_StageCond_UpdateVictoryDefeatMarks_R159):
 *       Exact PS2 SLAJ_350.07 0x00282690 parity with 0 cycles overhead on
 *       win_type == 0/1: win_type == 6 jumps to vanilla case 0 (0x431C06: 0x40 +
 *       boss mark + 0x400); win_type == 7 marks all 4 targets with 0x40 + boss mark.
 *   - M-T23c @ 0x0053C9B9 (RG_EventCond_CheckFactionChiefStatus / cond 290):
 *       Defensive bounds check chief < 80 -> never reads OOB into stage_time_rows[0].
 * ============================================================================ */

static void assign_chief_from_row132(uint8_t *sc, uint32_t slot) {
    if (slot >= 36u) return;
    int32_t team = *(const int32_t *)(sc + 0x33C38u + slot * 0x84u);
    if (team < 0) team = 0;
    if (team >= 2) team = 2;
    *(uint32_t *)(sc + 0x34F28u + (uint32_t)team * 4u) = slot;
}

void __cdecl __attribute__((used)) port_assign_win_lose_slots_c(const uint32_t *ml) {
    uint8_t *sc = *(uint8_t * const *)(uintptr_t)VA_STAGE_CTX_PTR;
    if (!sc || !ml) return;

    uint32_t win_type  = ml[36]; /* +0x090 */
    uint32_t lose_type = ml[75]; /* +0x12C */

    switch (win_type) {
    case 0u:
    case 6u: /* PS2 Special: Officer OR Base (SP 51 Guandu Yuan Shao) */
        assign_chief_from_row132(sc, ml[1]);
        break;
    case 5u:
        assign_chief_from_row132(sc, ml[1]);
        assign_chief_from_row132(sc, ml[7]);
        break;
    case 7u: /* PS2 Special: 4 Officers (SP 52 Hebei) */
        assign_chief_from_row132(sc, ml[1]);
        assign_chief_from_row132(sc, ml[7]);
        assign_chief_from_row132(sc, ml[13]);
        assign_chief_from_row132(sc, ml[19]);
        break;
    default:
        *(uint32_t *)(sc + 0x34F2Cu) = 80u;
        *(uint32_t *)(sc + 0x34F30u) = 80u;
        break;
    }

    if (lose_type == 1u || lose_type == 3u) {
        *(uint32_t *)(sc + 0x34F28u) = ml[40]; /* +0x0A0 */
    } else if (lose_type != 0u && lose_type != 4u) {
        /* Covers vanilla lose_type==2 and PS2 Special lose_type==5 (Base Falls: SP 50/58) */
        *(uint32_t *)(sc + 0x34F28u) = 80u;
    }

    if (win_type == 6u || win_type == 7u || lose_type == 5u) {
        SM5_LOGD("scen", "scen: M-T23 AssignWinLoseSlots(win=%u, lose=%u) -> chiefs=[%u,%u,%u]",
                  (unsigned)win_type, (unsigned)lose_type,
                  (unsigned)*(const uint32_t *)(sc + 0x34F28u),
                  (unsigned)*(const uint32_t *)(sc + 0x34F2Cu),
                  (unsigned)*(const uint32_t *)(sc + 0x34F30u));
    }
}

void content_scenario_get_unitcap_p1(uint8_t *sc, uint32_t *out_cap, uint8_t **out_p1) {
    uint32_t cap = 150u;
    uint8_t *p1  = sc ? (sc + 0x32200u) : NULL;

    if (gfx_unitcap_is_active()) {
        cap = gfx_unitcap_get_cap();
        if (out_p1) {
            void *ext = gfx_unitcap_get_p1_states();
            if (ext) p1 = (uint8_t *)ext;
        }
    }
    if (out_cap) *out_cap = cap;
    if (out_p1)  *out_p1  = p1;
}

void __cdecl __attribute__((used)) port_mark_win_type7_c(uint8_t *sc, const uint32_t *ml) {
    if (!sc || !ml) return;
    uint32_t uc_cap = 150u;
    uint8_t *uc_p1  = sc + 0x32200u;
    content_scenario_get_unitcap_p1(sc, &uc_cap, &uc_p1);
    /* PS2 SLAJ_350.07 0x00282690 case 7: mark all 4 target officers with 0x40 + sub_282BC0(1) (no 0x400) */
    for (uint32_t k = 0; k < 4u; k++) {
        uint32_t slot = ml[1u + k * 6u]; /* +0x04, +0x1C, +0x34, +0x4C */
        if (slot >= 80u) continue;
        uint8_t *cmd = sc + 0x2A0u + slot * 0xF8u;
        uint16_t *p_flags = (uint16_t *)(cmd + 0x5Cu);
        *p_flags |= 0x0040u;
        if ((*p_flags & 0x0007u) == 0u) {
            int32_t row_idx = *(const int32_t *)(cmd + 0x4Cu);
            int32_t row_cnt = *(const int32_t *)(cmd + 0xF0u);
            uint16_t str_id = 0u;
            if (row_idx >= 0 && row_idx < row_cnt) {
                const uint16_t *p_rows = *(const uint16_t * const *)(cmd + 0xE8u);
                if (p_rows) str_id = p_rows[row_idx];
            }
            if (str_id < 300u) {
                uint8_t *str_row = sc + 0x5020u + (uint32_t)str_id * 0x268u;
                str_row[0x50u] |= 0x08u;
                if ((str_row[0x10u] & 0x01u) && (str_row[0x14u] & 0x01u)) {
                    uint32_t sub_idx = *(const uint32_t *)(str_row + 0x34u);
                    if (sub_idx < uc_cap) {
                        uc_p1[sub_idx * 0x2Cu + 0x28u] |= 0x02u;
                    }
                }
            }
        }
    }
}

/* ---- Inline Intel-syntax x86 Detours & Call Bridges for 0x53CED0 & 0x540070 ---- */
__asm__(
".text\n"

/* Detour @ 0x53CED0: int * __thiscall (ecx=this, [esp+4]=p_cond, [esp+8]=p_result) ret 8
 * Fast-path passthrough for NULL or op outside [340..380] -> zero overhead on stock ops! */
".globl _port_detour_eval_cond\n"
"_port_detour_eval_cond:\n"
"    mov  eax, dword ptr [esp+4]\n"
"    test eax, eax\n"
"    jz   .L_cond_pass\n"
"    mov  eax, dword ptr [eax]\n"
"    cmp  eax, 340\n"
"    jb   .L_cond_pass\n"
"    cmp  eax, 380\n"
"    ja   .L_cond_pass\n"
"    push dword ptr [esp+8]\n"   /* p_result */
"    push dword ptr [esp+8]\n"   /* p_cond */
"    push ecx\n"                 /* p_this */
"    call _port_eval_cond_ext_c\n"
"    add  esp, 12\n"
"    ret  8\n"
".L_cond_pass:\n"
"    jmp  dword ptr [_g_tramp_eval_cond]\n"

/* Bridge: int * __cdecl port_call_orig_eval_cond(void *p_this, int32_t *p_cond, uint32_t *p_res) */
".globl _port_call_orig_eval_cond\n"
"_port_call_orig_eval_cond:\n"
"    mov  ecx, dword ptr [esp+4]\n"
"    push dword ptr [esp+12]\n"
"    push dword ptr [esp+12]\n"
"    call dword ptr [_g_tramp_eval_cond]\n"
"    ret\n"

/* Detour @ 0x540070: int * __userpurge@<eax>(eax=p_out_dir, ecx=p_dir, [esp+4]=p_cmd) ret 4
 * Fast-path passthrough unless op in [620..740] or (op==60 && p_cmd[1]>=192) */
".globl _port_detour_exec_act\n"
"_port_detour_exec_act:\n"
"    mov  edx, dword ptr [esp+4]\n"
"    test edx, edx\n"
"    jz   .L_act_pass\n"
"    push eax\n"                 /* preserve p_out_dir */
"    mov  eax, dword ptr [edx]\n"
"    cmp  eax, 620\n"
"    jb   .L_act_chk60\n"
"    cmp  eax, 740\n"
"    jbe  .L_act_handle\n"
"    pop  eax\n"
"    jmp  dword ptr [_g_tramp_exec_act]\n"
".L_act_chk60:\n"
"    cmp  eax, 60\n"
"    jne  .L_act_pop_pass\n"
"    mov  eax, dword ptr [_g_sm5_scen_stock_mov_cnt]\n"
"    cmp  dword ptr [edx+4], eax\n"
"    jge  .L_act_handle\n"
".L_act_pop_pass:\n"
"    pop  eax\n"
".L_act_pass:\n"
"    jmp  dword ptr [_g_tramp_exec_act]\n"
".L_act_handle:\n"
"    pop  eax\n"                 /* eax = p_out_dir */
"    push edx\n"                 /* arg3: p_cmd */
"    push ecx\n"                 /* arg2: p_dir */
"    push eax\n"                 /* arg1: p_out_dir */
"    call _port_exec_act_ext_c\n"
"    add  esp, 12\n"
"    ret  4\n"

/* Bridge: int * __cdecl port_call_orig_exec_act(void *p_out_dir, void *p_dir, int32_t *p_cmd) */
".globl _port_call_orig_exec_act\n"
"_port_call_orig_exec_act:\n"
"    mov  eax, dword ptr [esp+4]\n"
"    mov  ecx, dword ptr [esp+8]\n"
"    push dword ptr [esp+12]\n"
"    call dword ptr [_g_tramp_exec_act]\n"
"    ret\n"

/* Bridge: void * __cdecl port_call_act_get_slot(int ent_id, void *p_container) */
".globl _port_call_act_get_slot\n"
"_port_call_act_get_slot:\n"
"    mov  eax, dword ptr [esp+4]\n"
"    mov  ecx, dword ptr [esp+8]\n"
"    call dword ptr [_g_sm5_scen_va_act_get_slot]\n"
"    ret\n"

/* Bridge: uint8_t __cdecl port_call_base_set_burning(void *p_base_mgr, int base_idx, int b_burning)
 * Targets 0x004C2830 (RG_Base_SetSceneObjectsBurning_R230): esi=p_base_mgr, [esp+4]=idx, [esp+8]=flag, ret 8 */
".globl _port_call_base_set_burning\n"
"_port_call_base_set_burning:\n"
"    push esi\n"
"    mov  esi, dword ptr [esp+8]\n"
"    push dword ptr [esp+16]\n"
"    push dword ptr [esp+16]\n"
"    call dword ptr [_g_sm5_scen_va_base_burn]\n"
"    pop  esi\n"
"    ret\n"

/* Detour @ 0x4CF710: RG_StageGimmick_DispatchAction_S214(eax=act_id, ecx=p_scen_mgr) retn */
".globl _port_detour_gim_disp\n"
"_port_detour_gim_disp:\n"
"    mov  edx, dword ptr [_g_sm5_scen_va_scen_mgr_ptr]\n"
"    mov  edx, dword ptr [edx]\n"
"    test edx, edx\n"
"    jz   .L_gdisp_pass\n"
"    mov  edx, dword ptr [edx+16]\n"
"    cmp  edx, 23\n"
"    je   .L_gdisp_ext\n"
"    cmp  edx, 25\n"
"    je   .L_gdisp_ext\n"
"    cmp  edx, 26\n"
"    je   .L_gdisp_ext\n"
"    cmp  edx, 27\n"
"    jne  .L_gdisp_pass\n"
".L_gdisp_ext:\n"
"    push edx\n"
"    push ecx\n"
"    push eax\n"
"    call _port_ext_gim_dispatch_c\n"
"    add  esp, 12\n"
"    ret\n"
".L_gdisp_pass:\n"
"    jmp  dword ptr [_g_tramp_gim_disp]\n"

/* Detour @ 0x4CF8B0: RG_StageGimmick_CheckActionState_S214(eax=act_id, ecx=p_scen_mgr) retn
 * Vanilla 0x4CF8B0 never touches XMM; MSVC LTCG callers keep live floats across it:
 *   - RG_BriefingMap_SubmitSceneModels_S214 (0x48C93E/991/9D6/A13): xmm0 live -> [eax+44h]
 *   - RG_HudTarget_FindNearestGimmickGate_R167 (0x539362): xmm0..xmm3 live across call!
 * Preserve xmm0..xmm7 on the mod C-call branches (.L_gchk_ext / .L_gchk_m7); zero overhead on .L_gchk_pass. */
".globl _port_detour_gim_chk\n"
"_port_detour_gim_chk:\n"
"    mov  edx, dword ptr [_g_sm5_scen_va_scen_mgr_ptr]\n"
"    mov  edx, dword ptr [edx]\n"
"    test edx, edx\n"
"    jz   .L_gchk_pass\n"
"    mov  edx, dword ptr [edx+16]\n"
"    cmp  edx, 7\n"
"    je   .L_gchk_m7\n"
"    cmp  edx, 23\n"
"    je   .L_gchk_ext\n"
"    cmp  edx, 25\n"
"    je   .L_gchk_ext\n"
"    cmp  edx, 26\n"
"    je   .L_gchk_ext\n"
"    cmp  edx, 27\n"
"    jne  .L_gchk_pass\n"
".L_gchk_ext:\n"
"    sub  esp, 128\n"
"    movups xmmword ptr [esp +   0], xmm0\n"
"    movups xmmword ptr [esp +  16], xmm1\n"
"    movups xmmword ptr [esp +  32], xmm2\n"
"    movups xmmword ptr [esp +  48], xmm3\n"
"    movups xmmword ptr [esp +  64], xmm4\n"
"    movups xmmword ptr [esp +  80], xmm5\n"
"    movups xmmword ptr [esp +  96], xmm6\n"
"    movups xmmword ptr [esp + 112], xmm7\n"
"    push edx\n"
"    push ecx\n"
"    push eax\n"
"    call _port_ext_gim_check_c\n"
"    add  esp, 12\n"
"    movups xmm0, xmmword ptr [esp +   0]\n"
"    movups xmm1, xmmword ptr [esp +  16]\n"
"    movups xmm2, xmmword ptr [esp +  32]\n"
"    movups xmm3, xmmword ptr [esp +  48]\n"
"    movups xmm4, xmmword ptr [esp +  64]\n"
"    movups xmm5, xmmword ptr [esp +  80]\n"
"    movups xmm6, xmmword ptr [esp +  96]\n"
"    movups xmm7, xmmword ptr [esp + 112]\n"
"    add  esp, 128\n"
"    ret\n"
".L_gchk_m7:\n"
"    cmp  eax, 31\n"
"    jne  .L_gchk_pass\n"
"    sub  esp, 128\n"
"    movups xmmword ptr [esp +   0], xmm0\n"
"    movups xmmword ptr [esp +  16], xmm1\n"
"    movups xmmword ptr [esp +  32], xmm2\n"
"    movups xmmword ptr [esp +  48], xmm3\n"
"    movups xmmword ptr [esp +  64], xmm4\n"
"    movups xmmword ptr [esp +  80], xmm5\n"
"    movups xmmword ptr [esp +  96], xmm6\n"
"    movups xmmword ptr [esp + 112], xmm7\n"
"    call _port_s07_fireboat_arrived_c\n"
"    movups xmm0, xmmword ptr [esp +   0]\n"
"    movups xmm1, xmmword ptr [esp +  16]\n"
"    movups xmm2, xmmword ptr [esp +  32]\n"
"    movups xmm3, xmmword ptr [esp +  48]\n"
"    movups xmm4, xmmword ptr [esp +  64]\n"
"    movups xmm5, xmmword ptr [esp +  80]\n"
"    movups xmm6, xmmword ptr [esp +  96]\n"
"    movups xmm7, xmmword ptr [esp + 112]\n"
"    add  esp, 128\n"
"    ret\n"
".L_gchk_pass:\n"
"    jmp  dword ptr [_g_tramp_gim_chk]\n"

/* Detour @ 0x539290: RG_HudTarget_FindNearestGimmickGate_R167(eax=player_idx, 4 ptrs) retn */
".globl _port_detour_hud_gate\n"
"_port_detour_hud_gate:\n"
"    mov  edx, dword ptr [_g_sm5_scen_va_scen_mgr_ptr]\n"
"    mov  edx, dword ptr [edx]\n"
"    test edx, edx\n"
"    jz   .L_hgate_pass\n"
"    cmp  dword ptr [edx+16], 23\n"
"    jb   .L_hgate_pass\n"
"    push dword ptr [esp+16]\n"   /* p_hp_max */
"    push dword ptr [esp+16]\n"   /* p_hp_cur */
"    push dword ptr [esp+16]\n"   /* p_fac */
"    push dword ptr [esp+16]\n"   /* p_area */
"    push eax\n"                 /* player_idx */
"    push dword ptr [edx+16]\n"   /* map_id */
"    call _port_hud_gate_ext_c\n"
"    add  esp, 24\n"
"    ret\n"
".L_hgate_pass:\n"
"    jmp  dword ptr [_g_tramp_hud_gate]\n"

/* M-T23a: Detour @ 0x00433360 (RG_StageCond_AssignVictoryDefeatSlots_R159, edi=p_menu_list, retn) */
".globl _port_detour_assign_win_lose_slots\n"
"_port_detour_assign_win_lose_slots:\n"
"    push edi\n"
"    call _port_assign_win_lose_slots_c\n"
"    add  esp, 4\n"
"    ret\n"

/* M-T23b: Jump patch @ 0x00431DF5 (9B: cmp eax, 5; jnz 0x431EFE) in
 * RG_StageCond_UpdateVictoryDefeatMarks_R159 (0 cycles overhead on win_type 0/1!).
 * Live regs: eax=win_type, ebx=p_menu_list, ecx=ebp=p_stage_ctx, esi=0. */
".globl _port_fix_win_marks_stub\n"
"_port_fix_win_marks_stub:\n"
"    cmp  eax, 5\n"
"    jne  .L_wm_chk6\n"
"    jmp  dword ptr [_g_sm5_scen_va_wm_case5]\n"
".L_wm_chk6:\n"
"    cmp  eax, 6\n"
"    jne  .L_wm_chk7\n"
"    jmp  dword ptr [_g_sm5_scen_va_wm_case0]\n"
".L_wm_chk7:\n"
"    cmp  eax, 7\n"
"    jne  .L_wm_done\n"
"    push ebx\n"
"    push ebp\n"
"    call _port_mark_win_type7_c\n"
"    add  esp, 8\n"
"    mov  ecx, ebp\n"
".L_wm_done:\n"
"    jmp  dword ptr [_g_sm5_scen_va_wm_done]\n"

/* M-T23c: Inline call @ 0x0053C9B9 (9B: mov ecx,[ecx+10h]; imul ecx,0F8h) in
 * cond 290 (0x0053C9A0). Guards chief>=80 against OOB read into stage_time_rows[0]! */
".globl _port_fix_cond290_chief_stub\n"
"_port_fix_cond290_chief_stub:\n"
"    mov  ecx, dword ptr [ecx + 0x10]\n"
"    cmp  ecx, 80\n"
"    jae  .L_cond290_oob\n"
"    imul ecx, ecx, 0xF8\n"
"    ret\n"
".L_cond290_oob:\n"
"    lock inc dword ptr [_g_sm5_scen_cond290_oob]\n"
"    mov  dword ptr [edi], 0\n"
"    mov  eax, edi\n"
"    add  esp, 4\n"
"    pop  esi\n"
"    ret\n"

/* 6d2. Minimap (0.0f, 0.0f) sentinel dot filter @ TW 0x00560DED / EN 0x005602DD
 *      (9B: cmp dword ptr [edi], 50h; jae +1BDh).
 * Liveness verified on TW & EN PE:
 *   Live GPRs: eax (idx), ebx (unit mgr), edx (minimap), edi (unit+0x44).
 *   Dead GPR:  ecx (clobbered on resume @ +0x1D mov ecx,[edi]; unused on skip).
 *   XMM:       0 XMM touched (pure integer IEEE-754 zero test; 0 stack/XMM cost). */
".globl _port_minimap_zero_pos_filter_stub\n"
"_port_minimap_zero_pos_filter_stub:\n"
"    cmp  dword ptr [edi], 0x50\n"
"    jae  .L_mm_zero_skip\n"
"    mov  ecx, dword ptr [edi - 0x44]\n"
"    or   ecx, dword ptr [edi - 0x3C]\n"
"    and  ecx, 0x7FFFFFFF\n"
"    jz   .L_mm_zero_skip\n"
"    jmp  dword ptr [_g_sm5_scen_va_mm_zero_resume]\n"
".L_mm_zero_skip:\n"
"    jmp  dword ptr [_g_sm5_scen_va_mm_zero_skip]\n"
);


/* ============================================================================
 * Public Helpers & Installer
 * ============================================================================ */

int content_scenario_get_map_id(int scen_id) {
    if (scen_id < 0 || (uint32_t)scen_id >= SCEN_COUNT_EXT) return 0;
    return (int)g_scen_to_map_64[scen_id];
}

int content_scenario_get_bgroup_id(int scen_id) {
    if (scen_id < 0 || (uint32_t)scen_id >= SCEN_COUNT_EXT) return 0;
    return (int)g_scen_to_bgroup_64[scen_id];
}

static char g_bgm_ext_resolved_path[MAX_PATH] = { 0 };

static void resolve_bgm_ext_path(void)
{
    g_bgm_ext_resolved_path[0] = '\0';
    if (!g_cfg_bgm_ext_file[0]) return;
    if (!vfs_portpak_resolve_asset_path(g_cfg_bgm_ext_file,
                                        g_bgm_ext_resolved_path,
                                        sizeof(g_bgm_ext_resolved_path))) {
        g_bgm_ext_resolved_path[0] = '\0';
    }
}

static int install_bgm_ext_patches(void) {
    if (!g_bgm_ext_resolved_path[0]) {
        SM5_LOGI("scen", "scen: BGMLink_ext path empty -> using stock BGMLink.g1l");
        return 1;
    }

    HANDLE hf = CreateFileA(g_bgm_ext_resolved_path, GENERIC_READ, FILE_SHARE_READ,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        SM5_LOGI("scen", "scen: BGMLink_ext not found (%s) -> using stock BGMLink.g1l",
                  g_bgm_ext_resolved_path);
        return 1;
    }

    uint8_t hdr[24];
    DWORD got = 0;
    int ok_read = ReadFile(hf, hdr, sizeof(hdr), &got, NULL) && got == sizeof(hdr);
    CloseHandle(hf);
    if (!ok_read || memcmp(hdr, "_L1G", 4) != 0) {
        SM5_LOGE("scen", "invalid _L1G header in %s -> keeping stock BGMLink.g1l",
                  g_bgm_ext_resolved_path);
        return 1;
    }

    uint32_t hdr_sz = 0, track_cnt = 0;
    memcpy(&hdr_sz,    hdr + 12, 4);
    memcpy(&track_cnt, hdr + 20, 4);
    if (track_cnt < 40u || track_cnt > 127u || hdr_sz != 24u + track_cnt * 4u) {
        SM5_LOGE("scen", "unsupported BGMLink_ext hdr_sz=%u tracks=%u",
                  (unsigned)hdr_sz, (unsigned)track_cnt);
        return 1;
    }

    lstrcpynA(g_bgm_ext_path_buf, g_bgm_ext_resolved_path, MAX_PATH);
    uint32_t path_va = (uint32_t)(uintptr_t)g_bgm_ext_path_buf;

    static const uint8_t e_push_path[5] = { 0x68, 0x4C,0x23,0x72,0x00 };
    static const uint8_t e_push_b8[5]   = { 0x68, 0xB8,0x00,0x00,0x00 };
    static const uint8_t e_mov_b8[7]    = { 0xC7,0x47,0x08, 0xB8,0x00,0x00,0x00 };
    static const uint8_t e_cmp_27[3]    = { 0x83,0xFE,0x27 };
    static const uint8_t e_cmp_28[3]    = { 0x83,0xF8,0x28 };
    /* Pending BGM sentinel (StageCtx+0x6BBA8 / menu_list+0x3B4): stock 0x28 (40) -> track_cnt!
     * Fixes Bug 5: tracks 40/41/42 were treated as empty sentinel and silently dropped! */
    static const uint8_t e_pend_init[10]  = { 0xC7,0x86,0xB4,0x03,0x00,0x00, 0x28,0x00,0x00,0x00 };
    static const uint8_t e_pend_cmp[3]    = { 0x83,0xFB,0x28 };
    static const uint8_t e_pend_reset[10] = { 0xC7,0x85,0xB4,0x03,0x00,0x00, 0x28,0x00,0x00,0x00 };

    if (!patch_imm32(g_va.scenario.va_bgm_ext_sites[0], e_push_path,  5, 1, path_va) ||
        !patch_imm32(g_va.scenario.va_bgm_ext_sites[1], e_push_b8,    5, 1, hdr_sz)  ||
        !patch_imm32(g_va.scenario.va_bgm_ext_sites[2], e_push_b8,    5, 1, hdr_sz)  ||
        !patch_imm32(g_va.scenario.va_bgm_ext_sites[3], e_mov_b8,     7, 3, hdr_sz)  ||
        !patch_imm32(g_va.scenario.va_bgm_ext_sites[4], e_push_path,  5, 1, path_va) ||
        !patch_u8   (g_va.scenario.va_bgm_ext_sites[5], e_cmp_27,     3, 2, (uint8_t)(track_cnt - 1u)) ||
        !patch_u8   (g_va.scenario.va_bgm_ext_sites[6], e_cmp_28,     3, 2, (uint8_t)track_cnt) ||
        !patch_imm32(g_va.scenario.va_bgm_ext_sites[7], e_pend_init, 10, 6, track_cnt) ||
        !patch_u8   (g_va.scenario.va_bgm_ext_sites[8], e_pend_cmp,   3, 2, (uint8_t)track_cnt) ||
        !patch_imm32(g_va.scenario.va_bgm_ext_sites[9], e_pend_reset,10, 6, track_cnt)) {
        return 0;
    }

    g_stat_bgm_ext_tracks = track_cnt;
    SM5_LOGI("scen", "scen: M-H18 BGMLink_ext ACTIVE (%s | tracks=%u | hdr=%uB)",
              g_bgm_ext_path_buf, (unsigned)track_cnt, (unsigned)hdr_sz);
    return 1;
}

void content_scenario_install(void) {
    if (!g_cfg_enable_scenario_ext) {
        SM5_LOGI("scen", "disabled by config (EnableScenarioExt=0)");
        return;
    }

    /* Populate ASM-accessible VA caches from active profile */
    {
        const sm5_exe_profile_t *prof = cnt_exe_profile();
        g_sm5_scen_stock_mov_cnt = (prof && prof->stock_movie_count) ? prof->stock_movie_count : 192u;
    }
    g_sm5_scen_va_mt9_ret      = g_va.scenario.va_mt9_bgroup_ret;
    g_sm5_scen_va_act_get_slot = g_va.scenario.fn_act_get_slot;
    g_sm5_scen_va_base_burn    = g_va.scenario.fn_base_set_burn;
    g_sm5_scen_va_scen_mgr_ptr = g_va.scenario.dat_scen_mgr_ptr;
    g_sm5_scen_va_wm_case5     = g_va.scenario.va_win_marks_case5;
    g_sm5_scen_va_wm_case0     = g_va.scenario.va_win_marks_case0;
    g_sm5_scen_va_wm_done      = g_va.scenario.va_win_marks_done;

    /* Register cross-module resolvers */
    content_map_set_scen_map_resolver(content_scenario_get_map_id);
    content_ui_save_set_bgroup_resolver(content_scenario_get_bgroup_id);

    resolve_bgm_ext_path();


    if (!g_va.scenario.dat_scen_bgroup_50 || !g_va.scenario.dat_scen_map_50 ||
        !g_va.scenario.dat_scen_star_50 || !g_va.scenario.dat_scen_sold_50 ||
        !g_va.scenario.dat_scen_fac3_50 || !g_va.scenario.dat_faction_names_17 ||
        !g_va.scenario.dat_stage_names_24 || !g_va.scenario.dat_gate_names_23 ||
        !g_va.scenario.va_mh2_scen_add200) {
        SM5_LOGW("scen", "skipping Special scenario engine (incomplete EXE profile VAs)");
        return;
    }

    /* 1. Copy stock 0..49 scenario tables from PE .rdata & initialize extended entries */
    memcpy(g_scen_to_bgroup_64,  (const void *)g_va.scenario.dat_scen_bgroup_50, 50);
    memcpy(g_scen_btl_slot_64,   (const void *)g_va.scenario.dat_scen_bgroup_50, 50);
    memcpy(g_scen_to_map_64,     (const void *)g_va.scenario.dat_scen_map_50, 50);
    memcpy(g_scen_star_64,       (const void *)g_va.scenario.dat_scen_star_50, 50);
    memcpy(g_scen_soldier_var_64,(const void *)g_va.scenario.dat_scen_sold_50, 50);

    /* Copy stock ScenarioFactionTriples[0..49] and normalize empty sentinel 17 -> 20 */
    const uint8_t *stock_fac3 = (const uint8_t *)g_va.scenario.dat_scen_fac3_50;
    for (uint32_t s = 0; s < 50u; s++) {
        for (uint32_t k = 0; k < 3u; k++) {
            uint8_t v = stock_fac3[s * 3u + k];
            g_scen_factions_64[s][k] = (v == 17u) ? 20u : v;
        }
    }
    for (uint32_t s = 0; s < 13u; s++) {
        memcpy(g_scen_factions_64[50u + s], k_ps2_scen_factions_50_62[s], 3);
    }
    g_scen_factions_64[63][0] = 20u;
    g_scen_factions_64[63][1] = 20u;
    g_scen_factions_64[63][2] = 20u;

    /* Copy stock FactionNameTable[0..16] + append localized 17..19 */
    memcpy(g_faction_names_20, (const void *)g_va.scenario.dat_faction_names_17, 17 * sizeof(const char *));
    for (uint32_t i = 0u; i < CONTENT_I18N_FACTION_EXT_COUNT; ++i) {
        g_faction_names_20[17u + i] = content_i18n_faction_ext(i);
    }

    /* Copy stock StageNameTable[0..23] + append localized 24..28 (+ empty 29..35) */
    memcpy(g_stage_names_36, (const void *)g_va.scenario.dat_stage_names_24, 24 * sizeof(const char *));
    for (uint32_t i = 0u; i < CONTENT_I18N_STAGE_EXT_COUNT; ++i) {
        g_stage_names_36[24u + i] = content_i18n_stage_ext(i);
    }
    for (uint32_t i = 29u; i < STAGE_NAME_EXT; i++) g_stage_names_36[i] = k_empty_str;

    /* Copy stock RVG_StageDrawbridgeGateNames_R162[0..22][2] + localized map 25 gate */
    memcpy(g_gate_names_35, (const void *)g_va.scenario.dat_gate_names_23, 23 * 2 * sizeof(const char *));
    for (uint32_t m = 23u; m < PORT_MAP_COUNT_EXT; m++) {
        g_gate_names_35[m][0] = k_empty_str;
        g_gate_names_35[m][1] = k_empty_str;
    }
    g_gate_names_35[25][0] = content_i18n_gate25_name();

    /* Extended stage records (scen >= 45) are initialized & loaded from disk by port_ui_save_install_hooks(). */

    /* 2. M-H2 (scenario): add eax, stock_base (TW: 0xC8=200, EN: 0xC9=201) -> scen>=50 maps to 2260+(scen-50) */
    {
        uint32_t scen_base = sm5_exe_remap_tw_entry_id(200u);
        uint8_t e_sc200[5] = { 0x05, 0, 0, 0, 0 };
        memcpy(e_sc200 + 1, &scen_base, 4u);
        if (!cnt_verify_bytes(g_va.scenario.va_mh2_scen_add200, e_sc200, 5) ||
            !scen_install_inline_call(g_va.scenario.va_mh2_scen_add200, 5, (void *)stub_mh2_scenario)) {
            SM5_LOGE("scen", "M-H2 scenario hook failed @ 0x%08X", (unsigned)g_va.scenario.va_mh2_scen_add200);
            return;
        }
    }

    /* 3. M-T8: Event Condition (0x53CED0), Action (0x540070) & orig_row132 tracker */
    {
        static const uint8_t e_cond[6]   = { 0x55,0x8B,0xEC, 0x83,0xE4,0xF8 };
        static const uint8_t e_act[6]    = { 0x51,0x53, 0x8B,0x5C,0x24,0x0C };

        if (!cnt_verify_bytes(g_va.scenario.fn_eval_cond, e_cond, 6) ||
            !scen_install_detour(g_va.scenario.fn_eval_cond, 6, (void *)port_detour_eval_cond, &g_tramp_eval_cond)) {
            SM5_LOGE("scen", "M-T8 cond detour failed @ 0x%08X", (unsigned)g_va.scenario.fn_eval_cond);
            return;
        }
        if (!cnt_verify_bytes(g_va.scenario.fn_exec_act, e_act, 6) ||
            !scen_install_detour(g_va.scenario.fn_exec_act, 6, (void *)port_detour_exec_act, &g_tramp_exec_act)) {
            SM5_LOGE("scen", "M-T8 act detour failed @ 0x%08X", (unsigned)g_va.scenario.fn_exec_act);
            return;
        }
        if (!cnt_verify_rel_call(g_va.scenario.va_call_layout_rows) ||
            !scen_patch_rel_call(g_va.scenario.va_call_layout_rows, (void *)port_layout_rows_wrapper, &g_orig_layout_rows)) {
            SM5_LOGE("scen", "M-T8 LayoutRows hook failed @ 0x%08X", (unsigned)g_va.scenario.va_call_layout_rows);
            return;
        }
        if (!cnt_verify_rel_call(g_va.scenario.va_call_find_slot) ||
            !scen_patch_rel_call(g_va.scenario.va_call_find_slot, (void *)port_find_slot_wrapper, &g_orig_find_slot)) {
            SM5_LOGE("scen", "M-T8 FindSlot hook failed @ 0x%08X", (unsigned)g_va.scenario.va_call_find_slot);
            return;
        }
    }

    /* 4. M-T9: Relocate all 5 scenario control tables (20 disp32 patches + 0x572CB7 loop) */
    {
        uint32_t bg_va   = (uint32_t)(uintptr_t)g_scen_to_bgroup_64;
        uint32_t map_va  = (uint32_t)(uintptr_t)g_scen_to_map_64;
        uint32_t fac0_va = (uint32_t)(uintptr_t)&g_scen_factions_64[0][0];
        uint32_t fac1_va = fac0_va + 1u;
        uint32_t fac2_va = fac0_va + 2u;
        uint32_t star_va = (uint32_t)(uintptr_t)g_scen_star_64;
        uint32_t sold_va = (uint32_t)(uintptr_t)g_scen_soldier_var_64;

        /* 0x719048 ScenarioToBattleGroup (7 disp32 + 0x572CB7 loop) */
        static const uint8_t e_bg_ecx[]  = { 0x0F,0xB6,0x81, 0x48,0x90,0x71,0x00 };
        static const uint8_t e_bg_eax[]  = { 0x0F,0xB6,0x80, 0x48,0x90,0x71,0x00 };
        static const uint8_t e_bg_edx[]  = { 0x0F,0xB6,0x91, 0x48,0x90,0x71,0x00 };
        static const uint8_t e_bg_edi[]  = { 0x0F,0xB6,0xAF, 0x48,0x90,0x71,0x00 };
        static const uint8_t e_bg_gm[7] = { 0x0F,0xB6,0xA9, 0x00,0x00,0x00,0x00 };
        static const uint8_t m_bg_gm[7] = { 0xFF,0xFF,0xFF, 0x00,0x00,0x00,0x00 };

        if (!patch_imm32(g_va.scenario.va_bgroup_refs[0], e_bg_ecx, 7, 3, bg_va) ||
            !patch_imm32(g_va.scenario.va_bgroup_refs[1], e_bg_eax, 7, 3, bg_va) ||
            !patch_imm32(g_va.scenario.va_bgroup_refs[2], e_bg_edx, 7, 3, bg_va) ||
            !patch_imm32(g_va.scenario.va_bgroup_refs[3], e_bg_edx, 7, 3, bg_va) ||
            !patch_imm32(g_va.scenario.va_bgroup_refs[4], e_bg_edi, 7, 3, bg_va) ||
            !patch_imm32(g_va.scenario.va_bgroup_refs[5], e_bg_eax, 7, 3, bg_va) ||
            !patch_imm32(g_va.scenario.va_bgroup_refs[6], e_bg_edx, 7, 3, bg_va) ||
            !patch_jmp_rel32_masked(g_va.scenario.va_mt9_bgroup_loop, e_bg_gm, m_bg_gm, 7, (void *)stub_mt9_gamemodemgr_bgroup))
            return;

        /* 0x71907C ScenarioToMapId (5 disp32) */
        static const uint8_t e_m_ecx[] = { 0x0F,0xB6,0x88, 0x7C,0x90,0x71,0x00 };
        static const uint8_t e_m_edx[] = { 0x0F,0xB6,0x91, 0x7C,0x90,0x71,0x00 };
        static const uint8_t e_m_eax[] = { 0x0F,0xB6,0x80, 0x7C,0x90,0x71,0x00 };
        if (!patch_imm32(g_va.scenario.va_map_refs[0], e_m_ecx, 7, 3, map_va) ||
            !patch_imm32(g_va.scenario.va_map_refs[1], e_m_edx, 7, 3, map_va) ||
            !patch_imm32(g_va.scenario.va_map_refs[2], e_m_eax, 7, 3, map_va) ||
            !patch_imm32(g_va.scenario.va_map_refs[3], e_m_eax, 7, 3, map_va) ||
            !patch_imm32(g_va.scenario.va_map_refs[4], e_m_ecx, 7, 3, map_va))
            return;

        /* 0x7190B0/B1/B2 ScenarioFactionTriples (5 disp32) */
        static const uint8_t e_f0_c[] = { 0x0F,0xB6,0x84,0x49, 0xB0,0x90,0x71,0x00 };
        static const uint8_t e_f0_a[] = { 0x0F,0xB6,0x8C,0x40, 0xB0,0x90,0x71,0x00 };
        static const uint8_t e_f1_a[] = { 0x0F,0xB6,0x94,0x40, 0xB1,0x90,0x71,0x00 };
        static const uint8_t e_f2_a[] = { 0x0F,0xB6,0x84,0x40, 0xB2,0x90,0x71,0x00 };
        static const uint8_t e_f0_d[] = { 0x0F,0xB6,0x84,0x40, 0xB0,0x90,0x71,0x00 };
        if (!patch_imm32(g_va.scenario.va_fac3_refs[0], e_f0_c, 8, 4, fac0_va) ||
            !patch_imm32(g_va.scenario.va_fac3_refs[1], e_f0_a, 8, 4, fac0_va) ||
            !patch_imm32(g_va.scenario.va_fac3_refs[2], e_f1_a, 8, 4, fac1_va) ||
            !patch_imm32(g_va.scenario.va_fac3_refs[3], e_f2_a, 8, 4, fac2_va) ||
            !patch_imm32(g_va.scenario.va_fac3_refs[4], e_f0_d, 8, 4, fac0_va))
            return;

        /* 0x719148 ScenarioStarRank (2 disp32) & 0x71917C SoldierVariant (1 disp32) */
        static const uint8_t e_st_d[] = { 0x0F,0xB6,0x92, 0x48,0x91,0x71,0x00 };
        static const uint8_t e_st_a[] = { 0x0F,0xB6,0x88, 0x48,0x91,0x71,0x00 };
        static const uint8_t e_sv[]   = { 0x80,0xB8, 0x7C,0x91,0x71,0x00, 0x00 };
        if (!patch_imm32(g_va.scenario.va_star_sold_refs[0], e_st_d, 7, 3, star_va) ||
            !patch_imm32(g_va.scenario.va_star_sold_refs[1], e_st_a, 7, 3, star_va) ||
            !patch_imm32(g_va.scenario.va_star_sold_refs[2], e_sv,   7, 2, sold_va))
            return;
    }

    /* 5. M-T10: FactionNameTable (10 refs), StageNameTable (1 ref + bound), & 13 Faction bounds */
    {
        uint32_t fn_va = (uint32_t)(uintptr_t)g_faction_names_20;
        uint32_t sn_va = (uint32_t)(uintptr_t)g_stage_names_36;

        static const uint8_t e_fn_ecx_a[] = { 0x8B,0x0C,0x85, 0xF8,0x09,0x75,0x00 };
        static const uint8_t e_fn_eax_d[] = { 0x8B,0x04,0x95, 0xF8,0x09,0x75,0x00 };
        static const uint8_t e_fn_eax_s[] = { 0x8B,0x04,0xB5, 0xF8,0x09,0x75,0x00 };
        static const uint8_t e_fn_edi_a[] = { 0x8B,0x3C,0x85, 0xF8,0x09,0x75,0x00 };
        static const uint8_t e_fn_eax_a[] = { 0x8B,0x04,0x85, 0xF8,0x09,0x75,0x00 };
        static const uint8_t e_fn_eax_c[] = { 0x8B,0x04,0x8D, 0xF8,0x09,0x75,0x00 };

        if (!patch_imm32(g_va.scenario.va_fac_name_refs[0], e_fn_ecx_a, 7, 3, fn_va) ||
            !patch_imm32(g_va.scenario.va_fac_name_refs[1], e_fn_eax_d, 7, 3, fn_va) ||
            !patch_imm32(g_va.scenario.va_fac_name_refs[2], e_fn_eax_s, 7, 3, fn_va) ||
            !patch_imm32(g_va.scenario.va_fac_name_refs[3], e_fn_edi_a, 7, 3, fn_va) ||
            !patch_imm32(g_va.scenario.va_fac_name_refs[4], e_fn_eax_a, 7, 3, fn_va) ||
            !patch_imm32(g_va.scenario.va_fac_name_refs[5], e_fn_eax_a, 7, 3, fn_va) ||
            !patch_imm32(g_va.scenario.va_fac_name_refs[6], e_fn_eax_c, 7, 3, fn_va) ||
            !patch_imm32(g_va.scenario.va_fac_name_refs[7], e_fn_eax_a, 7, 3, fn_va) ||
            !patch_imm32(g_va.scenario.va_fac_name_refs[8], e_fn_eax_a, 7, 3, fn_va) ||
            !patch_imm32(g_va.scenario.va_fac_name_refs[9], e_fn_eax_a, 7, 3, fn_va))
            return;

        /* StageNameTable 24 -> 36 (TW: cmp edx,18h / mov edi,[edx*4+tbl]; EN: cmp eax,18h / mov eax,[eax*4+tbl]) */
        static const uint8_t e_sn_cmp[3] = { 0x83,0x00,0x18 };
        static const uint8_t m_sn_cmp[3] = { 0xFF,0x00,0xFF };
        static const uint8_t e_sn_ref[7] = { 0x8B,0x00,0x00, 0x00,0x00,0x00,0x00 };
        static const uint8_t m_sn_ref[7] = { 0xFF,0x00,0x00, 0x00,0x00,0x00,0x00 };
        uint8_t sn_ext = (uint8_t)STAGE_NAME_EXT;
        if (!cnt_verify_masked(g_va.scenario.va_stage_name_sites[0], e_sn_cmp, m_sn_cmp, 3) ||
            !scen_write_bytes(g_va.scenario.va_stage_name_sites[0] + 2u, &sn_ext, 1u) ||
            !cnt_verify_masked(g_va.scenario.va_stage_name_sites[1], e_sn_ref, m_sn_ref, 7) ||
            !scen_write_bytes(g_va.scenario.va_stage_name_sites[1] + 3u, &sn_va, 4u))
            return;

        /* Faction bounds: 0x429BA0 (16->19) & 11 sites (17->20) */
        static const uint8_t e_cmp10[]  = { 0x83,0xF8,0x10 };
        static const uint8_t e_mov10[]  = { 0xB8, 0x10,0x00,0x00,0x00 };
        static const uint8_t e_lea11[]  = { 0x8D,0x59,0x11 };
        static const uint8_t e_ca11[]   = { 0x83,0xF8,0x11 };
        static const uint8_t e_cd11[]   = { 0x83,0xFA,0x11 };
        static const uint8_t e_cs11[]   = { 0x83,0xFE,0x11 };
        static const uint8_t e_cc11[]   = { 0x83,0xF9,0x11 };

        if (!patch_u8   (g_va.scenario.va_fac_bounds[0], e_cmp10, 3, 2, 19u) ||
            !patch_imm32(g_va.scenario.va_fac_bounds[1], e_mov10, 5, 1, 19u) ||
            !patch_u8   (g_va.scenario.va_fac_bounds[2], e_lea11, 3, 2, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_bounds[3], e_ca11,  3, 2, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_bounds[4], e_cd11,  3, 2, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_bounds[5], e_cs11,  3, 2, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_bounds[6], e_ca11,  3, 2, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_bounds[7], e_ca11,  3, 2, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_bounds[8], e_ca11,  3, 2, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_bounds[9], e_cc11,  3, 2, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_bounds[10], e_ca11,  3, 2, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_bounds[11], e_ca11,  3, 2, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_bounds[12], e_ca11,  3, 2, 20u))
            return;

        /* Exhaustive StageCtx->a_factions[i].n_faction_id empty sentinel 0x11(17) -> 0x14(20)
         * (25 sites across reset/pause-header/morale-bar/unit-assign/loading/AI/fire/scores).
         * Fixes pause screen "VS 曹丕軍" on 2-faction stages and enables factions 17/18/19 globally! */
        static const uint8_t e_freset[7]  = { 0xC7,0x46,0x08, 0x11,0x00,0x00,0x00 }; /* 0x42D79E */
        static const uint8_t e_mov_a11[5] = { 0xB8,           0x11,0x00,0x00,0x00 }; /* 0x5EEEE4 */
        static const uint8_t e_lea_edi[3] = { 0x8D,0x78,      0xF2 };                /* 0x5EEEFC: lea edi,[eax-0Eh] (17-14=3 -> 20-17=3!) */
        static const uint8_t e_mov_b11[5] = { 0xBB,           0x11,0x00,0x00,0x00 }; /* 0x428210 */
        static const uint8_t e_c_af0[4]   = { 0x83,0x78,0xF0, 0x11 };                /* 0x427ED0 */
        static const uint8_t e_c_sec[4]   = { 0x83,0x7E,0xEC, 0x11 };                /* 0x4282C2 */
        static const uint8_t e_c_d54[7]   = { 0x83,0xBA,0x54,0xFF,0xFF,0xFF, 0x11 }; /* 0x429B43 */
        static const uint8_t e_c_ia14[5]  = { 0x83,0x7C,0x07,0x14, 0x11 };           /* 0x42BA25 */
        static const uint8_t e_c_afc[4]   = { 0x83,0x78,0xFC, 0x11 };                /* 0x43961C */
        static const uint8_t e_c_cd14[5]  = { 0x83,0x7C,0x11,0x14, 0x11 };           /* 0x473082 */
        static const uint8_t e_c_di08[4]  = { 0x83,0x7F,0x08, 0x11 };                /* 0x527FDE / 0x529FA1 */
        static const uint8_t e_c_sb0[4]   = { 0x83,0x7E,0xB0, 0x11 };                /* 0x52A246 / 0x52B8C0 */
        static const uint8_t e_c_cb0[4]   = { 0x83,0x79,0xB0, 0x11 };                /* 0x52BB94 */
        static const uint8_t e_c_bfc[4]   = { 0x83,0x7B,0xFC, 0x11 };                /* 0x5314E0 */
        static const uint8_t e_c_si08[4]  = { 0x83,0x7E,0x08, 0x11 };                /* 0x531967 */
        static const uint8_t e_c_pb0[4]   = { 0x83,0x7D,0xB0, 0x11 };                /* 0x5372A3 */
        static const uint8_t e_c_di0[3]   = { 0x83,0x3F,      0x11 };                /* 0x538652 / 0x539725 */
        static const uint8_t e_c_ax0[3]   = { 0x83,0x38,      0x11 };                /* 0x53A2B7 */
        static const uint8_t e_c_a14[4]   = { 0x83,0x78,0x14, 0x11 };                /* 0x54EF5E */
        static const uint8_t e_c_af00[7]  = { 0x83,0xB8,0xF0,0x00,0x00,0x00, 0x11 }; /* 0x54EF86 */
        static const uint8_t e_c_a1cc[7]  = { 0x83,0xB8,0xCC,0x01,0x00,0x00, 0x11 }; /* 0x54EFAE */
        static const uint8_t e_c_c54[7]   = { 0x83,0xB9,0x54,0xFF,0xFF,0xFF, 0x11 }; /* 0x5FAE65 */

        if (!patch_imm32(g_va.scenario.va_fac_sentinels[0], e_freset,  7, 3, 20u) ||
            !patch_imm32(g_va.scenario.va_fac_sentinels[1], e_mov_a11, 5, 1, 20u) ||
            (g_va.scenario.va_fac_sentinels[2] != 0u &&
             !patch_u8  (g_va.scenario.va_fac_sentinels[2], e_lea_edi, 3, 2, 0xEFu)) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[3], e_c_af0,   4, 3, 20u) ||
            !patch_imm32(g_va.scenario.va_fac_sentinels[4], e_mov_b11, 5, 1, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[5], e_c_sec,   4, 3, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[6], e_c_d54,   7, 6, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[7], e_c_ia14,  5, 4, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[8], e_c_afc,   4, 3, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[9], e_c_cd14,  5, 4, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[10], e_c_di08,  4, 3, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[11], e_c_di08,  4, 3, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[12], e_c_sb0,   4, 3, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[13], e_c_sb0,   4, 3, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[14], e_c_cb0,   4, 3, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[15], e_c_bfc,   4, 3, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[16], e_c_si08,  4, 3, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[17], e_c_pb0,   4, 3, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[18], e_c_di0,   3, 2, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[19], e_c_di0,   3, 2, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[20], e_c_ax0,   3, 2, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[21], e_c_a14,   4, 3, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[22], e_c_af00,  7, 6, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[23], e_c_a1cc,  7, 6, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[24], e_cd11,    3, 2, 20u) ||
            !patch_u8   (g_va.scenario.va_fac_sentinels[25], e_c_c54,   7, 6, 20u))
            return;
    }

    /* 6. M-H17: Voice index limits 0xFAF->0x1FFF (5 sites) & 0xFB0->0x2000 (4 sites) */
    {
        static const uint8_t e_v_esi[]   = { 0x81,0xFE, 0xAF,0x0F,0x00,0x00 };
        static const uint8_t e_v_eax[]   = { 0x3D,      0xAF,0x0F,0x00,0x00 };
        static const uint8_t e_v_ecx[]   = { 0x81,0xF9, 0xAF,0x0F,0x00,0x00 };
        static const uint8_t e_fb0_ecx[] = { 0x81,0xF9, 0xB0,0x0F,0x00,0x00 };
        static const uint8_t e_fb0_m1[10] = { 0xC7,0x86, 0x00,0x00,0x00,0x00, 0xB0,0x0F,0x00,0x00 };
        static const uint8_t m_fb0_m1[10] = { 0xFF,0xFF, 0x00,0x00,0x00,0x00, 0xFF,0xFF,0xFF,0xFF };
        static const uint8_t e_fb0_m2[10] = { 0xC7,0x86, 0x54,0x1A,0x00,0x00, 0xB0,0x0F,0x00,0x00 };
        uint32_t v2000 = 0x2000u;
        if (!patch_imm32(g_va.scenario.va_voice_limits[0], e_v_esi,    6, 2, 0x1FFFu) ||
            !patch_imm32(g_va.scenario.va_voice_limits[1], e_v_eax,    5, 1, 0x1FFFu) ||
            !patch_imm32(g_va.scenario.va_voice_limits[2], e_v_eax,    5, 1, 0x1FFFu) ||
            !patch_imm32(g_va.scenario.va_voice_limits[3], e_v_ecx,    6, 2, 0x1FFFu) ||
            !patch_imm32(g_va.scenario.va_voice_limits[4], e_v_eax,    5, 1, 0x1FFFu) ||
            !patch_imm32(g_va.scenario.va_voice_limits[5], e_fb0_ecx,  6, 2, 0x2000u) ||
            !patch_imm32(g_va.scenario.va_voice_limits[6], e_fb0_ecx,  6, 2, 0x2000u) ||
            !cnt_verify_masked(g_va.scenario.va_voice_limits[7], e_fb0_m1, m_fb0_m1, 10) ||
            !scen_write_bytes(g_va.scenario.va_voice_limits[7] + 6u, &v2000, 4u) ||
            !patch_imm32(g_va.scenario.va_voice_limits[8], e_fb0_m2,  10, 6, 0x2000u))
            return;
    }

    /* 6b. Populate 5 Special Western Liang officer names in RVG_pOfficerNameTable_R148[326..330] */
    if (VA_OFFICER_NAMES) {
        const char **off_tbl = (const char **)(uintptr_t)VA_OFFICER_NAMES;
        for (uint32_t i = 0u; i < CONTENT_I18N_OFFICER_EXT_COUNT; ++i) {
            off_tbl[326u + i] = content_i18n_officer_ext(i);
        }
        SM5_LOGI("scen", "populated 5 Special generic officer names [326..330] in 0x%08X", (unsigned)VA_OFFICER_NAMES);
    }

    /* 6c. S23/S25/S26/S27 Special Gimmick Dispatch/Check, Tick Guard, HudTarget Gate OOB Guard & 35-map Gate HUD Names */
    {
        static const uint8_t e_gdisp[7] = { 0x53,0x56,0x8B,0xF1,0x8B,0x4E,0x04 };
        static const uint8_t e_gchk[6]  = { 0x56,0x8B,0xF1,0x8B,0x4E,0x04 };
        static const uint8_t e_hgate[7] = { 0x83,0xEC,0x24,0x8B,0x4C,0x24,0x2C };
        static const uint8_t e_gn_cmp[3] = { 0x83,0xF8,0x17 };
        static const uint8_t e_gn_ref[7] = { 0x8B,0x04,0x8D, 0x78,0x18,0x75,0x00 };
        memset(&g_s23_gim, 0, sizeof(g_s23_gim));
        memset(&g_s25_gim, 0, sizeof(g_s25_gim));
        memset(&g_s26_gim, 0, sizeof(g_s26_gim));
        memset(&g_s27_gim, 0, sizeof(g_s27_gim));
        if (!cnt_verify_bytes(g_va.scenario.fn_gim_disp, e_gdisp, 7) ||
            !scen_install_detour(g_va.scenario.fn_gim_disp, 7, (void *)port_detour_gim_disp, &g_tramp_gim_disp) ||
            !cnt_verify_bytes(g_va.scenario.fn_gim_chk, e_gchk, 6) ||
            !scen_install_detour(g_va.scenario.fn_gim_chk, 6, (void *)port_detour_gim_chk, &g_tramp_gim_chk) ||
            !cnt_verify_rel_call(VA_CALL_GIM_TICK) ||
            !scen_patch_rel_call(VA_CALL_GIM_TICK, (void *)port_gim_tick_wrapper, &g_orig_gim_tick) ||
            !cnt_verify_bytes(g_va.scenario.fn_hud_gate, e_hgate, 7) ||
            !scen_install_detour(g_va.scenario.fn_hud_gate, 7, (void *)port_detour_hud_gate, &g_tramp_hud_gate) ||
            !patch_u8   (g_va.scenario.va_gate_name_cmp, e_gn_cmp, 3, 2, (uint8_t)PORT_MAP_COUNT_EXT) ||
            !patch_imm32(g_va.scenario.va_gate_name_ref, e_gn_ref, 7, 3, (uint32_t)(uintptr_t)g_gate_names_35)) {
            SM5_LOGE("scen", "Special gimmick/HudTarget detour failed");
            return;
        }
        SM5_LOGI("scen", "scen: S23/S25/S26/S27 gimmick & HudTarget hooks ACTIVE (gate names 35; S07 C270[31] fireboat arrival)");
    }

    /* 6c-2. Fix vanilla PC bug in RG_StageGimmick_RequestBaseFire_R230:
     *       mode==1 (extinguish) read GroupFire [edx+64h][eax*4] instead of BaseFire [edx+6Ch][eax*8],
     *       breaking Chibi 16sn EV[90] Base 8 fire extinguish! */
    {
        static const uint8_t e_bfire[7] = { 0x8B,0x4A,0x64, 0x83,0x3C,0x81,0x02 };
        static const uint8_t p_bfire[7] = { 0x8B,0x4A,0x6C, 0x83,0x3C,0xC1,0x02 };
        if (!cnt_verify_bytes(g_va.scenario.va_base_fire_fix, e_bfire, sizeof(e_bfire)) ||
            !scen_write_bytes(g_va.scenario.va_base_fire_fix, p_bfire, sizeof(p_bfire))) {
            SM5_LOGE("scen", "base-fire extinguish fix failed @ 0x%08X", (unsigned)g_va.scenario.va_base_fire_fix);
            return;
        }
        SM5_LOGI("scen", "scen: fixed vanilla PC BaseFire extinguish bug @ 0x%08X ([edx+64h][eax*4] -> [edx+6Ch][eax*8])",
                 (unsigned)g_va.scenario.va_base_fire_fix);
    }

    /* 6d. M-T20: act 720 Minimap Stealth Flag (commander+0x5C & 0x4000, PS2 0x33AA78 parity for 55sn Jingzhou)
     *     Dynamically computes jnz rel8 from original branch target for multi-EXE portability. */
    {
        static const uint8_t e_mm_720[26] = {
            0xF6,0x84,0x18, 0xFC,0x02,0x00,0x00, 0x07,
            0x75,0x00,
            0x66,0x8B,0x84,0x18, 0xFE,0x02,0x00,0x00,
            0x66,0xC1,0xE8,0x0D,
            0xA8,0x01,
            0x75,0x00
        };
        static const uint8_t m_mm_720[26] = {
            0xFF,0xFF,0xFF, 0xFF,0xFF,0xFF,0xFF, 0xFF,
            0xFF,0x00,
            0xFF,0xFF,0xFF,0xFF, 0xFF,0xFF,0xFF,0xFF,
            0xFF,0xFF,0xFF,0xFF,
            0xFF,0xFF,
            0xFF,0x00
        };
        if (!cnt_verify_masked(g_va.scenario.va_minimap_act720, e_mm_720, m_mm_720, sizeof(e_mm_720))) {
            SM5_LOGE("scen", "M-T20 minimap act 720 byte mismatch @ 0x%08X", (unsigned)g_va.scenario.va_minimap_act720);
            return;
        }
        {
            uintptr_t mva = g_va.scenario.va_minimap_act720;
            const uint8_t *orig = (const uint8_t *)mva;
            intptr_t tgt1 = (intptr_t)(mva + 10u) + (intptr_t)(int8_t)orig[9];
            intptr_t tgt2 = (intptr_t)(mva + 26u) + (intptr_t)(int8_t)orig[25];
            intptr_t new_rel = tgt1 - (intptr_t)(mva + 13u);
            if (tgt1 != tgt2 || new_rel < -128 || new_rel > 127) {
                SM5_LOGE("scen", "M-T20 minimap act 720 jnz rel8 out of range @ 0x%08X", (unsigned)mva);
                return;
            }
            uint8_t p_mm_720[26] = {
                0xF7,0x84,0x18, 0xFC,0x02,0x00,0x00, 0x07,0x40,0x00,0x20, /* test dword ptr [eax+ebx+2FCh], 20004007h */
                0x75, (uint8_t)(int8_t)new_rel,                            /* jnz short tgt1 */
                0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90,0x90
            };
            if (!scen_write_bytes(mva, p_mm_720, sizeof(p_mm_720))) {
                SM5_LOGE("scen", "M-T20 minimap act 720 write failed @ 0x%08X", (unsigned)mva);
                return;
            }
        }
        SM5_LOGI("scen", "scen: M-T20 minimap act 720 stealth flag 0x4000 ACTIVE @ 0x%08X",
                 (unsigned)g_va.scenario.va_minimap_act720);
    }

    /* 6d2. Minimap (0.0f, 0.0f) sentinel dot filter (TW: 0x00560DED, EN: 0x005602DD).
     *      9B: 83 3F 50 (cmp dword ptr [edi], 0x50) + 0F 83 rel32 (jae skip).
     *      Resolves skip target dynamically from orig[5..8] for multi-EXE portability. */
    if (g_va.scenario.va_minimap_zero_filter != 0u) {
        static const uint8_t e_mm_zero[9] = {
            0x83, 0x3F, 0x50,
            0x0F, 0x83, 0x00, 0x00, 0x00, 0x00
        };
        static const uint8_t m_mm_zero[9] = {
            0xFF, 0xFF, 0xFF,
            0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00
        };
        uintptr_t zva = g_va.scenario.va_minimap_zero_filter;
        if (!cnt_verify_masked(zva, e_mm_zero, m_mm_zero, sizeof(e_mm_zero))) {
            SM5_LOGE("scen", "minimap (0,0) filter byte mismatch @ 0x%08X (skipped)", (unsigned)zva);
        } else {
            int32_t jae_rel = 0;
            memcpy(&jae_rel, (const void *)(zva + 5u), 4u);
            g_sm5_scen_va_mm_zero_resume = zva + 9u;
            g_sm5_scen_va_mm_zero_skip   = (zva + 9u) + (uintptr_t)(intptr_t)jae_rel;
            if (!patch_jmp_rel32_masked(zva, e_mm_zero, m_mm_zero, sizeof(e_mm_zero),
                                        (void *)port_minimap_zero_pos_filter_stub)) {
                SM5_LOGE("scen", "minimap (0,0) filter hook failed @ 0x%08X (skipped)", (unsigned)zva);
            } else {
                SM5_LOGI("scen", "scen: minimap (0,0) sentinel filter ACTIVE @ 0x%08X (skip=0x%08X)",
                         (unsigned)zva, (unsigned)g_sm5_scen_va_mm_zero_skip);
            }
        }
    }

    /* 6e. M-T21: Extended #6 ui/loading_*.mes (105 entries: 0..49 stock + 50..62 Special + 63..103 bios + 104 caption)
     *     Sites [0,1] are TW-only text caption lookups (EN uses a texture sprite -> VA=0, safely skipped). */
    {
        static const uint8_t e_ld_cmp[4] = { 0x83,0x7F,0x28, 0x5B };
        static const uint8_t e_ld_cap[6] = { 0x8B,0x82, 0x6C,0x01,0x00,0x00 };
        static const uint8_t e_ld_bio[3] = { 0x83,0xC0, 0x32 };
        if ((g_va.scenario.va_loading_mes_sites[0] != 0u &&
             !patch_u8   (g_va.scenario.va_loading_mes_sites[0], e_ld_cmp, 4, 3, 104u)) ||
            (g_va.scenario.va_loading_mes_sites[1] != 0u &&
             !patch_imm32(g_va.scenario.va_loading_mes_sites[1], e_ld_cap, 6, 2, 104u * 4u)) ||
            !patch_u8    (g_va.scenario.va_loading_mes_sites[2], e_ld_bio, 3, 2, 63u)) {
            SM5_LOGE("scen", "M-T21 loading.mes 105-entry patch failed @ 0x%08X",
                     (unsigned)g_va.scenario.va_loading_mes_sites[2]);
            return;
        }
        SM5_LOGI("scen", "scen: M-T21 loading.mes 105-entry patches ACTIVE");
    }

    /* 6f. M-T23: PS2 Special win_type 6/7 parity (0x433360/0x431DF5) & cond 290 chief<80 guard (0x53C9B9) */
    {
        static const uint8_t e_assign[6] = { 0x8B,0x8F, 0x90,0x00,0x00,0x00 };
        static const uint8_t e_marks[9]  = { 0x83,0xF8,0x05, 0x0F,0x85, 0x00,0x00,0x00,0x00 };
        static const uint8_t m_marks[9]  = { 0xFF,0xFF,0xFF, 0xFF,0xFF, 0x00,0x00,0x00,0x00 };
        static const uint8_t e_c290[9]   = { 0x8B,0x49,0x10, 0x69,0xC9, 0xF8,0x00,0x00,0x00 };
        if (!cnt_verify_bytes(g_va.scenario.fn_assign_win_lose, e_assign, sizeof(e_assign)) ||
            !scen_install_detour(g_va.scenario.fn_assign_win_lose, sizeof(e_assign), (void *)port_detour_assign_win_lose_slots, NULL) ||
            !patch_jmp_rel32_masked(g_va.scenario.va_win_marks_jmp, e_marks, m_marks, sizeof(e_marks), (void *)port_fix_win_marks_stub) ||
            !cnt_verify_bytes(g_va.scenario.va_cond290_chief, e_c290, sizeof(e_c290)) ||
            !scen_install_inline_call(g_va.scenario.va_cond290_chief, sizeof(e_c290), (void *)port_fix_cond290_chief_stub)) {
            SM5_LOGE("scen", "M-T23 StageCond win_type 6/7 & cond 290 hooks failed");
            return;
        }
        SM5_LOGI("scen", "scen: M-T23 StageCond win_type 6/7 & cond 290 guard ACTIVE @ 0x%08X/0x%08X/0x%08X",
                 (unsigned)g_va.scenario.fn_assign_win_lose,
                 (unsigned)g_va.scenario.va_win_marks_jmp,
                 (unsigned)g_va.scenario.va_cond290_chief);
    }

    /* 7. M-H18: BGMLink_ext.g1l dynamic header & 40+ track bounds */
    if (!install_bgm_ext_patches()) return;

    /* 8. M-T12 (Early Save Guard): 0x42CDDE (17B) protects Yellow Turban slot 00 */
    {
        static const uint8_t e_save[17] = {
            0x83,0xF8,0x2C, 0x76,0x02, 0x33,0xC0,
            0x8D,0x14,0x80, 0x8D,0x94,0x93,0x40,0x26,0x00,0x00
        };
        if (!cnt_verify_bytes(g_va.scenario.va_mt12_save_guard, e_save, sizeof(e_save)) ||
            !scen_install_inline_call(g_va.scenario.va_mt12_save_guard, sizeof(e_save), (void *)stub_mt12_save_guard)) {
            SM5_LOGE("scen", "M-T12 save guard failed @ 0x%08X", (unsigned)g_va.scenario.va_mt12_save_guard);
            return;
        }
    }

    g_stat_scen_active = 1u;
    SM5_LOGI("scen", "scen: P3 PS2 Special scenario engine ACTIVE (18 new ops + 64-scen tables + 20 factions + voice 8191 + save guard)");
}

void content_scenario_log_stats(void) {
    SM5_LOGI("scen", "scen stats: active=%u bgm_tracks=%u new_cond_hits=%ld new_act_hits=%ld save_guarded=%ld movie_skipped=%ld cond290_oob=%ld s27_gim=%ld s27_rocks=%ld hybrid_pc=%ld hybrid_sp=%ld",
              (unsigned)g_stat_scen_active,
              (unsigned)g_stat_bgm_ext_tracks,
              (long)g_stat_scen_cond_hits,
              (long)g_stat_scen_act_hits,
              (long)g_sm5_scen_save_guarded,
              (long)g_stat_scen_movie_skipped,
              (long)g_sm5_scen_cond290_oob,
              (long)g_stat_s27_gim_dispatches,
              (long)g_stat_s27_rocks_spawned,
              (long)g_stat_scen_hybrid_pc,
              (long)g_stat_scen_hybrid_sp);
}
