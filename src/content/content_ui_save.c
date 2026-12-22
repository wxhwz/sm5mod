/* ============================================================================
 * content_ui_save.c - P4: Free Mode Stage Select (CSnSelRoutine) Expansion,
 *                      Preview & Battle Banner Packs (snsel_t / btlNN_t),
 *                      Sidecar Extended Save (SM5_portmod_ext.sav),
 *                      and In-Battle Movie 253..255 Unlock
 *
 * Implements per doc/STAGE_MAP_AND_SCENARIO_PORT_PLAN_V2.md (§6.2, §6.3, §7.2):
 *   - M-T11 : External CSnSelRoutine matrix (36 groups x 4 members), preview UV
 *             table (tex[24..28]), Special battle title banner sheet (tex[29]
 *             1x5, leaving stock tex[0..23] 100% untouched for _hdmod compat),
 *             and sentinel upgrades (24->36, 50->100, 45->63).
 *   - M-T12 : Persistent sidecar save (SM5_portmod_ext.sav in official Savedata
 *             folder, CRC32 verified, atomic write) synced with RG_Save_Read &
 *             RG_Save_WriteAndFlush, hooked across all 5 KsgTableSet+0x2640
 *             sites (0x42CDDE in port_scenario.c + 0x5BA377/0x5BAE9B/0x5BB333/
 *             0x5BC779 here). Zero pollution to vanilla save.dat / slot 00!
 *   - M-H16 : GameModeManager u32_10 sentinel 24->36 (11 sites) + 0x572EA2
 *             virtual btl pack routing (2240..2244 new maps, 2245..2251 reused
 *             Special scenario faction banners).
 *   - M-H18 : Unlock in-battle movie IDs < 256 (0xC0 -> 0x100 at 8 sites).
 *
 * Zero per-frame / DrawLoop hooks. Every patch byte-verified before write.
 * ============================================================================ */

#include "content_ui_save.h"
#include "content_map.h"
#include "content_musou.h"
#include "sm5_va.h"
#include "sm5_exe_profile.h"
#include "content_common.h"
#include "sm5_io.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "vfs/vfs_portpak.h"
#include <stdio.h>

/* ---- Config, Stats & Decoupled Callbacks ---- */
static int  g_cfg_enable                  = 1;
static int  g_cfg_freemode_unlock_all_sp  = 0;
static int  g_cfg_enable_jieting_freemode = 1;
static char g_cfg_ext_save_path[MAX_PATH] = "";
static int  g_installed                   = 0;

static content_bgroup_resolver_fn g_bgroup_resolver = NULL;
static int g_mh_enabled    = 0;
static int g_mh_unlock_all = 0;

static volatile LONG g_stat_snsel_builds      = 0;
static volatile LONG g_stat_ext_save_loads    = 0;
static volatile LONG g_stat_ext_save_writes   = 0;
static volatile LONG g_stat_save_v2_migrated  = 0;
static volatile LONG g_stat_save_v3_migrated  = 0;

/* Runtime VA mirrors & per-EXE texture slot parameters for inline x86 assembly stubs */
static uint32_t g_uis_fn_coord_xform    __attribute__((used)) = 0u;
static uint32_t g_uis_dat_snsel_rect    __attribute__((used)) = 0u;
static uint32_t g_station_min_tex_cnt   __attribute__((used)) = 36u; /* TW: 36 (tex[35]), EN: 40 (tex[39]) */

void content_ui_save_set_bgroup_resolver(content_bgroup_resolver_fn fn)
{
    g_bgroup_resolver = fn;
}

void content_ui_save_set_menghuo_opts(int enabled, int unlock_all)
{
    g_mh_enabled    = enabled ? 1 : 0;
    g_mh_unlock_all = unlock_all ? 1 : 0;
}

static const sm5_param_t k_ui_save_params[] = {
    { "Content", "EnableUiSaveExt", "SM5PORT_UI_SAVE", "Free Mode 36x4 UI & Sidecar Save",
      "Enable 36x4 Free Mode layout, SP banners, extended Big5 font, and sidecar save v3",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_enable, 0, 1, 0, 1, 1,
      NULL, NULL, 0, NULL, NULL, NULL },
    { "Content", "FreeModeUnlockAllSP", "SM5PORT_UNLOCK_ALL_SP", "Unlock All SP Free Mode Stages",
      "Unlock all PS2 Special stages in Free Mode without requiring Musou clear",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_freemode_unlock_all_sp, 0, 0, 0, 1, 1,
      NULL, NULL, 0, NULL, NULL, NULL },
    { "Content", "EnableJietingFreeMode", "SM5PORT_JIETING_FM", "Enable Jieting in Free Mode",
      "Expose Jieting (Wei/Shu) stages in Free Mode stage select",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_enable_jieting_freemode, 0, 1, 0, 1, 1,
      NULL, NULL, 0, NULL, NULL, NULL },
    { "Content", "ExtSavePath", "SM5PORT_EXT_SAVE", "Sidecar Save Path Override",
      "Optional explicit path for SM5_portmod_ext.sav (empty = auto in Documents Savedata)",
      SM5_PARAM_STRING, SM5_APPLY_RESTART, SM5_PF_NO_BULK_RESET, g_cfg_ext_save_path, sizeof(g_cfg_ext_save_path),
      0, 0, 0, 0, "", NULL, 0, NULL, NULL, NULL },
};

void content_ui_save_register_params(void)
{
    sm5_param_register_list(k_ui_save_params, SM5_ARRAY_LEN(k_ui_save_params));
}

#include <string.h>

#define PORT_SNSEL_MAX_GROUPS   36u
#define PORT_SNSEL_MAX_MEMBERS  4u
#define PORT_SNSEL_SENTINEL_GRP 36u   /* replaces vanilla 24 (0x18), which collided with bg 24 Jiangdong! */
#define PORT_SNSEL_SENTINEL_SCN 100u  /* replaces vanilla 50 (0x32) */
#define PORT_BTL_VID_BASE       2240

#define PORT_EXT_SAVE_MAGIC     "SM5PEXT1"
#define PORT_EXT_SAVE_VERSION_1 1u
#define PORT_EXT_SAVE_VERSION_2 2u
#define PORT_EXT_SAVE_VERSION_3 3u
#define PORT_EXT_SAVE_FLAG_SP_STARTER      0x00000001u
#define PORT_EXT_SAVE_FLAG_MENGHUO_INITED  0x00000002u


/* ============================================================================
 * Shared Sidecar Save v3 State (losslessly migrates v1 / v2 -> v3 on read)
 *   - g_sm5_ext_stage_records[64]  : scenario_id 45..108 (also used by port_scenario.c @ 0x42CDDE)
 *   - g_ext_musou_unlocked[32] : musou_slot 17..31 (17..22 active in M4)
 *   - g_ext_musou_cleared[32]  : musou_slot 17..31 cleared flags
 *   - g_ext_movie_unlock_bits  : 128 bits covering movie_idx 170..297
 *   - g_ext_bgm_unlock_bits    : 64 bits covering bgm_idx 40..103
 *   - g_sm5_ext_officer_saves[49]  : unified contiguous 49-officer save buffer (8,232 B = 49 x 0xA8):
 *                                  [0..40]  stock officers (synced with 0x7B5A98 & 0x781B08 on I/O)
 *                                  [41..48] extra officers persisted in sidecar v3 ([41] = Meng Huo)
 * ============================================================================ */

#define VA_SAVE_SINGLETON_BUF   g_va.ui_save.dat_save_singleton_buf /* RVG_SaveSingletonStorage_R168 (async disk I/O copy) */

content_stage_record_t __attribute__((used)) g_sm5_ext_stage_records[64];
content_officer_save_t __attribute__((used)) g_sm5_ext_officer_saves[49];
static int      g_sm5_ext_officer_saves_active = 0;
static uint8_t  g_ext_musou_unlocked[32];
static uint8_t  g_ext_musou_cleared[32];
static uint8_t  g_ext_movie_unlock_bits[16];
static uint8_t  g_ext_bgm_unlock_bits[8];
static uint32_t g_ext_save_flags = 0u;

#pragma pack(push, 1)
typedef struct port_ext_save_v1_s {
    char                magic[8];       /* "SM5PEXT1" */
    uint32_t            version;        /* 1 */
    uint32_t            record_count;   /* 64 */
    uint32_t            crc32;          /* IEEE CRC32 over records[0..63] */
    uint32_t            reserved[4];
    content_stage_record_t records[64];    /* 1,280 B */
} port_ext_save_v1_t;

typedef struct port_ext_save_v2_s {
    char                magic[8];              /* "SM5PEXT1" */
    uint32_t            version;               /* 2 */
    uint32_t            record_count;          /* 64 */
    uint32_t            crc32;                 /* IEEE CRC32 over payload (records..end = 1368B) */
    uint32_t            flags;                 /* bit0: sp_starter_unlocks_applied */
    uint32_t            reserved[3];
    content_stage_record_t records[64];           /* 1,280 B: scen 45..108 */
    uint8_t             musou_unlocked[32];    /* slot 17..22 (reserved to 31) */
    uint8_t             musou_cleared[32];     /* slot 17..22 cleared flags */
    uint8_t             movie_unlock_bits[16]; /* 128 bit: movie_idx 170..297 */
    uint8_t             bgm_unlock_bits[8];    /* 64 bit:  bgm_idx 40..103 */
} port_ext_save_v2_t;                          /* 36 + 1368 = 1,404 B */

typedef struct port_ext_save_v3_s {
    char                magic[8];              /* "SM5PEXT1" */
    uint32_t            version;               /* 3 */
    uint32_t            record_count;          /* 64 */
    uint32_t            crc32;                 /* IEEE CRC32 over payload (records..end = 2712B) */
    uint32_t            flags;                 /* bit0=sp_starter, bit1=menghuo_inited */
    uint32_t            reserved[3];
    content_stage_record_t records[64];           /* 1,280 B: scen 45..108 */
    uint8_t             musou_unlocked[32];    /* 32 B */
    uint8_t             musou_cleared[32];     /* 32 B */
    uint8_t             movie_unlock_bits[16]; /* 16 B */
    uint8_t             bgm_unlock_bits[8];    /* 8 B */
    content_officer_save_t extra_officers[8];     /* 1,344 B (8 x 168 B; [0]=cid 41 Meng Huo) */
} port_ext_save_v3_t;                          /* 36 + 2712 = 2,748 B */
#pragma pack(pop)
typedef char port_assert_ext_save_v1_sz[(sizeof(port_ext_save_v1_t) == 1316) ? 1 : -1];
typedef char port_assert_ext_save_v2_sz[(sizeof(port_ext_save_v2_t) == 1404) ? 1 : -1];
typedef char port_assert_ext_save_v3_sz[(sizeof(port_ext_save_v3_t) == 2748) ? 1 : -1];

static CRITICAL_SECTION g_save_cs;
static int              g_save_cs_ready = 0;
static char             g_ext_save_path[MAX_PATH];

/* ============================================================================
 * External CSnSelRoutine Stage Matrix (zero change to CSnSelRoutine object size)
 * ============================================================================ */

int32_t __attribute__((used)) g_snsel_group_count[PORT_SNSEL_MAX_GROUPS];
int32_t __attribute__((used)) g_snsel_group_ids[PORT_SNSEL_MAX_GROUPS];
int32_t __attribute__((used)) g_snsel_group_members[PORT_SNSEL_MAX_GROUPS][PORT_SNSEL_MAX_MEMBERS];

/* Relocated preview UV table (replaces unk_712630[19][8], extended to 36 entries)
 * Format: { tex_idx, tex_idx, x, y, w, h, tex_w, tex_h } */
static uint16_t __attribute__((used)) g_preview_uv_36[36][8];

/* Atlas rect for snsel_t.lzp tex[29] (512x512 BGRA8 2x HD, 1x5 Special battle titles: 512x400) */
static const uint16_t __attribute__((used)) k_snsel_tex29_rect[8] = {
    29, 29, 0, 0, 512, 400, 512, 512
};

/* Atlas rect for station_*.lzp tex[station_ext_tex_base] (TW: tex[35], EN: tex[39], 1024x512 DXT5 2x HD) */
static uint16_t __attribute__((used)) g_station_title_rect[8] = {
    35, 35, 0, 0, 656, 480, 1024, 512
};

/* Complete sorted union of 110 PS2/PSP Special Big5 characters absent from PC stock
 * RVG_FontBig5CodeTable_R193 (0x00714938, 2916 entries). Rendered at 64x64 HD in
 * #7 ui/font_t.lzp tex[1] (16x16 grid = 1024x1024 DXT5, 11 mips, 0 _hdmod conflict).
 * M3 added 6 chars for upgraded vanilla 00..44: 0xAA7B 泯, 0xADF6 唆, 0xB472 愉,
 * 0xB6CF 剿, 0xC1AE 螳, 0xC5DE 邏.
 * M5 added 2 chars for official PS2 movie titles: 0xAAE2 芬, 0xBC72 廝.
 * M7.1 added 2 chars for official PSP Meng Huo battle lines: 0xB9A1 飽, 0xBFC2 螞.
 * M7.4 added 6 chars for official PSP Special dictionary_t.bin: 0xAC77 洲, 0xB1D4 敘, 0xB377 逕, 0xBB77 誦, 0xC469 瀾, 0xEDBB 簏.
 * MUST match EXTRA_BIG5_CODES in tools/build_ui_sp.py! */
#define PORT_FONT_EXT_BASE   4096u
#define PORT_FONT_EXT_COUNT  110u
static const uint16_t k_ext_big5_codes[PORT_FONT_EXT_COUNT] = {
    0xA57Du, 0xA5FBu, 0xA671u, 0xA744u, 0xA762u, 0xA7C4u, 0xA7D5u, 0xA95Au,
    0xA963u, 0xA9B1u, 0xA9D8u, 0xA9E7u, 0xAA7Bu, 0xAAE2u, 0xAAE3u, 0xAB57u,
    0xAB5Du, 0xAB79u, 0xABF8u, 0xAC5Du, 0xAC6Eu, 0xAC76u, 0xAC77u, 0xACAAu,
    0xACE1u, 0xADD5u, 0xADD9u, 0xADDEu, 0xADF1u, 0xADF5u, 0xADF6u, 0xAEC2u,
    0xAEE5u, 0xAFCDu, 0xAFD5u, 0xB0F4u, 0xB17Du, 0xB1A7u, 0xB1D4u, 0xB377u,
    0xB3B6u, 0xB3DBu, 0xB441u, 0xB443u, 0xB450u, 0xB472u, 0xB4B0u, 0xB4E4u,
    0xB5B5u, 0xB5BAu, 0xB5E6u, 0xB6CFu, 0xB7B8u, 0xB8A6u, 0xB97Cu, 0xB9A1u,
    0xB9C2u, 0xB9D4u, 0xB9E0u, 0xBB77u, 0xBBD9u, 0xBC61u, 0xBC72u, 0xBCA2u,
    0xBCB0u, 0xBCDAu, 0xBCDEu, 0xBCE9u, 0xBDA1u, 0xBDAAu, 0xBDB9u, 0xBDBAu,
    0xBEA4u, 0xBEB3u, 0xBEC8u, 0xBFC2u, 0xBFCDu, 0xC0CBu, 0xC1AEu, 0xC360u,
    0xC3D4u, 0xC3EAu, 0xC469u, 0xC4B4u, 0xC543u, 0xC548u, 0xC55Bu, 0xC55Fu,
    0xC572u, 0xC579u, 0xC5A1u, 0xC5A4u, 0xC5A6u, 0xC5B3u, 0xC5C0u, 0xC5C4u,
    0xC5C7u, 0xC5C8u, 0xC5D1u, 0xC5DEu, 0xC5E0u, 0xC5E6u, 0xC5F0u, 0xC676u,
    0xC9ABu, 0xCDA1u, 0xD4A3u, 0xEDBBu, 0xF1BEu, 0xF67Du,
};

/* Official PS2 Special Free Mode scenario display order (OVL_00.BIN @ 0x32D00).
 * Controls both chronological battle list order and faction order within each battle. */
static const int32_t k_ps2_freemode_scen_order[58] = {
    0,  1,  2,  3,  4, 62,  5,  6,  7, 50,  8, 51,  9, 52, 59, 10,
   11, 12, 13, 14, 15, 16, 17, 53, 18, 54, 19, 20, 55, 21, 22, 23,
   24, 25, 56, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38,
   60, 39, 40, 57, 58, 41, 42, 43, 61, 44
};

/* Original call targets & trampolines */
static uintptr_t g_orig_build_table   = 0;
static uintptr_t g_orig_save_write    = 0;
static uintptr_t g_orig_save_read1    = 0;
static uintptr_t g_orig_save_read2    = 0;
static uintptr_t g_orig_init_officers = 0;
static uintptr_t g_orig_load_ui_pack  = 0;
static void *__attribute__((used)) g_tramp_find_big5   = NULL;
static void *__attribute__((used)) g_tramp_emit_quad52 = NULL;
static void *__attribute__((used)) g_tramp_emit_quad96 = NULL;

/* ============================================================================
 * Patch helpers
 * ============================================================================ */

static int patch_imm32(uintptr_t insn_va, const uint8_t *expected, size_t len,
                       size_t imm_off, uint32_t new_val) {
    return cnt_patch_imm32_ex(insn_va, expected, len, imm_off, new_val, "ui_save");
}

static int patch_u8(uintptr_t insn_va, const uint8_t *expected, size_t len,
                    size_t imm_off, uint8_t new_val) {
    if (!cnt_verify_bytes(insn_va, expected, len)) {
        SM5_LOGE("ui_save", "byte mismatch at 0x%08X", (unsigned)insn_va);
        return 0;
    }
    return cnt_write_bytes(insn_va + imm_off, &new_val, 1, "ui_save");
}

/* ============================================================================
 * CRC32 & Sidecar Extended Save I/O (SM5_portmod_ext.sav)
 * ============================================================================ */

static uint32_t calc_crc32(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)p[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
        }
    }
    return ~crc;
}

static int is_special_scen_enabled_for_freemode(int scen_id) {
    if (scen_id < 50 || scen_id > 62) return 0;
    /* S27 Jieting (57, 58) is deferred unless explicitly enabled via config */
    if ((scen_id == 57 || scen_id == 58) && !g_cfg_enable_jieting_freemode) {
        return 0;
    }
    return 1;
}

void content_save_init_menghuo_default(content_officer_save_t *dst) {
    if (!dst) return;
    memset(dst, 0, sizeof(*dst));
    for (int i = 0; i < 8; i++) {
        dst->weapons[i].weapon_id = 174u;
        dst->weapons[i].atk_bonus = 0u;
        dst->weapons[i].element   = 3u;
        dst->weapons[i].trait_bits = 0u;
    }
    dst->weapons[0].weapon_id = 144u; /* Meng Huo starter weapon: T0 激震 (weapon_group 48 * 3) */
    dst->officer_id           = 41u;
    dst->costume_idx          = 0u;
    dst->equipped_weapon_slot = 0u;
    dst->unlocked             = g_mh_unlock_all ? 1u : 0u; /* PSP Special parity: locked until Hanzhong Shu (#36) Target 1 */
}

static void init_empty_extra_officer(content_officer_save_t *dst, uint32_t cid) {
    memset(dst, 0, sizeof(*dst));
    for (int i = 0; i < 8; i++) {
        dst->weapons[i].weapon_id = 174u;
        dst->weapons[i].element   = 3u;
    }
    dst->officer_id = cid;
}

static void init_default_ext_save_locked(void) {
    memset(g_sm5_ext_stage_records, 0, sizeof(g_sm5_ext_stage_records));
    memset(g_ext_musou_unlocked, 0, sizeof(g_ext_musou_unlocked));
    memset(g_ext_musou_cleared, 0, sizeof(g_ext_musou_cleared));
    memset(g_ext_movie_unlock_bits, 0, sizeof(g_ext_movie_unlock_bits));
    memset(g_ext_bgm_unlock_bits, 0, sizeof(g_ext_bgm_unlock_bits));
    for (uint32_t i = 0; i < 8u; i++) {
        init_empty_extra_officer(&g_sm5_ext_officer_saves[41u + i], 41u + i);
    }
    content_save_init_menghuo_default(&g_sm5_ext_officer_saves[41]);
    g_ext_save_flags = PORT_EXT_SAVE_FLAG_SP_STARTER | PORT_EXT_SAVE_FLAG_MENGHUO_INITED;

    for (uint32_t i = 0; i < 64u; i++) {
        g_sm5_ext_stage_records[i].best_time = 324000u; /* 90'00"00 vanilla default */
        int scen_id = 45 + (int)i;
        /* Strict PS2 Special progressive unlock in sidecar state: only Guandu (Yuan Shao #51)
         * & Tongguan (#53) start open. FreeModeUnlockAllSp=1 is applied non-destructively in
         * port_snsel_build_table_post_c() so previewing never pollutes SM5_portmod_ext.sav. */
        g_sm5_ext_stage_records[i].unlocked = (scen_id == 51 || scen_id == 53) ? 1u : 0u;
    }
    /* PS2 Special official starter unlocks: all 6 SP officers' Musou campaigns unlocked from start */
    for (int s = 17; s <= 22; s++) {
        g_ext_musou_unlocked[s] = 1u;
    }
}

/* Apply PS2 Special official starter unlocks + vanilla empty interrupt-slot sentinel (17 -> 23)
 * migration directly onto a KsgTableSet / SaveSingleton buffer (zero pollution to stock data). */
static void apply_sp_starter_unlocks_to_tableset(uint8_t *p_ts) {
    if (!p_ts || !content_musou_is_active()) return;

    /* 1. Unlock all 6 SP officers in Free Mode/Camp (KsgTableSet + 168*cid + 3068) */
    static const int k_sp_cids[6] = { 22, 20, 27, 23, 30, 40 };
    for (int i = 0; i < 6; i++) {
        p_ts[168 * k_sp_cids[i] + 3068] = 1u;
        if (g_sm5_ext_officer_saves_active && p_ts == (uint8_t *)(uintptr_t)g_va.ui_save.dat_tableset_main) {
            g_sm5_ext_officer_saves[k_sp_cids[i]].unlocked = 1u;
        }
    }

    /* 2. Unlock vanilla starter stages for the 6 SP Musou stories:
     *    slot 17 Cao Pi -> scen 3 (Xiapi); slot 19 Ling Tong -> scen 16 (Chibi);
     *    slot 20 Taishi Ci -> scen 0 (Yellow Turban); slot 22 Yueying -> scen 14 (Changban).
     *    (slot 18 Zhang He -> scen 51 & slot 21 Ma Chao -> scen 53 are in g_sm5_ext_stage_records.) */
    static const int k_sp_starter_vanilla_scens[4] = { 0, 3, 14, 16 };
    for (int i = 0; i < 4; i++) {
        p_ts[20 * k_sp_starter_vanilla_scens[i] + 9808] = 1u;
    }

    /* 3. Migrate vanilla empty Musou interrupt save slots (20 x 132B @ +264):
     *    Vanilla empty slot has year==0, musou_slot(+116)==17, difficulty(+120)==5, stage(+124)==0.
     *    Upgrade sentinel 17 -> 23 so vanilla empty slots are NOT mistaken for Cao Pi (slot 17)!
     *    Note: 23 >= 17, so vanilla PC without mod still treats 23 as empty (100% compatible). */
    int migrated = 0;
    for (int k = 0; k < 20; k++) {
        int32_t *slot = (int32_t *)(p_ts + 264 + 132 * k);
        if (slot[29] == 17 && slot[30] == 5 && slot[0] == 0 && slot[31] == 0) {
            slot[29] = 23;
            migrated++;
        }
    }

    if (g_save_cs_ready) {
        EnterCriticalSection(&g_save_cs);
        for (int s = 17; s <= 22; s++) {
            g_ext_musou_unlocked[s] = 1u;
        }
        g_sm5_ext_stage_records[51 - 45].unlocked = 1u;
        g_sm5_ext_stage_records[53 - 45].unlocked = 1u;
        g_ext_save_flags |= PORT_EXT_SAVE_FLAG_SP_STARTER;
        LeaveCriticalSection(&g_save_cs);
    }

    if (migrated > 0) {
        SM5_LOGD("ui_save",  "ui_save: applied SP starter unlocks & migrated %d empty vanilla interrupt slots (17->23)", migrated);
    }
}

void content_save_apply_sp_starter_unlocks(void) {
    typedef uint8_t * (__cdecl *fn_ts_t)(void);
    uint8_t *p_ts = ((fn_ts_t)g_va.ui.fn_tableset_get)();
    apply_sp_starter_unlocks_to_tableset(p_ts);
}

static void resolve_ext_save_path(void) {
    if (g_cfg_ext_save_path[0]) {
        lstrcpynA(g_ext_save_path, g_cfg_ext_save_path, MAX_PATH);
        return;
    }
    typedef BOOL (WINAPI *fn_shget_t)(HWND, LPSTR, int, BOOL);
    char docs[MAX_PATH];
    memset(docs, 0, sizeof(docs));
    BOOL got_docs = FALSE;
    HMODULE h_shell = LoadLibraryA("shell32.dll");
    if (h_shell) {
        fn_shget_t fn_shget = (fn_shget_t)(uintptr_t)GetProcAddress(h_shell, "SHGetSpecialFolderPathA");
        if (fn_shget) {
            got_docs = fn_shget(NULL, docs, 0x0005 /* CSIDL_PERSONAL */, TRUE);
        }
        FreeLibrary(h_shell);
    }
    if (got_docs && docs[0]) {
        const char *rel = cnt_exe_profile()->savedata_rel_dir;
        if (!rel || !rel[0]) rel = "KOEI\\Shin Sangokumusou 5\\Savedata";
        snprintf(g_ext_save_path, sizeof(g_ext_save_path),
                 "%s\\%s\\SM5_portmod_ext.sav", docs, rel);
    } else {
        _snprintf(g_ext_save_path, sizeof(g_ext_save_path),
                  "%.230s\\SM5_portmod_ext.sav", g_sm5_mod_dir);
        g_ext_save_path[sizeof(g_ext_save_path) - 1] = '\0';
    }
}

static void ensure_parent_dir(const char *file_path) {
    char buf[MAX_PATH];
    lstrcpynA(buf, file_path, MAX_PATH);
    for (char *p = buf; *p; p++) {
        if (*p == '\\' || *p == '/') {
            if (p > buf && *(p - 1) != ':') {
                char saved = *p;
                *p = 0;
                CreateDirectoryA(buf, NULL);
                *p = saved;
            }
        }
    }
}

static int ext_save_load_from_disk(void) {
    if (!g_save_cs_ready) return 0;
    EnterCriticalSection(&g_save_cs);

    init_default_ext_save_locked();

    HANDLE hf = CreateFileA(g_ext_save_path, GENERIC_READ, FILE_SHARE_READ,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        LeaveCriticalSection(&g_save_cs);
        SM5_LOGD("ui_save",  "ui_save: no sidecar save yet (%s) -> initialized v3 defaults", g_ext_save_path);
        return 0;
    }

    uint8_t raw[sizeof(port_ext_save_v3_t) + 16];
    DWORD got = 0;
    BOOL ok = ReadFile(hf, raw, sizeof(raw), &got, NULL);
    CloseHandle(hf);

    if (!ok || got < sizeof(port_ext_save_v1_t) ||
        memcmp(raw, PORT_EXT_SAVE_MAGIC, 8) != 0) {
        LeaveCriticalSection(&g_save_cs);
        SM5_LOGI("ui_save",  "WARN ui_save: invalid sidecar save header/size (%s, got=%lu) -> defaults",
                  g_ext_save_path, (unsigned long)got);
        return 0;
    }

    uint32_t ver = 0, rec_cnt = 0;
    memcpy(&ver, raw + 8, 4);
    memcpy(&rec_cnt, raw + 12, 4);

    int loaded_ver = 0;
    if (ver == PORT_EXT_SAVE_VERSION_1 && got == sizeof(port_ext_save_v1_t) && rec_cnt == 64u) {
        const port_ext_save_v1_t *v1 = (const port_ext_save_v1_t *)raw;
        uint32_t expected_crc = calc_crc32(v1->records, sizeof(v1->records));
        if (expected_crc != v1->crc32) {
            LeaveCriticalSection(&g_save_cs);
            SM5_LOGI("ui_save",  "WARN ui_save: sidecar v1 CRC mismatch (file=0x%08X calc=0x%08X) -> defaults",
                      (unsigned)v1->crc32, (unsigned)expected_crc);
            return 0;
        }
        memcpy(g_sm5_ext_stage_records, v1->records, sizeof(g_sm5_ext_stage_records));
        loaded_ver = 1;
        InterlockedIncrement(&g_stat_save_v2_migrated);
        InterlockedIncrement(&g_stat_save_v3_migrated);
    } else if (ver == PORT_EXT_SAVE_VERSION_2 && got == sizeof(port_ext_save_v2_t) && rec_cnt == 64u) {
        const port_ext_save_v2_t *v2 = (const port_ext_save_v2_t *)raw;
        const size_t payload_off = offsetof(port_ext_save_v2_t, records);
        uint32_t expected_crc = calc_crc32((const uint8_t *)v2 + payload_off,
                                           sizeof(port_ext_save_v2_t) - payload_off);
        if (expected_crc != v2->crc32) {
            LeaveCriticalSection(&g_save_cs);
            SM5_LOGI("ui_save",  "WARN ui_save: sidecar v2 CRC mismatch (file=0x%08X calc=0x%08X) -> defaults",
                      (unsigned)v2->crc32, (unsigned)expected_crc);
            return 0;
        }
        memcpy(g_sm5_ext_stage_records, v2->records, sizeof(g_sm5_ext_stage_records));
        memcpy(g_ext_musou_unlocked, v2->musou_unlocked, sizeof(g_ext_musou_unlocked));
        memcpy(g_ext_musou_cleared, v2->musou_cleared, sizeof(g_ext_musou_cleared));
        memcpy(g_ext_movie_unlock_bits, v2->movie_unlock_bits, sizeof(g_ext_movie_unlock_bits));
        memcpy(g_ext_bgm_unlock_bits, v2->bgm_unlock_bits, sizeof(g_ext_bgm_unlock_bits));
        g_ext_save_flags = v2->flags | PORT_EXT_SAVE_FLAG_SP_STARTER | PORT_EXT_SAVE_FLAG_MENGHUO_INITED;
        loaded_ver = 2;
        InterlockedIncrement(&g_stat_save_v3_migrated);
    } else if (ver == PORT_EXT_SAVE_VERSION_3 && got == sizeof(port_ext_save_v3_t) && rec_cnt == 64u) {
        const port_ext_save_v3_t *v3 = (const port_ext_save_v3_t *)raw;
        const size_t payload_off = offsetof(port_ext_save_v3_t, records);
        uint32_t expected_crc = calc_crc32((const uint8_t *)v3 + payload_off,
                                           sizeof(port_ext_save_v3_t) - payload_off);
        if (expected_crc != v3->crc32) {
            LeaveCriticalSection(&g_save_cs);
            SM5_LOGI("ui_save",  "WARN ui_save: sidecar v3 CRC mismatch (file=0x%08X calc=0x%08X) -> defaults",
                      (unsigned)v3->crc32, (unsigned)expected_crc);
            return 0;
        }
        memcpy(g_sm5_ext_stage_records, v3->records, sizeof(g_sm5_ext_stage_records));
        memcpy(g_ext_musou_unlocked, v3->musou_unlocked, sizeof(g_ext_musou_unlocked));
        memcpy(g_ext_musou_cleared, v3->musou_cleared, sizeof(g_ext_musou_cleared));
        memcpy(g_ext_movie_unlock_bits, v3->movie_unlock_bits, sizeof(g_ext_movie_unlock_bits));
        memcpy(g_ext_bgm_unlock_bits, v3->bgm_unlock_bits, sizeof(g_ext_bgm_unlock_bits));
        memcpy(&g_sm5_ext_officer_saves[41], v3->extra_officers, sizeof(v3->extra_officers));
        if (!(v3->flags & PORT_EXT_SAVE_FLAG_MENGHUO_INITED) || g_sm5_ext_officer_saves[41].officer_id != 41u) {
            content_save_init_menghuo_default(&g_sm5_ext_officer_saves[41]);
        }
        g_ext_save_flags = v3->flags | PORT_EXT_SAVE_FLAG_SP_STARTER | PORT_EXT_SAVE_FLAG_MENGHUO_INITED;
        loaded_ver = 3;
    } else {
        LeaveCriticalSection(&g_save_cs);
        SM5_LOGI("ui_save",  "WARN ui_save: unsupported sidecar version=%u size=%lu -> defaults",
                  (unsigned)ver, (unsigned long)got);
        return 0;
    }

    /* Enforce PS2 Special starter Musou & stage unlocks without mutating other stage unlock bits */
    g_sm5_ext_stage_records[51 - 45].unlocked = 1u;
    g_sm5_ext_stage_records[53 - 45].unlocked = 1u;
    for (int s = 17; s <= 22; s++) {
        g_ext_musou_unlocked[s] = 1u;
    }
    if (g_mh_unlock_all) {
        g_sm5_ext_officer_saves[41].unlocked = 1u;
    }

    uint32_t cleared_sp = 0, cleared_musou = 0;
    for (int s = 50; s <= 62; s++) {
        if (g_sm5_ext_stage_records[s - 45].cleared) cleared_sp++;
    }
    for (int s = 17; s <= 22; s++) {
        if (g_ext_musou_cleared[s]) cleared_musou++;
    }
    uint32_t mh_lv = g_sm5_ext_officer_saves[41].level;
    uint32_t mh_wpn = g_sm5_ext_officer_saves[41].weapons[g_sm5_ext_officer_saves[41].equipped_weapon_slot & 7u].weapon_id;
    LeaveCriticalSection(&g_save_cs);

    InterlockedIncrement(&g_stat_ext_save_loads);
    SM5_LOGI("ui_save",  "ui_save: loaded sidecar save v%d%s (%s | cleared_sp=%u | cleared_musou_sp=%u | mh_lv=%u mh_wpn=%u)",
              loaded_ver, (loaded_ver < 3) ? "->v3" : "",
              g_ext_save_path, (unsigned)cleared_sp, (unsigned)cleared_musou,
              (unsigned)mh_lv, (unsigned)mh_wpn);
    return 1;
}

static int ext_save_write_to_disk(void) {
    if (!g_save_cs_ready) return 0;

    port_ext_save_v3_t file_img;
    memset(&file_img, 0, sizeof(file_img));
    memcpy(file_img.magic, PORT_EXT_SAVE_MAGIC, 8);
    file_img.version      = PORT_EXT_SAVE_VERSION_3;
    file_img.record_count = 64u;

    EnterCriticalSection(&g_save_cs);
    file_img.flags = g_ext_save_flags | PORT_EXT_SAVE_FLAG_SP_STARTER | PORT_EXT_SAVE_FLAG_MENGHUO_INITED;
    memcpy(file_img.records, g_sm5_ext_stage_records, sizeof(file_img.records));
    memcpy(file_img.musou_unlocked, g_ext_musou_unlocked, sizeof(file_img.musou_unlocked));
    memcpy(file_img.musou_cleared, g_ext_musou_cleared, sizeof(file_img.musou_cleared));
    memcpy(file_img.movie_unlock_bits, g_ext_movie_unlock_bits, sizeof(file_img.movie_unlock_bits));
    memcpy(file_img.bgm_unlock_bits, g_ext_bgm_unlock_bits, sizeof(file_img.bgm_unlock_bits));
    memcpy(file_img.extra_officers, &g_sm5_ext_officer_saves[41], sizeof(file_img.extra_officers));
    LeaveCriticalSection(&g_save_cs);

    const size_t payload_off = offsetof(port_ext_save_v3_t, records);
    file_img.crc32 = calc_crc32((const uint8_t *)&file_img + payload_off,
                                sizeof(port_ext_save_v3_t) - payload_off);

    ensure_parent_dir(g_ext_save_path);

    char tmp_path[MAX_PATH];
    _snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_ext_save_path);
    tmp_path[sizeof(tmp_path) - 1] = 0;

    HANDLE hf = CreateFileA(tmp_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        SM5_LOGE("ui_save", "failed to open sidecar tmp for write (%s, err=%lu)",
                  tmp_path, (unsigned long)GetLastError());
        return 0;
    }

    DWORD written = 0;
    BOOL ok = WriteFile(hf, &file_img, sizeof(file_img), &written, NULL) &&
              written == sizeof(file_img) &&
              FlushFileBuffers(hf);
    CloseHandle(hf);

    if (!ok) {
        DeleteFileA(tmp_path);
        SM5_LOGE("ui_save", "failed writing sidecar tmp (%s)", tmp_path);
        return 0;
    }

    if (!MoveFileExA(tmp_path, g_ext_save_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileA(tmp_path);
        SM5_LOGE("ui_save", "atomic rename failed (%s -> %s, err=%lu)",
                  tmp_path, g_ext_save_path, (unsigned long)GetLastError());
        return 0;
    }

    InterlockedIncrement(&g_stat_ext_save_writes);
    SM5_LOGI("ui_save",  "ui_save: saved sidecar v3 (%s | crc=0x%08X | bytes=%u)",
              g_ext_save_path, (unsigned)file_img.crc32, (unsigned)sizeof(file_img));
    return 1;
}

/* ============================================================================
 * Exported Unified Sidecar Save v2 Read/Write APIs (L2 shared)
 * ============================================================================ */

int content_save_is_musou_unlocked(int musou_slot) {
    if (musou_slot < 0) return 0;
    if (musou_slot < 17) {
        typedef uint8_t * (__cdecl *fn_ts_t)(void);
        uint8_t *p_ts = ((fn_ts_t)g_va.ui.fn_tableset_get)();
        return p_ts ? (p_ts[4 * musou_slot + 0x29C4] != 0) : 0;
    }
    if (musou_slot < 32) {
        int v = 0;
        if (g_save_cs_ready) EnterCriticalSection(&g_save_cs);
        v = (g_ext_musou_unlocked[musou_slot] != 0);
        if (g_save_cs_ready) LeaveCriticalSection(&g_save_cs);
        return v;
    }
    return 0;
}

int content_save_is_musou_cleared(int musou_slot) {
    if (musou_slot < 0) return 0;
    if (musou_slot < 17) {
        typedef uint8_t * (__cdecl *fn_ts_t)(void);
        uint8_t *p_ts = ((fn_ts_t)g_va.ui.fn_tableset_get)();
        return p_ts ? (p_ts[4 * musou_slot + 0x29C5] != 0) : 0;
    }
    if (musou_slot < 32) {
        int v = 0;
        if (g_save_cs_ready) EnterCriticalSection(&g_save_cs);
        v = (g_ext_musou_cleared[musou_slot] != 0);
        if (g_save_cs_ready) LeaveCriticalSection(&g_save_cs);
        return v;
    }
    return 0;
}

void content_save_set_musou_unlocked(int musou_slot, int val) {
    if (musou_slot < 0) return;
    uint8_t b = val ? 1u : 0u;
    if (musou_slot < 17) {
        typedef uint8_t * (__cdecl *fn_ts_t)(void);
        uint8_t *p_ts = ((fn_ts_t)g_va.ui.fn_tableset_get)();
        if (p_ts) p_ts[4 * musou_slot + 0x29C4] = b;
        return;
    }
    if (musou_slot < 32) {
        if (g_save_cs_ready) EnterCriticalSection(&g_save_cs);
        g_ext_musou_unlocked[musou_slot] = b;
        if (g_save_cs_ready) LeaveCriticalSection(&g_save_cs);
    }
}

void content_save_set_musou_cleared(int musou_slot, int val) {
    if (musou_slot < 0) return;
    uint8_t b = val ? 1u : 0u;
    if (musou_slot < 17) {
        typedef uint8_t * (__cdecl *fn_ts_t)(void);
        uint8_t *p_ts = ((fn_ts_t)g_va.ui.fn_tableset_get)();
        if (p_ts) p_ts[4 * musou_slot + 0x29C5] = b;
        return;
    }
    if (musou_slot < 32) {
        if (g_save_cs_ready) EnterCriticalSection(&g_save_cs);
        g_ext_musou_cleared[musou_slot] = b;
        if (g_save_cs_ready) LeaveCriticalSection(&g_save_cs);
    }
}

void content_save_unlock_stage(int scen_id) {
    if (scen_id < 0) return;
    if (scen_id <= 44) {
        typedef uint8_t * (__cdecl *fn_ts_t)(void);
        uint8_t *p_ts = ((fn_ts_t)g_va.ui.fn_tableset_get)();
        if (p_ts) p_ts[20 * scen_id + 9808] = 1u;
        return;
    }
    if (scen_id <= 108) {
        if (g_save_cs_ready) EnterCriticalSection(&g_save_cs);
        g_sm5_ext_stage_records[scen_id - 45].unlocked = 1u;
        if (g_save_cs_ready) LeaveCriticalSection(&g_save_cs);
    }
}

int content_save_is_movie_unlocked(int movie_idx) {
    if (movie_idx < 0) return 0;
    if (movie_idx < 170) {
        typedef uint8_t * (__cdecl *fn_ts_t)(void);
        uint8_t *p_ts = ((fn_ts_t)g_va.ui.fn_tableset_get)();
        return p_ts ? ((p_ts[movie_idx / 8 + 185] & (1u << (movie_idx & 7))) != 0) : 0;
    }
    if (movie_idx < 170 + 128) {
        int bit = movie_idx - 170;
        int v = 0;
        if (g_save_cs_ready) EnterCriticalSection(&g_save_cs);
        v = ((g_ext_movie_unlock_bits[bit >> 3] & (1u << (bit & 7))) != 0);
        if (g_save_cs_ready) LeaveCriticalSection(&g_save_cs);
        return v;
    }
    return 0;
}

void content_save_set_movie_unlocked(int movie_idx) {
    if (movie_idx < 0) return;
    if (movie_idx < 170) {
        typedef uint8_t * (__cdecl *fn_ts_t)(void);
        uint8_t *p_ts = ((fn_ts_t)g_va.ui.fn_tableset_get)();
        if (p_ts) p_ts[movie_idx / 8 + 185] |= (uint8_t)(1u << (movie_idx & 7));
        return;
    }
    if (movie_idx < 170 + 128) {
        int bit = movie_idx - 170;
        if (g_save_cs_ready) EnterCriticalSection(&g_save_cs);
        g_ext_movie_unlock_bits[bit >> 3] |= (uint8_t)(1u << (bit & 7));
        if (g_save_cs_ready) LeaveCriticalSection(&g_save_cs);
    }
}

int content_save_is_bgm_unlocked(int bgm_idx) {
    if (bgm_idx < 0) return 0;
    if (bgm_idx < 40) {
        typedef uint8_t * (__cdecl *fn_ts_t)(void);
        uint8_t *p_ts = ((fn_ts_t)g_va.ui.fn_tableset_get)();
        return p_ts ? ((p_ts[bgm_idx / 8 + 180] & (1u << (bgm_idx & 7))) != 0) : 0;
    }
    if (bgm_idx < 40 + 64) {
        int bit = bgm_idx - 40;
        int v = 0;
        if (g_save_cs_ready) EnterCriticalSection(&g_save_cs);
        v = ((g_ext_bgm_unlock_bits[bit >> 3] & (1u << (bit & 7))) != 0);
        if (g_save_cs_ready) LeaveCriticalSection(&g_save_cs);
        return v;
    }
    return 0;
}

void content_save_set_bgm_unlocked(int bgm_idx) {
    if (bgm_idx < 0) return;
    if (bgm_idx < 40) {
        typedef uint8_t * (__cdecl *fn_ts_t)(void);
        uint8_t *p_ts = ((fn_ts_t)g_va.ui.fn_tableset_get)();
        if (p_ts) p_ts[bgm_idx / 8 + 180] |= (uint8_t)(1u << (bgm_idx & 7));
        return;
    }
    if (bgm_idx < 40 + 64) {
        int bit = bgm_idx - 40;
        if (g_save_cs_ready) EnterCriticalSection(&g_save_cs);
        g_ext_bgm_unlock_bits[bit >> 3] |= (uint8_t)(1u << (bit & 7));
        if (g_save_cs_ready) LeaveCriticalSection(&g_save_cs);
    }
}

/* Normalize save.dat Challenge leaderboard empty slots (+0x2BF6, 50 x 4B):
 *   - 3-ISO (g_mh_enabled=1): upgrade vanilla empty sentinel 41 -> 42 so Meng Huo (cid=41)
 *     is never misidentified as an empty Challenge record.
 *   - 2-ISO / EnableMengHuo=0 (g_mh_enabled=0): downgrade 3-ISO empty sentinel 42 -> 41
 *     for lossless bidirectional 2-ISO <-> 3-ISO save migration. */
static void normalize_challenge_leaderboard_empty_slots(uint8_t *p_ts) {
    if (!p_ts || !sm5_exe_has_cap(SM5_CAP_CONTENT_B3)) return;
    if (!g_mh_enabled) {
        /* Note: real Meng Huo records (score > 0, officer_id == 41) are preserved untouched;
         * vanilla 41-officer Challenge UI treats officer_id == 41 as an empty/skipped slot
         * (zero OOB risk), keeping Meng Huo scores lossless on 3-ISO -> 2-ISO -> 3-ISO round-trips. */
        int fixed = 0;
        for (int i = 0; i < 50; i++) {
            uint8_t *e = p_ts + 0x2BF6u + (size_t)i * 4u;
            uint16_t score = 0u;
            memcpy(&score, e, sizeof(score));
            if (score == 0u && e[2] == 42u) {
                e[2] = 41u;
                fixed++;
            }
        }
        if (fixed > 0) {
            SM5_LOGD("ui_save", "ui_save: downgraded %d challenge leaderboard empty slots (42->41)", fixed);
        }
        return;
    }
    int fixed = 0;
    for (int i = 0; i < 50; i++) {
        uint8_t *e = p_ts + 0x2BF6u + (size_t)i * 4u;
        if (*(const uint16_t *)e == 0u && e[2] == 41u) {
            e[2] = 42u;
            fixed++;
        }
    }
    if (fixed > 0) {
        SM5_LOGD("ui_save",  "ui_save: normalized %d legacy challenge leaderboard empty slots (41->42)", fixed);
    }
}

/* Normalize save.dat MidSave empty officer sentinels (+0x2CC0..+0x33CB8):
 * Exhaustive call-tree audit of GG_SaveTableSet_Ctor_R157 (0x0060FA20, 60 funcs) proves
 * vanilla 41-officer save.dat stores 41 (0x29) in exactly three MidSave GameData fields:
 *   - +0x334C (GameData+0x68C / BattleResultStats+0x4B8): newly unlocked officer sentinel
 *     (initialized by 0x0042CC45 before battle; never populated until CResultRoutine victory)
 *   - +0x335C (GameData+0x69C / gd[423]): 1P officer_id (41 when no active midsave)
 *   - +0x3360 (GameData+0x6A0 / gd[424]): 2P officer_id (41 when no active midsave OR legacy 1P midsave)
 * Disambiguation against real M7 Meng Huo (cid=41) midsaves is 100% exact via two independent invariants:
 *   1. +0x33CB8 (b_has_midsave): 0 = no active midsave, 1 = active midsave
 *   2. +0x3358 (gd[422] = n_player_count: 1 for 1P, 2 for 2P) & +0x3380 (StageRuntime[0] bit 0 = 2P flag)
 * Real 1P Meng Huo midsave (has_ms=1, nplay=1, gd[423]=41) and real 2P Meng Huo midsave
 * (has_ms=1, nplay=2, sr0&1=1, gd[424]=41) are preserved untouched when g_mh_enabled=1;
 * when g_mh_enabled=0 (2-ISO or EnableMengHuo=0), empty 42 sentinels are downgraded 42->41
 * and any active cid=41 Meng Huo midsave is safely cleared so 41-officer mode never crashes. */
static void normalize_legacy_midsave_sentinels(uint8_t *p_ts) {
    if (!p_ts || !sm5_exe_has_cap(SM5_CAP_CONTENT_B3)) return;
    const sm5_content_offsets_t *co = &cnt_exe_profile()->content_offs;
    uint32_t  has_off  = co->midsave_has_flag_off ? co->midsave_has_flag_off : 0x33CB8u;
    uint8_t   has_ms   = p_ts[has_off];
    uint32_t *p_unlock = (uint32_t *)(p_ts + 0x334Cu);
    uint32_t *p_nplay  = (uint32_t *)(p_ts + 0x3358u);
    uint32_t *p_p1_id  = (uint32_t *)(p_ts + 0x335Cu);
    uint32_t *p_p2_id  = (uint32_t *)(p_ts + 0x3360u);
    uint32_t  sr0      = *(const uint32_t *)(p_ts + 0x3380u);
    int fixed = 0;

    if (!g_mh_enabled) {
        if (*p_unlock == 42u) {
            *p_unlock = 41u;
            fixed++;
        }
        if (!has_ms) {
            if (*p_p1_id == 42u) { *p_p1_id = 41u; fixed++; }
            if (*p_p2_id == 42u) { *p_p2_id = 41u; fixed++; }
        } else {
            int p1_is_mh = (*p_p1_id == 41u && *p_nplay > 0u);
            int p2_is_mh = (*p_p2_id == 41u && (*p_nplay >= 2u || (sr0 & 1u) != 0u));
            if (p1_is_mh || p2_is_mh) {
                p_ts[has_off] = 0u;
                *p_p1_id = 41u;
                *p_p2_id = 41u;
                SM5_LOGI("ui_save", "ui_save: cleared active Meng Huo (cid=41) midsave in 41-officer mode (nplay=%u sr0=0x%X)",
                         (unsigned)*p_nplay, (unsigned)sr0);
                return;
            }
            if (*p_p1_id == 42u) { *p_p1_id = 41u; fixed++; }
            if (*p_p2_id == 42u) { *p_p2_id = 41u; fixed++; }
        }
        if (fixed > 0) {
            SM5_LOGD("ui_save", "ui_save: downgraded %d midsave empty officer sentinel(s) (42->41; has_ms=%u nplay=%u sr0=0x%X)",
                     fixed, (unsigned)has_ms, (unsigned)*p_nplay, (unsigned)sr0);
        }
        return;
    }

    if (*p_unlock == 41u) {
        *p_unlock = 42u;
        fixed++;
    }
    if (!has_ms) {
        if (*p_p1_id == 41u) { *p_p1_id = 42u; fixed++; }
        if (*p_p2_id == 41u) { *p_p2_id = 42u; fixed++; }
    } else {
        if (*p_p1_id == 41u && *p_nplay == 0u) {
            *p_p1_id = 42u;
            fixed++;
        }
        if (*p_p2_id == 41u && (*p_nplay < 2u || (sr0 & 1u) == 0u)) {
            *p_p2_id = 42u;
            fixed++;
        }
    }
    if (fixed > 0) {
        SM5_LOGD("ui_save",  "ui_save: normalized %d legacy midsave empty officer sentinel(s) (41->42; has_ms=%u nplay=%u sr0=0x%X)",
                  fixed, (unsigned)has_ms, (unsigned)*p_nplay, (unsigned)sr0);
    }
}

/* Sync g_sm5_ext_officer_saves[0..40] <-> stock SaveSingleton (0x781B08) & TableSet (0x7B5A98) */
static void sync_ext_officers_to_stock_buffers(void) {
    if (!g_sm5_ext_officer_saves_active) return;
    typedef uint8_t * (__cdecl *fn_get_t)(void);
    uint8_t *p_ss = ((fn_get_t)g_va.ui_save.fn_save_singleton_get)();
    uint8_t *p_ts = ((fn_get_t)g_va.ui.fn_tableset_get)();
    const size_t bytes41 = 41u * sizeof(content_officer_save_t); /* 6,888 B */
    if (g_save_cs_ready) EnterCriticalSection(&g_save_cs);
    if (p_ss) memcpy(p_ss + 0xB58u, &g_sm5_ext_officer_saves[0], bytes41);
    if (p_ts) memcpy(p_ts + 0xB58u, &g_sm5_ext_officer_saves[0], bytes41);
    if (g_save_cs_ready) LeaveCriticalSection(&g_save_cs);
}

static void sync_stock_buffer_to_ext_officers(uint8_t *p_src_ts) {
    if (!p_src_ts || !g_mh_enabled || !sm5_exe_has_cap(SM5_CAP_CONTENT_B3)) return;
    const size_t bytes41 = 41u * sizeof(content_officer_save_t);
    if (g_save_cs_ready) EnterCriticalSection(&g_save_cs);
    memcpy(&g_sm5_ext_officer_saves[0], p_src_ts + 0xB58u, bytes41);
    if (g_sm5_ext_officer_saves[41].officer_id != 41u) {
        content_save_init_menghuo_default(&g_sm5_ext_officer_saves[41]);
    }
    if (g_save_cs_ready) LeaveCriticalSection(&g_save_cs);
}

/* Wrappers for RG_Save_WriteAndFlush (0x403207) and RG_Save_Read (0x403224, 0x403241) */
static int __cdecl port_save_write_wrapper(void) {
    typedef int (__cdecl *fn_t)(void);
    /* Flush live g_sm5_ext_officer_saves[0..40] into 0x781B08 (+0x7B5A98) right before WriteFile */
    sync_ext_officers_to_stock_buffers();
    int rc = ((fn_t)g_orig_save_write)();
    if (rc == 0) {
        ext_save_write_to_disk();
    }
    return rc;
}

static int __cdecl port_save_read1_wrapper(void) {
    typedef int (__cdecl *fn_t)(void);
    typedef uint8_t * (__cdecl *fn_ss_t)(void);
    int rc = ((fn_t)g_orig_save_read1)();
    if (rc == 0) {
        uint8_t *p_ss = ((fn_ss_t)g_va.ui_save.fn_save_singleton_get)();
        ext_save_load_from_disk();
        apply_sp_starter_unlocks_to_tableset(p_ss);
        normalize_challenge_leaderboard_empty_slots(p_ss);
        normalize_legacy_midsave_sentinels(p_ss);
        sync_stock_buffer_to_ext_officers(p_ss);
    }
    return rc;
}

static int __cdecl port_save_read2_wrapper(void) {
    typedef int (__cdecl *fn_t)(void);
    typedef uint8_t * (__cdecl *fn_ss_t)(void);
    int rc = ((fn_t)g_orig_save_read2)();
    if (rc == 0) {
        uint8_t *p_ss = ((fn_ss_t)g_va.ui_save.fn_save_singleton_get)();
        ext_save_load_from_disk();
        apply_sp_starter_unlocks_to_tableset(p_ss);
        normalize_challenge_leaderboard_empty_slots(p_ss);
        normalize_legacy_midsave_sentinels(p_ss);
        sync_stock_buffer_to_ext_officers(p_ss);
    }
    return rc;
}

void __cdecl port_save_post_init_officers_c(uint8_t *p_ts) {
    apply_sp_starter_unlocks_to_tableset(p_ts);
    normalize_challenge_leaderboard_empty_slots(p_ts);
    normalize_legacy_midsave_sentinels(p_ts);
    /* Dual-instance safety guard (M7-G14): GG_SaveTableSet_Ctor_R157 constructs BOTH
     * main 0x007B5A98 AND async worker copy 0x00781B08. Only sync g_sm5_ext_officer_saves
     * for the main singleton 0x007B5A98 so async worker init never resets live officer data! */
    if (p_ts != (uint8_t *)(uintptr_t)g_va.ui_save.dat_tableset_main) {
        return;
    }
    if (g_save_cs_ready) {
        EnterCriticalSection(&g_save_cs);
        memcpy(&g_sm5_ext_officer_saves[0], p_ts + 0xB58u, 41u * sizeof(content_officer_save_t));
        for (uint32_t i = 0; i < 8u; i++) {
            init_empty_extra_officer(&g_sm5_ext_officer_saves[41u + i], 41u + i);
        }
        content_save_init_menghuo_default(&g_sm5_ext_officer_saves[41]);
        g_ext_save_flags |= PORT_EXT_SAVE_FLAG_MENGHUO_INITED;
        LeaveCriticalSection(&g_save_cs);
    } else {
        memcpy(&g_sm5_ext_officer_saves[0], p_ts + 0xB58u, 41u * sizeof(content_officer_save_t));
        content_save_init_menghuo_default(&g_sm5_ext_officer_saves[41]);
    }
}

void content_save_activate_ext_officer_table(void) {
    typedef uint8_t * (__cdecl *fn_ts_t)(void);
    uint8_t *p_ts = ((fn_ts_t)g_va.ui.fn_tableset_get)();
    if (p_ts) {
        normalize_challenge_leaderboard_empty_slots(p_ts);
        normalize_legacy_midsave_sentinels(p_ts);
        sync_stock_buffer_to_ext_officers(p_ts);
    }
    g_sm5_ext_officer_saves_active = 1;
    SM5_LOGD("ui_save",  "ui_save: unified g_sm5_ext_officer_saves[49] active @ %p (reloc_delta=0x%08X)",
              (void *)g_sm5_ext_officer_saves,
              (unsigned)((uintptr_t)g_sm5_ext_officer_saves - (uintptr_t)g_va.ui_save.dat_tableset_main));
}

content_officer_save_t *content_save_get_officer_ptr(void *p_tableset, int cid) {
    if (cid >= 0 && cid < 41) {
        if (g_sm5_ext_officer_saves_active &&
            (!p_tableset || p_tableset == (void *)(uintptr_t)g_va.ui_save.dat_tableset_main)) {
            return &g_sm5_ext_officer_saves[cid];
        }
        if (!p_tableset) {
            typedef void * (__cdecl *fn_ts_t)(void);
            p_tableset = ((fn_ts_t)g_va.ui.fn_tableset_get)();
        }
        return p_tableset ? (content_officer_save_t *)((uint8_t *)p_tableset + 0xB58u + (size_t)cid * 0xA8u) : NULL;
    }
    if (cid >= 41 && cid < 49) {
        if (cid == 41 && g_sm5_ext_officer_saves[41].officer_id != 41u) {
            content_save_init_menghuo_default(&g_sm5_ext_officer_saves[41]);
        }
        return &g_sm5_ext_officer_saves[cid];
    }
    if (g_sm5_ext_officer_saves_active) {
        return &g_sm5_ext_officer_saves[0];
    }
    if (!p_tableset) {
        typedef void * (__cdecl *fn_ts_t)(void);
        p_tableset = ((fn_ts_t)g_va.ui.fn_tableset_get)();
    }
    return p_tableset ? (content_officer_save_t *)((uint8_t *)p_tableset + 0xB58u) : NULL;
}

void content_save_flush_sidecar(void) {
    ext_save_write_to_disk();
}

/* ============================================================================
 * M-H16: Virtual btlNN_t.lzp Pack Wrapper @ 0x00572EA2
 * ============================================================================ */

static void * __cdecl port_mh16_load_btl_pack_wrapper(int ui_entry_key) {
    typedef void * (__cdecl *fn_load_ui_t)(int);
    int btl_base = (int)sm5_exe_remap_tw_entry_id(89u);
    int mapped = ui_entry_key;
    /* Stock btl00..23_*.lzp are keys [btl_base..btl_base+23] (TW: 89..112, EN: 90..113).
     * Extended btl slots ebp 24..35 arrive as keys [btl_base+24..btl_base+35] -> VID 2240..2251. */
    if (ui_entry_key >= btl_base + 24) {
        mapped = PORT_BTL_VID_BASE + (ui_entry_key - (btl_base + 24));
        SM5_LOGD("ui_save",  "ui_save: M-H16 load btl slot=%d -> VID %d",
                  ui_entry_key - btl_base, mapped);
    }
    return ((fn_load_ui_t)g_orig_load_ui_pack)(mapped);
}

/* ============================================================================
 * M-T11: CSnSelRoutine BuildTable Post-Hook (builds external 36x4 matrix)
 * ============================================================================ */

static void snsel_add_scenario(uint8_t *p_snsel, int32_t scen_id, int32_t prev_scen_id) {
    int32_t bgroup = (g_bgroup_resolver ? g_bgroup_resolver(scen_id) : -1);
    int32_t n_groups = *(int32_t *)(p_snsel + 40);
    int32_t g_idx = 0;

    while (g_idx < n_groups) {
        if (g_snsel_group_ids[g_idx] == bgroup) break;
        g_idx++;
    }
    if (g_idx == n_groups) {
        if ((uint32_t)n_groups >= PORT_SNSEL_MAX_GROUPS) return;
        g_snsel_group_ids[g_idx] = bgroup;
        g_snsel_group_count[g_idx] = 0;
        *(int32_t *)(p_snsel + 40) = n_groups + 1;
    }

    int32_t m_idx = g_snsel_group_count[g_idx];
    if ((uint32_t)m_idx >= PORT_SNSEL_MAX_MEMBERS) return;

    g_snsel_group_members[g_idx][m_idx] = scen_id;
    g_snsel_group_count[g_idx] = m_idx + 1;

    if (scen_id == prev_scen_id) {
        *(int32_t *)(p_snsel + 524) = g_idx;
    }
}

void __cdecl port_snsel_build_table_post_c(uint8_t *p_snsel) {
    typedef uint8_t * (__cdecl *fn_ts_t)(void);
    uint8_t *p_ts = ((fn_ts_t)g_va.ui.fn_tableset_get)();
    if (!p_snsel || !p_ts) return;

    int32_t prev_scen = 0;
    int32_t **pp_sel = (int32_t **)(p_snsel + 12);
    if (pp_sel && *pp_sel) {
        prev_scen = **pp_sel;
    }

    for (uint32_t g = 0; g < PORT_SNSEL_MAX_GROUPS; g++) {
        g_snsel_group_count[g] = 0;
        g_snsel_group_ids[g]   = (int32_t)PORT_SNSEL_SENTINEL_GRP;
        for (uint32_t m = 0; m < PORT_SNSEL_MAX_MEMBERS; m++) {
            g_snsel_group_members[g][m] = (int32_t)PORT_SNSEL_SENTINEL_SCN;
        }
    }

    *(int32_t *)(p_snsel + 40)  = 0; /* n_group_count */
    *(int32_t *)(p_snsel + 524) = 0; /* n_current_group */
    *(int32_t *)(p_snsel + 528) = 0; /* n_member_cursor */

    /* Populate in exact official PS2 Special Free Mode chronological & faction order */
    uint8_t sp_unlocked[13];
    if (g_save_cs_ready) EnterCriticalSection(&g_save_cs);
    for (int32_t k = 0; k < 13; k++) {
        int32_t sid = 50 + k;
        sp_unlocked[k] = (is_special_scen_enabled_for_freemode(sid) &&
                          (g_cfg_freemode_unlock_all_sp ||
                           g_sm5_ext_stage_records[sid - 45].unlocked != 0)) ? 1u : 0u;
    }
    if (g_save_cs_ready) LeaveCriticalSection(&g_save_cs);

    int32_t sp_added = 0;
    for (uint32_t i = 0; i < 58u; i++) {
        int32_t j = k_ps2_freemode_scen_order[i];
        if (j <= 44) {
            if (p_ts[20 * j + 9808] != 0) {
                snsel_add_scenario(p_snsel, j, prev_scen);
            }
        } else if (j >= 50 && j <= 62) {
            if (sp_unlocked[j - 50]) {
                snsel_add_scenario(p_snsel, j, prev_scen);
                sp_added++;
            }
        }
    }

    /* M4: Rebuild Free Mode difficulty unlock list (0=Easy, 1=Normal, 2=Hard, 3=Master, 4=Chaos)
     * across all 23 Musou slots (0..16 vanilla + 17..22 SP sidecar) so clearing any SP Musou
     * unlocks Master and contributes to Chaos! */
    if (content_musou_is_active() && g_va.musou.fn_char_get_faction4) {
        typedef int (__cdecl *fn_fac4_t)(int);
        fn_fac4_t fn_fac4 = (fn_fac4_t)g_va.musou.fn_char_get_faction4;
        int any_cleared = 0;
        int fac_mask = 0;
        for (int slot = 0; slot < 23; slot++) {
            if (content_save_is_musou_cleared(slot)) {
                any_cleared = 1;
                int f = fn_fac4(content_musou_slot_to_char(slot));
                if (f >= 0 && f < 4) fac_mask |= (1 << f);
            }
        }
        int32_t *diffs = (int32_t *)(p_snsel + 504);
        int32_t n_diff = 0;
        diffs[n_diff++] = 0;
        diffs[n_diff++] = 1;
        diffs[n_diff++] = 2;
        if (any_cleared) diffs[n_diff++] = 3;
        if (fac_mask == 0x0F) diffs[n_diff++] = 4;
        *(int32_t *)(p_snsel + 120) = n_diff;
    }

    InterlockedIncrement(&g_stat_snsel_builds);
    SM5_LOGD("ui_save",  "ui_save: CSnSel BuildTable (PS2 order) -> groups=%d (sp_scenarios=%d, cur_grp=%d, prev_scen=%d)",
              (int)*(int32_t *)(p_snsel + 40), (int)sp_added,
              (int)*(int32_t *)(p_snsel + 524), (int)prev_scen);
}

/* ============================================================================
 * Extended Big5 Font Lookup & Tex[1] Glyph Quad Emitters (0 _hdmod conflict)
 * ============================================================================ */

uint32_t __cdecl port_font_find_big5_c(uint32_t big5_code, const uint8_t *p_ctx) {
    const uint16_t code = (uint16_t)big5_code;
    const uint16_t *stock_tbl = (const uint16_t *)g_va.ui_save.dat_font_big5_tbl;

    /* 1. Fast path: stock PC 2,916 Big5 codes [0xA140..0xFA43] -> glyph 0..2915 on tex[0] */
    if (code >= 0xA140u && code <= 0xFA43u) {
        int32_t lo = 0, hi = 2915;
        while (lo <= hi) {
            int32_t mid = (lo + hi) >> 1;
            uint16_t v = stock_tbl[mid];
            if (code == v) return (uint32_t)mid;
            if (code < v) hi = mid - 1;
            else lo = mid + 1;
        }
    }

    /* 2. Supplementary PS2 Special Big5 table -> glyph 4096..4096+99 on font_t tex[1] */
    {
        int32_t lo = 0, hi = (int32_t)PORT_FONT_EXT_COUNT - 1;
        while (lo <= hi) {
            int32_t mid = (lo + hi) >> 1;
            uint16_t v = k_ext_big5_codes[mid];
            if (code == v) return PORT_FONT_EXT_BASE + (uint32_t)mid;
            if (code < v) hi = mid - 1;
            else lo = mid + 1;
        }
    }

    return p_ctx ? (uint32_t)(*(const uint16_t *)(p_ctx + 0x54)) : 0u;
}

static uint32_t resolve_ext_font_tex1_sampler(const int32_t *p_ctx, int *out_has_tex1) {
    /* RSG_UiTextContext_R+0x00 = p_font_tex_context (CDX9TexContext):
     *   +0x08 = n_sampler_count, +0x10 = a_samplers[n] */
    const uint8_t *p_tex_ctx = (const uint8_t *)(uintptr_t)p_ctx[0];
    if (p_tex_ctx) {
        int32_t cnt = *(const int32_t *)(p_tex_ctx + 8);
        const uint32_t *samplers = *(const uint32_t *const *)(p_tex_ctx + 16);
        if (cnt >= 2 && samplers && samplers[1] != 0u) {
            *out_has_tex1 = 1;
            return samplers[1];
        }
    }
    *out_has_tex1 = 0;
    return (uint32_t)p_ctx[1];
}

void * __cdecl port_font_emit_ext_quad52_c(const int32_t *p_ctx, int32_t *p_dest, uint32_t glyph_idx) {
    const float *fctx = (const float *)p_ctx;
    float *fdest = (float *)p_dest;
    int has_tex1 = 0;
    uint32_t tex_slot = resolve_ext_font_tex1_sampler(p_ctx, &has_tex1);
    float u0, v0, u1, v1;
    if (has_tex1 && glyph_idx >= PORT_FONT_EXT_BASE &&
        glyph_idx < PORT_FONT_EXT_BASE + PORT_FONT_EXT_COUNT) {
        uint32_t k = glyph_idx - PORT_FONT_EXT_BASE;
        u0 = (float)(k & 15u) * 0.0625f;
        v0 = (float)(k >> 4)  * 0.0625f;
        u1 = u0 + 0.0625f;
        v1 = v0 + 0.0625f;
    } else {
        /* Fallback to space cell (0,0) on stock tex[0] if font_t tex[1] absent */
        u0 = 0.0f; v0 = 0.0f; u1 = 0.015625f; v1 = 0.015625f;
    }

    p_dest[2]  = (int32_t)tex_slot;
    fdest[3]   = u0;
    fdest[4]   = v0;
    fdest[5]   = u1;
    fdest[6]   = v1;
    fdest[8]   = fctx[4];
    fdest[9]   = fctx[5];
    fdest[10]  = (float)((double)fctx[4] + (double)fctx[8]);
    fdest[11]  = (float)((double)fctx[5] + (double)fctx[9]);
    {
        float alpha = fctx[15];
        if (alpha == 1.0f) {
            alpha = (float)((double)alpha - 0.0001);
        }
        fdest[12] = alpha;
    }
    p_dest[7] = (int32_t)((const uint32_t *)g_va.ui_save.dat_font_color_tbl)[p_ctx[17]];
    p_dest[1] = (int32_t)(((uint32_t)p_dest[1] & ~0x0F000000u) |
                          (((uint32_t)p_ctx[18] << 24) & 0x0F000000u));
    return (void *)(p_dest + 13);
}

void * __cdecl port_font_emit_ext_quad96_c(const int32_t *p_ctx, int32_t *p_dest, uint32_t glyph_idx) {
    const float *fctx = (const float *)p_ctx;
    float *fdest = (float *)p_dest;
    int has_tex1 = 0;
    uint32_t tex_slot = resolve_ext_font_tex1_sampler(p_ctx, &has_tex1);
    float u0, v0, u1, v1;
    if (has_tex1 && glyph_idx >= PORT_FONT_EXT_BASE &&
        glyph_idx < PORT_FONT_EXT_BASE + PORT_FONT_EXT_COUNT) {
        uint32_t k = glyph_idx - PORT_FONT_EXT_BASE;
        u0 = (float)(k & 15u) * 0.0625f;
        v0 = (float)(k >> 4)  * 0.0625f;
        u1 = u0 + 0.0625f;
        v1 = v0 + 0.0625f;
    } else {
        u0 = 0.0f; v0 = 0.0f; u1 = 0.015625f; v1 = 0.015625f;
    }

    float x0 = fctx[4], y0 = fctx[5];
    float x1 = (float)((double)x0 + (double)fctx[8]);
    float y1 = (float)((double)y0 + (double)fctx[9]);
    int32_t color = (int32_t)((const uint32_t *)g_va.ui_save.dat_font_color_tbl)[p_ctx[17]];

    p_dest[2]  = (int32_t)tex_slot;
    fdest[3]   = u0; fdest[4]  = v0;
    fdest[5]   = u1; fdest[6]  = v0;
    fdest[7]   = u0; fdest[8]  = v1;
    fdest[9]   = u1; fdest[10] = v1;
    p_dest[11] = color; p_dest[12] = color; p_dest[13] = color; p_dest[14] = color;
    fdest[15]  = x0; fdest[16] = y0;
    fdest[17]  = x1; fdest[18] = y0;
    fdest[19]  = x0; fdest[20] = y1;
    fdest[21]  = x1; fdest[22] = y1;
    fdest[23]  = fctx[15];
    p_dest[1]  = (int32_t)(((uint32_t)p_dest[1] & ~0x0F000000u) |
                           (((uint32_t)p_ctx[18] << 24) & 0x0F000000u));
    return (void *)(p_dest + 24);
}

/* ============================================================================
 * Inline Intel-syntax x86 Stubs for CSnSelRoutine & KsgTableSet+0x2640
 * ============================================================================ */

extern void stub_snsel_build_table_wrap(void);
extern void stub_save_init_officers_wrap(void);
extern void stub_snsel_5ba967(void);
extern void stub_snsel_5baacc(void);
extern void stub_snsel_5babed(void);
extern void stub_snsel_5babed_en(void);
extern void stub_snsel_5bac53(void);
extern void stub_snsel_5bac53_en(void);
extern void stub_snsel_5bade0(void);
extern void stub_snsel_5bade0_en(void);
extern void stub_snsel_5badf6(void);
extern void stub_snsel_5badf6_en(void);
extern void stub_snsel_5bae9b(void);
extern void stub_snsel_5bb0d0(void);
extern void stub_save_5bb333(void);
extern void stub_snsel_5bc035(void);
extern void stub_save_5bc779(void);
extern void stub_snsel_5bcdbd(void);
extern void stub_snsel_5bcdbd_en(void);
extern void stub_snsel_5bcf70(void);
extern void stub_station_title_dispatch(void);
extern void detour_font_find_big5(void);
extern void detour_font_emit_quad52(void);
extern void detour_font_emit_quad96(void);

__asm__(
".text\n"

/* Wrapper for call 0x60FCC0 @ 0x60FB46 (GG_SaveTableSet_Ctor_R157): esi = p_table_set */
".globl _stub_save_init_officers_wrap\n"
"_stub_save_init_officers_wrap:\n"
"    call dword ptr [_g_orig_init_officers]\n"
"    push eax\n"
"    push ecx\n"
"    push edx\n"
"    push esi\n"
"    call _port_save_post_init_officers_c\n"
"    add  esp, 4\n"
"    pop  edx\n"
"    pop  ecx\n"
"    pop  eax\n"
"    ret\n"

/* Wrapper for call 0x5BA7A0 @ 0x5BA377: esi = p_snsel (callee-saved, preserved!) */
".globl _stub_snsel_build_table_wrap\n"
"_stub_snsel_build_table_wrap:\n"
"    call dword ptr [_g_orig_build_table]\n"
"    push eax\n"
"    push ecx\n"
"    push edx\n"
"    push esi\n"
"    call _port_snsel_build_table_post_c\n"
"    add  esp, 4\n"
"    pop  edx\n"
"    pop  ecx\n"
"    pop  eax\n"
"    ret\n"

/* 0x5BA967 (10B): mov eax, [ebx+20Ch]; mov eax, g_snsel_group_ids[eax] */
".globl _stub_snsel_5ba967\n"
"_stub_snsel_5ba967:\n"
"    mov  eax, dword ptr [ebx + 0x20C]\n"
"    mov  eax, dword ptr [_g_snsel_group_ids + eax*4]\n"
"    ret\n"

/* 0x5BAACC (10B): mov ecx, [ebx+20Ch]; mov ecx, g_snsel_group_count[ecx] */
".globl _stub_snsel_5baacc\n"
"_stub_snsel_5baacc:\n"
"    mov  ecx, dword ptr [ebx + 0x20C]\n"
"    mov  ecx, dword ptr [_g_snsel_group_count + ecx*4]\n"
"    ret\n"

/* 0x5BABED (10B): TW mov eax,[ebx+20Ch]; mov edx,g_snsel_group_ids[eax] */
".globl _stub_snsel_5babed\n"
"_stub_snsel_5babed:\n"
"    mov  eax, dword ptr [ebx + 0x20C]\n"
"    mov  edx, dword ptr [_g_snsel_group_ids + eax*4]\n"
"    ret\n"

/* EN 0x5B9EBE (10B): mov edx,[ebx+20Ch]; mov edx,g_snsel_group_ids[edx] (preserves eax!) */
".globl _stub_snsel_5babed_en\n"
"_stub_snsel_5babed_en:\n"
"    mov  edx, dword ptr [ebx + 0x20C]\n"
"    mov  edx, dword ptr [_g_snsel_group_ids + edx*4]\n"
"    ret\n"

/* 0x5BAC53 (10B): TW mov edx,[ebx+20Ch]; mov edx,g_snsel_group_ids[edx] */
".globl _stub_snsel_5bac53\n"
"_stub_snsel_5bac53:\n"
"    mov  edx, dword ptr [ebx + 0x20C]\n"
"    mov  edx, dword ptr [_g_snsel_group_ids + edx*4]\n"
"    ret\n"

/* EN 0x5B9F24 (10B): mov ecx,[ebx+20Ch]; mov edx,g_snsel_group_ids[ecx] */
".globl _stub_snsel_5bac53_en\n"
"_stub_snsel_5bac53_en:\n"
"    mov  ecx, dword ptr [ebx + 0x20C]\n"
"    mov  edx, dword ptr [_g_snsel_group_ids + ecx*4]\n"
"    ret\n"

/* 0x5BADE0 (10B): TW mov ecx,[edi+20Ch]; mov esi,g_snsel_group_count[ecx] */
".globl _stub_snsel_5bade0\n"
"_stub_snsel_5bade0:\n"
"    mov  ecx, dword ptr [edi + 0x20C]\n"
"    mov  esi, dword ptr [_g_snsel_group_count + ecx*4]\n"
"    ret\n"

/* EN 0x5BA0B5 (10B): mov edx,[edi+20Ch]; mov esi,g_snsel_group_count[edx] */
".globl _stub_snsel_5bade0_en\n"
"_stub_snsel_5bade0_en:\n"
"    mov  edx, dword ptr [edi + 0x20C]\n"
"    mov  esi, dword ptr [_g_snsel_group_count + edx*4]\n"
"    ret\n"

/* 0x5BADF6 (10B): TW mov edx,[edi+20Ch]; mov eax,g_snsel_group_count[edx] */
".globl _stub_snsel_5badf6\n"
"_stub_snsel_5badf6:\n"
"    mov  edx, dword ptr [edi + 0x20C]\n"
"    mov  eax, dword ptr [_g_snsel_group_count + edx*4]\n"
"    ret\n"

/* EN 0x5BA0CB (10B): mov eax,[edi+20Ch]; mov ecx,g_snsel_group_count[eax] (outputs to ecx!) */
".globl _stub_snsel_5badf6_en\n"
"_stub_snsel_5badf6_en:\n"
"    mov  eax, dword ptr [edi + 0x20C]\n"
"    mov  ecx, dword ptr [_g_snsel_group_count + eax*4]\n"
"    ret\n"

/* 0x5BAE9B (23B): cleared flag test for UpdateStageSelect.
 * In: eax = p_table_set, esi = n_scenario_id, bl = 0.
 * Out: ZF = (cleared == 0) for following 0x5BAEB2/0x5BAEBC setnz dl! */
".globl _stub_snsel_5bae9b\n"
"_stub_snsel_5bae9b:\n"
"    test esi, esi\n"
"    js   .L_5bae9b_zero\n"
"    cmp  esi, 44\n"
"    jle  .L_5bae9b_stock\n"
"    cmp  esi, 108\n"
"    jg   .L_5bae9b_zero\n"
"    lea  ecx, [esi - 45]\n"
"    lea  ecx, [ecx + ecx*4]\n"
"    cmp  byte ptr [_g_sm5_ext_stage_records + ecx*4 + 12], bl\n"
"    ret\n"
".L_5bae9b_zero:\n"
"    xor  ecx, ecx\n"
"    cmp  byte ptr [eax + 0x264C], bl\n"
"    ret\n"
".L_5bae9b_stock:\n"
"    lea  ecx, [esi + esi*4]\n"
"    cmp  byte ptr [eax + ecx*4 + 0x264C], bl\n"
"    ret\n"

/* LayoutBattleTitleBanner (15B inline hook).
 * In: eax = battle_group_id, edx = p_snsel->tex_pack_10, esi = pPrim.
 * Routes 24..28 to snsel_t.lzp tex[29] (512x512 2x HD 1x5 upright sheet), leaving stock tex[20] untouched! */
".globl _stub_snsel_5bb0d0\n"
"_stub_snsel_5bb0d0:\n"
"    cmp  eax, 24\n"
"    jb   .L_5bb0d0_stock\n"
"    cmp  eax, 28\n"
"    ja   .L_5bb0d0_stock\n"
"    test edx, edx\n"
"    jz   .L_5bb0d0_stock\n"
"    cmp  dword ptr [edx + 8], 30\n"
"    jb   .L_5bb0d0_stock\n"
"    sub  eax, 24\n"
"    push eax\n"
"    push 5\n"
"    push 1\n"
"    mov  ecx, offset _k_snsel_tex29_rect\n"
"    call dword ptr [_g_uis_fn_coord_xform]\n"
"    ret\n"
".L_5bb0d0_stock:\n"
"    cmp  eax, 19\n"
"    jb   1f\n"
"    xor  eax, eax\n"
"1:\n"
"    push eax\n"
"    push 19\n"
"    push 1\n"
"    mov  ecx, dword ptr [_g_uis_dat_snsel_rect]\n"
"    call dword ptr [_g_uis_fn_coord_xform]\n"
"    ret\n"

/* 0x5BB333 (18B): LayoutObjectiveIconQuads record lookup.
 * In: eax = p_table_set, ecx = n_stage_index (0..108).
 * Out: edi = p_stage_record, ZF = (cleared == 0) for 0x5BB345 setnz! */
".globl _stub_save_5bb333\n"
"_stub_save_5bb333:\n"
"    cmp  ecx, 44\n"
"    ja   .L_5bb333_ext\n"
"    lea  ecx, [ecx + ecx*4]\n"
"    lea  edi, [eax + ecx*4 + 0x2640]\n"
"    cmp  byte ptr [edi + 12], 0\n"
"    ret\n"
".L_5bb333_ext:\n"
"    sub  ecx, 45\n"
"    cmp  ecx, 64\n"
"    jb   1f\n"
"    mov  ecx, 63\n"
"1:\n"
"    lea  ecx, [ecx + ecx*4]\n"
"    lea  edi, [_g_sm5_ext_stage_records + ecx*4]\n"
"    cmp  byte ptr [edi + 12], 0\n"
"    ret\n"

/* 0x5BC035 (8B): mov ecx, g_snsel_group_count[eax]; mov eax, g_snsel_group_ids[eax] */
".globl _stub_snsel_5bc035\n"
"_stub_snsel_5bc035:\n"
"    mov  ecx, dword ptr [_g_snsel_group_count + eax*4]\n"
"    mov  eax, dword ptr [_g_snsel_group_ids + eax*4]\n"
"    ret\n"

/* 0x5BC779 (7B): DrawStageRecordPanel record lookup.
 * In: eax = p_table_set, ecx = 5 * scen_id (already multiplied at 0x5BC773!).
 * Out: edx = p_stage_record. */
".globl _stub_save_5bc779\n"
"_stub_save_5bc779:\n"
"    cmp  ecx, 225\n"        /* 45 * 5 */
"    jae  .L_5bc779_ext\n"
"    lea  edx, [eax + ecx*4 + 0x2640]\n"
"    ret\n"
".L_5bc779_ext:\n"
"    sub  ecx, 225\n"
"    cmp  ecx, 320\n"        /* 64 * 5 */
"    jb   1f\n"
"    mov  ecx, 315\n"
"1:\n"
"    lea  edx, [_g_sm5_ext_stage_records + ecx*4]\n"
"    ret\n"

/* 0x5BCDBD (7B): TW mov esi, [ebp+10h]; mov edx, g_snsel_group_ids[esi] */
".globl _stub_snsel_5bcdbd\n"
"_stub_snsel_5bcdbd:\n"
"    mov  esi, dword ptr [ebp + 0x10]\n"
"    mov  edx, dword ptr [_g_snsel_group_ids + esi*4]\n"
"    ret\n"

/* EN 0x5BC02E (7B): mov edi, [ebp+10h]; mov eax, g_snsel_group_ids[edi] */
".globl _stub_snsel_5bcdbd_en\n"
"_stub_snsel_5bcdbd_en:\n"
"    mov  edi, dword ptr [ebp + 0x10]\n"
"    mov  eax, dword ptr [_g_snsel_group_ids + edi*4]\n"
"    ret\n"

/* 0x5BCF70 (6B): cvtsi2ss xmm0, g_snsel_group_count[edx] */
".globl _stub_snsel_5bcf70\n"
"_stub_snsel_5bcf70:\n"
"    cvtsi2ss xmm0, dword ptr [_g_snsel_group_count + edx*4]\n"
"    ret\n"

/* Shared 5B call-site wrapper for all 3 station_t.lzp tex[33] p_src_33 (1x19) callers:
 *   - 0x005727E1 (RG_Ui_RowQuadXform19: Musou Save/Load)
 *   - 0x0057286D (RG_Ui_RowQuad328x48: Title CONTINUE panel!)
 *   - 0x005A30EE (RG_CamEnd_LayoutResultRows_S207: Campaign End results)
 * On entry: [esp+4]=1, [esp+8]=19, [esp+12]=bgroup, ecx=&p_src_33, edx=p_station_tex_pack, esi=pQuad.
 * Tail-jumps to 0x00567810 (which does ret 0Ch). Zero conflict with _hdmod tex[0..34]! */
".globl _stub_station_title_dispatch\n"
"_stub_station_title_dispatch:\n"
"    mov  eax, dword ptr [esp + 12]\n"
"    cmp  eax, 24\n"
"    jb   .L_st_stock\n"
"    cmp  eax, 28\n"
"    ja   .L_st_clamp\n"
"    test edx, edx\n"
"    jz   .L_st_clamp\n"
"    push ecx\n"
"    mov  ecx, dword ptr [_g_station_min_tex_cnt]\n"
"    cmp  dword ptr [edx + 8], ecx\n"
"    pop  ecx\n"
"    jb   .L_st_clamp\n"
"    sub  eax, 24\n"
"    mov  dword ptr [esp + 12], eax\n"
"    mov  dword ptr [esp + 8], 5\n"
"    mov  ecx, offset _g_station_title_rect\n"
"    jmp  .L_st_go\n"
".L_st_clamp:\n"
"    mov  dword ptr [esp + 12], 0\n"
"    jmp  .L_st_go\n"
".L_st_stock:\n"
"    cmp  eax, 19\n"
"    jb   .L_st_go\n"
"    mov  dword ptr [esp + 12], 0\n"
".L_st_go:\n"
"    jmp  dword ptr [_g_uis_fn_coord_xform]\n"

/* 0x00558590 detour: RG_UiTextContext_FindBig5GlyphIndex_R193 (ax=big5, [esp+4]=p_ctx, ret 4) */
".globl _detour_font_find_big5\n"
"_detour_font_find_big5:\n"
"    movzx eax, ax\n"
"    push dword ptr [esp + 4]\n"
"    push eax\n"
"    call _port_font_find_big5_c\n"
"    add  esp, 8\n"
"    ret  4\n"

/* Font quad emitter (52B/glyph) detour (ecx=p_ctx, [esp+4]=p_dest, [esp+8]=glyph_idx, ret 8) */
".globl _detour_font_emit_quad52\n"
"_detour_font_emit_quad52:\n"
"    cmp  dword ptr [esp + 8], 4096\n"
"    jae  .L_emit52_ext\n"
"    jmp  dword ptr [_g_tramp_emit_quad52]\n"
".L_emit52_ext:\n"
"    push dword ptr [esp + 8]\n"
"    push dword ptr [esp + 8]\n"
"    push ecx\n"
"    call _port_font_emit_ext_quad52_c\n"
"    add  esp, 12\n"
"    ret  8\n"

/* Font quad emitter (96B/glyph) detour (ecx=p_ctx, [esp+4]=p_dest, [esp+8]=glyph_idx, ret 8) */
".globl _detour_font_emit_quad96\n"
"_detour_font_emit_quad96:\n"
"    cmp  dword ptr [esp + 8], 4096\n"
"    jae  .L_emit96_ext\n"
"    jmp  dword ptr [_g_tramp_emit_quad96]\n"
".L_emit96_ext:\n"
"    push dword ptr [esp + 8]\n"
"    push dword ptr [esp + 8]\n"
"    push ecx\n"
"    call _port_font_emit_ext_quad96_c\n"
"    add  esp, 12\n"
"    ret  8\n"
);

/* ============================================================================
 * Public Installer & Diagnostics
 * ============================================================================ */

int content_ui_save_install(void) {
    InitializeCriticalSection(&g_save_cs);
    g_save_cs_ready = 1;
    resolve_ext_save_path();
    ext_save_load_from_disk();

    if (!g_cfg_enable) {
        SM5_LOGI("ui_save",  "ui_save: disabled via config (EnableUiSaveExt=0)");
        return 1;
    }

    /* Bind runtime VA mirrors & per-EXE offsets used by inline x86 stubs before installing any hook */
    const sm5_exe_profile_t *prof = cnt_exe_profile();
    const sm5_content_offsets_t *co = &prof->content_offs;
    uint32_t station_base = co->station_ext_tex_base ? co->station_ext_tex_base : 35u;
    uint32_t stock_mov    = prof->stock_movie_count ? prof->stock_movie_count : 192u;
    uint32_t off_max_st   = co->snsel_max_st_off  ? co->snsel_max_st_off  : 0x3C88u;
    uint32_t off_max_st2  = co->snsel_max_st2_off ? co->snsel_max_st2_off : 0x5218u;
    uint32_t off_max_sc   = co->snsel_max_sc_off  ? co->snsel_max_sc_off  : 0x7084u;

    g_station_title_rect[0] = (uint16_t)station_base;
    g_station_title_rect[1] = (uint16_t)station_base;
    g_station_min_tex_cnt   = station_base + 1u;

    g_uis_fn_coord_xform = (uint32_t)g_va.ui_save.fn_coord_xform_apply;
    g_uis_dat_snsel_rect = (uint32_t)g_va.ui_save.dat_snsel_title_rect;
    if (!g_uis_fn_coord_xform || !g_uis_dat_snsel_rect ||
        !g_va.ui_save.dat_preview_uv_19 || !g_va.ui_save.va_save_write_call ||
        !g_va.ui_save.va_snsel_build_call) {
        SM5_LOGW("ui_save", "skipping Free Mode UI & Sidecar Save (incomplete EXE profile VAs)");
        return 1;
    }

    /* 1. Initialize relocated preview UV table (0..18 stock, 19..23 hidden/dummy, 24..28 Special tex[24..28]) */
    memset(g_preview_uv_36, 0, sizeof(g_preview_uv_36));
    memcpy(g_preview_uv_36, (const void *)g_va.ui_save.dat_preview_uv_19, 19 * 16);
    for (uint16_t k = 19; k < 24; k++) {
        g_preview_uv_36[k][0] = 1; g_preview_uv_36[k][1] = 1;
        g_preview_uv_36[k][4] = 1024; g_preview_uv_36[k][5] = 416;
        g_preview_uv_36[k][6] = 1024; g_preview_uv_36[k][7] = 512;
    }
    for (uint16_t bg = 24; bg <= 28; bg++) {
        g_preview_uv_36[bg][0] = bg;   /* tex[24..28] in extended #30 snsel_t.lzp */
        g_preview_uv_36[bg][1] = bg;
        g_preview_uv_36[bg][2] = 0;
        g_preview_uv_36[bg][3] = 0;
        g_preview_uv_36[bg][4] = 1024;
        g_preview_uv_36[bg][5] = 416;
        g_preview_uv_36[bg][6] = 1024;
        g_preview_uv_36[bg][7] = 512;
    }

    /* 2. M-T12: Hook RG_Save_WriteAndFlush & RG_Save_Read call sites in RG_Save_WorkerThread_R168,
     *    plus GG_KsgTableSet_InitOfficerSaves_R166 call @ 0x60FB46 for new-save SP starter unlocks */
    {
        if (!cnt_verify_rel_call(g_va.ui_save.va_save_write_call) ||
            !cnt_patch_rel_call(g_va.ui_save.va_save_write_call, (void *)port_save_write_wrapper, &g_orig_save_write, "ui_save") ||
            !cnt_verify_rel_call(g_va.ui_save.va_save_read1_call) ||
            !cnt_patch_rel_call(g_va.ui_save.va_save_read1_call, (void *)port_save_read1_wrapper, &g_orig_save_read1, "ui_save") ||
            !cnt_verify_rel_call(g_va.ui_save.va_save_read2_call) ||
            !cnt_patch_rel_call(g_va.ui_save.va_save_read2_call, (void *)port_save_read2_wrapper, &g_orig_save_read2, "ui_save") ||
            !cnt_verify_rel_call(g_va.ui_save.va_init_officers_call) ||
            !cnt_patch_rel_call(g_va.ui_save.va_init_officers_call, (void *)stub_save_init_officers_wrap, &g_orig_init_officers, "ui_save")) {
            SM5_LOGE("ui_save", "M-T12 save worker hooks failed");
            return 0;
        }
    }

    /* 3. M-T11: CSnSelRoutine BuildTable wrapper + 13 matrix/sentinel/preview/banner hooks */
    {
        /* 3a. call RG_CSnSelRoutine_BuildTable_S208 */
        if (!cnt_verify_rel_call(g_va.ui_save.va_snsel_build_call) ||
            !cnt_patch_rel_call(g_va.ui_save.va_snsel_build_call, (void *)stub_snsel_build_table_wrap, &g_orig_build_table, "ui_save")) {
            SM5_LOGE("ui_save", "BuildTable hook failed @ 0x%08X", (unsigned)g_va.ui_save.va_snsel_build_call);
            return 0;
        }

        /* 3b. CSnSelRoutine state advance */
        static const uint8_t e_967[10] = { 0x8B,0x83,0x0C,0x02,0x00,0x00, 0x8B,0x44,0x83,0x7C };
        uint8_t e_979[10] = { 0xC7,0x83, 0,0,0,0, 0x18,0x00,0x00,0x00 };
        memcpy(e_979 + 2, &off_max_st, 4u);
        if (!cnt_verify_bytes(g_va.ui_save.va_snsel_inline[0], e_967, 10) ||
            !cnt_install_inline_call(g_va.ui_save.va_snsel_inline[0], 10, (void *)stub_snsel_5ba967, "ui_save") ||
            !patch_imm32(g_va.ui_save.va_snsel_patches[0], e_979, 10, 6, PORT_SNSEL_SENTINEL_GRP))
            return 0;

        /* 3c. UpdatePageSelect_S211 (TW: 5BAACC/5BABED/5BAC53/5BAC71; EN: reg-reallocated [2,3]) */
        static const uint8_t e_acc[10]    = { 0x8B,0x8B,0x0C,0x02,0x00,0x00, 0x8B,0x4C,0x8B,0x2C };
        static const uint8_t e_bed_tw[10] = { 0x8B,0x83,0x0C,0x02,0x00,0x00, 0x8B,0x54,0x83,0x7C };
        static const uint8_t e_bed_en[10] = { 0x8B,0x93,0x0C,0x02,0x00,0x00, 0x8B,0x54,0x93,0x7C };
        static const uint8_t e_c53_tw[10] = { 0x8B,0x93,0x0C,0x02,0x00,0x00, 0x8B,0x54,0x93,0x7C };
        static const uint8_t e_c53_en[10] = { 0x8B,0x8B,0x0C,0x02,0x00,0x00, 0x8B,0x54,0x8B,0x7C };
        uint8_t e_c71[10] = { 0xC7,0x83, 0,0,0,0, 0x32,0x00,0x00,0x00 };
        memcpy(e_c71 + 2, &off_max_sc, 4u);

        void *fn_bed = NULL, *fn_c53 = NULL;
        if (cnt_verify_bytes(g_va.ui_save.va_snsel_inline[2], e_bed_tw, 10))      fn_bed = (void *)stub_snsel_5babed;
        else if (cnt_verify_bytes(g_va.ui_save.va_snsel_inline[2], e_bed_en, 10)) fn_bed = (void *)stub_snsel_5babed_en;
        if (cnt_verify_bytes(g_va.ui_save.va_snsel_inline[3], e_c53_tw, 10))      fn_c53 = (void *)stub_snsel_5bac53;
        else if (cnt_verify_bytes(g_va.ui_save.va_snsel_inline[3], e_c53_en, 10)) fn_c53 = (void *)stub_snsel_5bac53_en;

        if (!fn_bed || !fn_c53 ||
            !cnt_verify_bytes(g_va.ui_save.va_snsel_inline[1], e_acc, 10) ||
            !cnt_install_inline_call(g_va.ui_save.va_snsel_inline[1], 10, (void *)stub_snsel_5baacc, "ui_save") ||
            !cnt_install_inline_call(g_va.ui_save.va_snsel_inline[2], 10, fn_bed, "ui_save") ||
            !cnt_install_inline_call(g_va.ui_save.va_snsel_inline[3], 10, fn_c53, "ui_save") ||
            !patch_imm32(g_va.ui_save.va_snsel_patches[1], e_c71, 10, 6, PORT_SNSEL_SENTINEL_SCN))
            return 0;

        /* 3d. UpdateStageSelect_S211 (TW: 5BADE0..5BAE9B; EN: reg-reallocated [4,5,6] & patch[3]) */
        static const uint8_t e_de0_tw[10] = { 0x8B,0x8F,0x0C,0x02,0x00,0x00, 0x8B,0x74,0x8F,0x2C };
        static const uint8_t e_de0_en[10] = { 0x8B,0x97,0x0C,0x02,0x00,0x00, 0x8B,0x74,0x97,0x2C };
        static const uint8_t e_df6_tw[10] = { 0x8B,0x97,0x0C,0x02,0x00,0x00, 0x8B,0x44,0x97,0x2C };
        static const uint8_t e_df6_en[10] = { 0x8B,0x87,0x0C,0x02,0x00,0x00, 0x8B,0x4C,0x87,0x2C };
        static const uint8_t e_e4f[5]     = { 0xB8, 0x18,0x00,0x00,0x00 };
        static const uint8_t e_e84_m[7]   = { 0x8B,0xB4,0x00, 0xC8,0x00,0x00,0x00 };
        static const uint8_t m_e84[7]     = { 0xFF,0xFF,0x00, 0xFF,0xFF,0xFF,0xFF };
        static const uint8_t e_e8b[3]     = { 0x83,0xFE,0x2D };
        static const uint8_t e_e9b[23] = {
            0x3B,0xF3, 0x8B,0xCE, 0x7C,0x05, 0x83,0xFE,0x2C, 0x7E,0x02, 0x33,0xC9,
            0x8D,0x00,0x89, 0x38,0x9C,0x00,0x4C,0x26,0x00,0x00
        };
        static const uint8_t m_e9b[23] = {
            0xFF,0xFF, 0xFF,0xFF, 0xFF,0xFF, 0xFF,0xFF,0xFF, 0xFF,0xFF, 0xFF,0xFF,
            0xFF,0x00,0xFF, 0xFF,0xFF,0x00,0xFF,0xFF,0xFF,0xFF
        };
        uint32_t mem_va = (uint32_t)(uintptr_t)g_snsel_group_members;

        void *fn_de0 = NULL, *fn_df6 = NULL;
        if (cnt_verify_bytes(g_va.ui_save.va_snsel_inline[4], e_de0_tw, 10))      fn_de0 = (void *)stub_snsel_5bade0;
        else if (cnt_verify_bytes(g_va.ui_save.va_snsel_inline[4], e_de0_en, 10)) fn_de0 = (void *)stub_snsel_5bade0_en;
        if (cnt_verify_bytes(g_va.ui_save.va_snsel_inline[5], e_df6_tw, 10))      fn_df6 = (void *)stub_snsel_5badf6;
        else if (cnt_verify_bytes(g_va.ui_save.va_snsel_inline[5], e_df6_en, 10)) fn_df6 = (void *)stub_snsel_5badf6_en;

        if (!fn_de0 || !fn_df6 ||
            !cnt_install_inline_call(g_va.ui_save.va_snsel_inline[4], 10, fn_de0, "ui_save") ||
            !cnt_install_inline_call(g_va.ui_save.va_snsel_inline[5], 10, fn_df6, "ui_save") ||
            !patch_imm32(g_va.ui_save.va_snsel_patches[2], e_e4f, 5, 1, PORT_SNSEL_SENTINEL_GRP) ||
            !cnt_verify_masked(g_va.ui_save.va_snsel_patches[3], e_e84_m, m_e84, 7))
            return 0;
        {
            const uint8_t *orig = (const uint8_t *)g_va.ui_save.va_snsel_patches[3];
            uint8_t p_e84[7] = { 0x8B, (uint8_t)(orig[1] & 0x3Fu), (uint8_t)((orig[2] & 0xF8u) | 0x05u), 0,0,0,0 };
            memcpy(p_e84 + 3, &mem_va, 4);
            if (!cnt_write_bytes(g_va.ui_save.va_snsel_patches[3], p_e84, 7, "ui_save"))
                return 0;
        }
        if (!patch_u8(g_va.ui_save.va_snsel_patches[4], e_e8b, 3, 2, 63u) ||
            !cnt_verify_masked(g_va.ui_save.va_snsel_inline[6], e_e9b, m_e9b, 23) ||
            !cnt_install_inline_call(g_va.ui_save.va_snsel_inline[6], 23, (void *)stub_snsel_5bae9b, "ui_save"))
            return 0;

        /* 3e. UpdateMenuInput_S211 (direct 7B SIB replacement, dynamic base/index preservation) */
        static const uint8_t e_f5e_m[7] = { 0x8B,0x94,0x00, 0xC8,0x00,0x00,0x00 };
        static const uint8_t m_f5e[7]   = { 0xFF,0xFF,0x00, 0xFF,0xFF,0xFF,0xFF };
        if (!cnt_verify_masked(g_va.ui_save.va_snsel_patches[5], e_f5e_m, m_f5e, 7))
            return 0;
        {
            const uint8_t *orig = (const uint8_t *)g_va.ui_save.va_snsel_patches[5];
            uint8_t p_f5e[7] = { 0x8B, (uint8_t)(orig[1] & 0x3Fu), (uint8_t)((orig[2] & 0xF8u) | 0x05u), 0,0,0,0 };
            memcpy(p_f5e + 3, &mem_va, 4);
            if (!cnt_write_bytes(g_va.ui_save.va_snsel_patches[5], p_f5e, 7, "ui_save"))
                return 0;
        }

        /* 3f. LayoutBattleTitleBanner (routes bg 24..28 to snsel tex[29]) */
        static const uint8_t e_0d0[15] = {
            0x50, 0x6A,0x13, 0x6A,0x01, 0xB9,0x00,0x00,0x00,0x00, 0xE8,0x00,0x00,0x00,0x00
        };
        static const uint8_t m_0d0[15] = {
            0xFF, 0xFF,0xFF, 0xFF,0xFF, 0xFF,0x00,0x00,0x00,0x00, 0xFF,0x00,0x00,0x00,0x00
        };
        if (!cnt_verify_masked(g_va.ui_save.va_snsel_inline[7], e_0d0, m_0d0, 15) ||
            !cnt_install_inline_call(g_va.ui_save.va_snsel_inline[7], 15, (void *)stub_snsel_5bb0d0, "ui_save"))
            return 0;

        /* 3g. LayoutObjectiveIconQuads_R211 (0x5BB309 + 0x5BB333 -> g_sm5_ext_stage_records) */
        static const uint8_t e_309[3]  = { 0x83,0xFE,0x2C };
        static const uint8_t e_333[18] = {
            0x8D,0x0C,0x89, 0x80,0xBC,0x88,0x4C,0x26,0x00,0x00,0x00,
            0x8D,0xBC,0x88,0x40,0x26,0x00,0x00
        };
        if (!patch_u8(g_va.ui_save.va_snsel_patches[6], e_309, 3, 2, 108u) ||
            !cnt_verify_bytes(g_va.ui_save.va_snsel_inline[8], e_333, 18) ||
            !cnt_install_inline_call(g_va.ui_save.va_snsel_inline[8], 18, (void *)stub_save_5bb333, "ui_save"))
            return 0;

        /* 3h. TickTransition, LayoutPreviewPanes & SetPage */
        uint8_t e_728[10] = { 0xC7,0x86, 0,0,0,0, 0x18,0x00,0x00,0x00 };
        static const uint8_t e_a87[3]  = { 0x83,0xF8,0x13 };
        static const uint8_t e_a99[5]  = { 0x05, 0x30,0x26,0x71,0x00 };
        uint8_t e_fe6[10] = { 0xC7,0x80, 0,0,0,0, 0x18,0x00,0x00,0x00 };
        memcpy(e_728 + 2, &off_max_st,  4u);
        memcpy(e_fe6 + 2, &off_max_st2, 4u);
        if (!patch_imm32(g_va.ui_save.va_snsel_patches[7], e_728, 10, 6, PORT_SNSEL_SENTINEL_GRP) ||
            !patch_u8   (g_va.ui_save.va_snsel_patches[8], e_a87,  3, 2, 29u) ||
            !patch_imm32(g_va.ui_save.va_snsel_patches[9], e_a99,  5, 1, (uint32_t)(uintptr_t)g_preview_uv_36) ||
            !patch_imm32(g_va.ui_save.va_snsel_patches[10], e_fe6, 10, 6, PORT_SNSEL_SENTINEL_GRP))
            return 0;

        /* 3i. DrawListRows_S211 (0x5BC035 + 0x5BC13D direct 7B SIB) */
        static const uint8_t e_c035[8] = { 0x8B,0x4C,0x83,0x2C, 0x8B,0x44,0x83,0x7C };
        static const uint8_t e_c13d[7] = { 0x8B,0x8C,0x93, 0xC8,0x00,0x00,0x00 };
        uint8_t p_c13d[7] = { 0x8B,0x0C,0x95, 0,0,0,0 }; /* mov ecx, [mem_va + edx*4] */
        memcpy(p_c13d + 3, &mem_va, 4);
        if (!cnt_verify_bytes(g_va.ui_save.va_snsel_inline[9], e_c035, 8) ||
            !cnt_install_inline_call(g_va.ui_save.va_snsel_inline[9], 8, (void *)stub_snsel_5bc035, "ui_save") ||
            !cnt_verify_bytes(g_va.ui_save.va_snsel_patches[11], e_c13d, 7) ||
            !cnt_write_bytes(g_va.ui_save.va_snsel_patches[11], p_c13d, 7, "ui_save"))
            return 0;

        /* 3j. DrawStageRecordPanel_S211 (0x5BC75E + 0x5BC779 -> g_sm5_ext_stage_records) */
        static const uint8_t e_c75e[3] = { 0x83,0xF9,0x2C };
        static const uint8_t e_c779[7] = { 0x8D,0x94,0x88, 0x40,0x26,0x00,0x00 };
        if (!patch_u8(g_va.ui_save.va_snsel_patches[12], e_c75e, 3, 2, 108u) ||
            !cnt_verify_bytes(g_va.ui_save.va_snsel_inline[10], e_c779, 7) ||
            !cnt_install_inline_call(g_va.ui_save.va_snsel_inline[10], 7, (void *)stub_save_5bc779, "ui_save"))
            return 0;

        /* 3k. CBtlListPlate_DrawStageLabel (TW: esi->edx, EN: edi->eax), CScnListPlate_LayoutRows,
         *     CScnListPlate_DrawNameLabel (direct 7B SIB) */
        static const uint8_t e_cdbd_tw[7] = { 0x8B,0x75,0x10, 0x8B,0x54,0xB2,0x7C };
        static const uint8_t e_cdbd_en[7] = { 0x8B,0x7D,0x10, 0x8B,0x44,0xB8,0x7C };
        static const uint8_t e_cf70[6]    = { 0xF3,0x0F,0x2A,0x44,0x90,0x2C };
        static const uint8_t e_cffc[7]    = { 0x8B,0x84,0x88, 0xC8,0x00,0x00,0x00 };
        uint8_t p_cffc[7] = { 0x8B,0x04,0x8D, 0,0,0,0 }; /* mov eax, [mem_va + ecx*4] */
        memcpy(p_cffc + 3, &mem_va, 4);

        void *fn_cdbd = NULL;
        if (cnt_verify_bytes(g_va.ui_save.va_snsel_inline[11], e_cdbd_tw, 7))      fn_cdbd = (void *)stub_snsel_5bcdbd;
        else if (cnt_verify_bytes(g_va.ui_save.va_snsel_inline[11], e_cdbd_en, 7)) fn_cdbd = (void *)stub_snsel_5bcdbd_en;

        if (!fn_cdbd ||
            !cnt_install_inline_call(g_va.ui_save.va_snsel_inline[11], 7, fn_cdbd, "ui_save") ||
            !cnt_verify_bytes(g_va.ui_save.va_snsel_inline[12], e_cf70, 6) ||
            !cnt_install_inline_call(g_va.ui_save.va_snsel_inline[12], 6, (void *)stub_snsel_5bcf70, "ui_save") ||
            !cnt_verify_bytes(g_va.ui_save.va_snsel_patches[13], e_cffc, 7) ||
            !cnt_write_bytes(g_va.ui_save.va_snsel_patches[13], p_cffc, 7, "ui_save"))
            return 0;
    }

    /* 4. M-H16: GameModeManager u32_10 sentinel 24(0x18)->36(0x24) (11 sites) + 0x572EA2 virtual btl load */
    {
        static const uint8_t e_m10_esi[7] = { 0xC7,0x46,0x10, 0x18,0x00,0x00,0x00 };
        static const uint8_t e_m10_edi[7] = { 0xC7,0x47,0x10, 0x18,0x00,0x00,0x00 };
        static const uint8_t e_lea_bp[3]  = { 0x8D,0x6F,0x16 }; /* lea ebp, [edi+16h] (2+22=24 -> 2+34=36) */
        static const uint8_t e_cmp_bp[3]  = { 0x83,0xFD,0x18 }; /* cmp ebp, 18h */

        if (!patch_imm32(g_va.ui_save.va_mh16_sites[0], e_m10_esi, 7, 3, PORT_SNSEL_SENTINEL_GRP) ||
            !patch_u8   (g_va.ui_save.va_mh16_sites[1], e_lea_bp,  3, 2, 0x22u) ||
            !patch_imm32(g_va.ui_save.va_mh16_sites[2], e_m10_esi, 7, 3, PORT_SNSEL_SENTINEL_GRP) ||
            !patch_u8   (g_va.ui_save.va_mh16_sites[3], e_cmp_bp,  3, 2, (uint8_t)PORT_SNSEL_SENTINEL_GRP) ||
            !patch_imm32(g_va.ui_save.va_mh16_sites[4], e_m10_esi, 7, 3, PORT_SNSEL_SENTINEL_GRP) ||
            !patch_u8   (g_va.ui_save.va_mh16_sites[5], e_cmp_bp,  3, 2, (uint8_t)PORT_SNSEL_SENTINEL_GRP) ||
            !patch_imm32(g_va.ui_save.va_mh16_sites[6], e_m10_edi, 7, 3, PORT_SNSEL_SENTINEL_GRP) ||
            !patch_imm32(g_va.ui_save.va_mh16_sites[7], e_m10_esi, 7, 3, PORT_SNSEL_SENTINEL_GRP) ||
            !patch_imm32(g_va.ui_save.va_mh16_sites[8], e_m10_esi, 7, 3, PORT_SNSEL_SENTINEL_GRP) ||
            !patch_imm32(g_va.ui_save.va_mh16_sites[9], e_m10_esi, 7, 3, PORT_SNSEL_SENTINEL_GRP) ||
            !patch_imm32(g_va.ui_save.va_mh16_sites[10], e_m10_esi, 7, 3, PORT_SNSEL_SENTINEL_GRP) ||
            !cnt_verify_rel_call(g_va.ui_save.va_mh16_btl_call) ||
            !cnt_patch_rel_call(g_va.ui_save.va_mh16_btl_call, (void *)port_mh16_load_btl_pack_wrapper, &g_orig_load_ui_pack, "ui_save")) {
            SM5_LOGE("ui_save", "M-H16 GameModeManager btl patches failed");
            return 0;
        }
    }

    /* 5. M-H18 (Movie): Unlock movie IDs < 256 (stock_movie_count [0xC0 TW / 0xC1 EN] -> 0x100 at all 8 sites) */
    {
        uint8_t e_m_a08[7]  = { 0xC7,0x40,0x08, 0,0,0,0 };
        uint8_t e_m_s08[7]  = { 0xC7,0x46,0x08, 0,0,0,0 };
        uint8_t e_m_psh[5]  = { 0x68,           0,0,0,0 };
        uint8_t e_m_rst[10] = { 0xC7,0x05,0,0,0,0, 0,0,0,0 };
        static const uint8_t m_m_rst[10] = { 0xFF,0xFF,0x00,0x00,0x00,0x00, 0xFF,0xFF,0xFF,0xFF };
        uint8_t e_m_cmp[5]  = { 0x3D,           0,0,0,0 };
        uint32_t v256 = 256u;

        memcpy(e_m_a08 + 3, &stock_mov, 4u);
        memcpy(e_m_s08 + 3, &stock_mov, 4u);
        memcpy(e_m_psh + 1, &stock_mov, 4u);
        memcpy(e_m_rst + 6, &stock_mov, 4u);
        memcpy(e_m_cmp + 1, &stock_mov, 4u);

        if (!patch_imm32(g_va.ui_save.va_mh18_sites[0], e_m_a08,  7, 3, 256u) ||
            !patch_imm32(g_va.ui_save.va_mh18_sites[1], e_m_s08,  7, 3, 256u) ||
            !patch_imm32(g_va.ui_save.va_mh18_sites[2], e_m_s08,  7, 3, 256u) ||
            !patch_imm32(g_va.ui_save.va_mh18_sites[3], e_m_psh,  5, 1, 256u) ||
            !patch_imm32(g_va.ui_save.va_mh18_sites[4], e_m_a08,  7, 3, 256u) ||
            !cnt_verify_masked(g_va.ui_save.va_mh18_sites[5], e_m_rst, m_m_rst, 10) ||
            !cnt_write_bytes(g_va.ui_save.va_mh18_sites[5] + 6u, &v256, 4u, "ui_save") ||
            !patch_imm32(g_va.ui_save.va_mh18_sites[6], e_m_cmp,  5, 1, 256u) ||
            !patch_imm32(g_va.ui_save.va_mh18_sites[7], e_m_cmp,  5, 1, 256u)) {
            SM5_LOGE("ui_save", "M-H18 movie 256 patches failed");
            return 0;
        }
    }

    /* 6. Station battle title banner routing (Continue / MusouSaveLoad / CamEnd -> station_t.lzp tex[35]) */
    {
        if (!cnt_verify_rel_call(g_va.ui_save.va_station_calls[0]) ||
            !cnt_patch_rel_call(g_va.ui_save.va_station_calls[0], (void *)stub_station_title_dispatch, NULL, "ui_save") ||
            !cnt_verify_rel_call(g_va.ui_save.va_station_calls[1]) ||
            !cnt_patch_rel_call(g_va.ui_save.va_station_calls[1], (void *)stub_station_title_dispatch, NULL, "ui_save") ||
            !cnt_verify_rel_call(g_va.ui_save.va_station_calls[2]) ||
            !cnt_patch_rel_call(g_va.ui_save.va_station_calls[2], (void *)stub_station_title_dispatch, NULL, "ui_save")) {
            SM5_LOGE("ui_save", "station_t tex[35] battle title hooks failed");
            return 0;
        }
    }

    /* 7. Extended Big5 font hooks (110 extra PS2 Special glyphs in #7 font_t.lzp tex[1], TW CP950 only) */
    if (cnt_exe_profile()->ansi_codepage == 950u &&
        g_va.ui_save.dat_font_big5_tbl &&
        g_va.ui_save.fn_font_find_big5 &&
        g_va.ui_save.fn_font_emit_quad52 &&
        g_va.ui_save.fn_font_emit_quad96) {
        static const uint8_t e_f590[6] = { 0x56, 0x57, 0x8B,0xF8, 0x33,0xF6 };
        static const uint8_t e_fcb0[7] = { 0x83,0xEC,0x10, 0x8B,0x44,0x24,0x18 };
        static const uint8_t e_fff0[7] = { 0x83,0xEC,0x08, 0x8B,0x44,0x24,0x10 };
        if (!cnt_verify_bytes(g_va.ui_save.fn_font_find_big5, e_f590, 6) ||
            !cnt_install_detour(g_va.ui_save.fn_font_find_big5, 6, (void *)detour_font_find_big5, &g_tramp_find_big5, "ui_save") ||
            !cnt_verify_bytes(g_va.ui_save.fn_font_emit_quad52, e_fcb0, 7) ||
            !cnt_install_detour(g_va.ui_save.fn_font_emit_quad52, 7, (void *)detour_font_emit_quad52, &g_tramp_emit_quad52, "ui_save") ||
            !cnt_verify_bytes(g_va.ui_save.fn_font_emit_quad96, e_fff0, 7) ||
            !cnt_install_detour(g_va.ui_save.fn_font_emit_quad96, 7, (void *)detour_font_emit_quad96, &g_tramp_emit_quad96, "ui_save")) {
            SM5_LOGE("ui_save", "extended Big5 font hooks failed");
            return 0;
        }
    } else if (cnt_exe_profile()->ansi_codepage != 950u) {
        SM5_LOGI("ui_save", "non-CP950 EXE (cp=%u) -> skipping Big5 extended font hooks",
                 (unsigned)cnt_exe_profile()->ansi_codepage);
    }

    /* 8. GameData & CourseSel default unselected sentinels (map 23->35, scen 50->100).
     * Without this, RG_Flow_EnterFreeMode_R166 -> RG_GameData_InitDefaults_R166 writes
     * GameData[428]=50 (vanilla "none"), which collides with Special scen 50 (Jiangdong),
     * forcing CSnSelRoutine to jump to Jiangdong instead of Yellow Turban (group 0) every entry! */
    {
        static const uint8_t e_gd_map[10] = { 0xC7,0x86,0xAC,0x06,0x00,0x00, 0x17,0x00,0x00,0x00 }; /* 0x404168 */
        static const uint8_t e_gd_scn[10] = { 0xC7,0x86,0xB0,0x06,0x00,0x00, 0x32,0x00,0x00,0x00 }; /* 0x404172 */
        static const uint8_t e_cs_scn[6]  = { 0xC7,0x00,                     0x32,0x00,0x00,0x00 }; /* 0x5AA657 */
        if (!patch_imm32(g_va.ui_save.va_gd_map_sent, e_gd_map, 10, 6, CONTENT_MAP_COUNT_EXT) ||
            !patch_imm32(g_va.ui_save.va_gd_scn_sent, e_gd_scn, 10, 6, PORT_SNSEL_SENTINEL_SCN) ||
            !patch_imm32(g_va.ui_save.va_cs_scn_sent, e_cs_scn,  6, 2, PORT_SNSEL_SENTINEL_SCN)) {
            SM5_LOGE("ui_save", "GameData/CourseSel sentinel patches failed");
            return 0;
        }
    }

    /* Defensive live-state sync in case GameData / GameModeManager / MoviePlayer was already initialized */
    {
        typedef uint32_t * (__cdecl *fn_gd_t)(void);
        if (g_va.vfs.fn_gamedata_get) {
            uint32_t *gd = ((fn_gd_t)g_va.vfs.fn_gamedata_get)();
            if (sm5_is_valid_ptr(gd) && gd[421] == 12u && gd[427] == 23u && gd[428] == 50u) {
                gd[427] = CONTENT_MAP_COUNT_EXT;
                gd[428] = PORT_SNSEL_SENTINEL_SCN;
            }
        }
        if (g_va.ui_save.dat_gamemode_mgr_ptr) {
            uint32_t *p_gm = *(uint32_t *volatile *)g_va.ui_save.dat_gamemode_mgr_ptr;
            if (sm5_is_valid_ptr(p_gm) && p_gm[1] == 0u && p_gm[4] == 24u) {
                p_gm[4] = PORT_SNSEL_SENTINEL_GRP;
            }
        }
        if (g_va.ui_save.dat_movie_player_id) {
            uint32_t *p_mp_id = (uint32_t *)g_va.ui_save.dat_movie_player_id;
            if (*p_mp_id == stock_mov) {
                *p_mp_id = 256u;
            }
        }
        /* Apply SP starter unlocks & migrate empty interrupt slots if KsgTableSet already live */
        if (content_musou_is_active() && g_va.musou.fn_char_get_faction4) {
            content_save_apply_sp_starter_unlocks();
        }
    }

    g_installed = 1;
    SM5_LOGI("ui_save",  "ui_save: P4+ Free Mode UI (36x4 PS2 order), snsel/station/btl 2x HD banners, font_ext (+%u Big5), sidecar save (%s), & movie<256 ACTIVE (jieting=%d)",
              (unsigned)((prof->ansi_codepage == 950u) ? PORT_FONT_EXT_COUNT : 0u), g_ext_save_path, g_cfg_enable_jieting_freemode);
    return 1;
}

int content_ui_save_is_active(void) {
    return g_installed;
}

void content_ui_save_log_stats(void) {
    SM5_LOGI("ui_save",  "ui_save stats: active=%u snsel_builds=%ld ext_save_loads=%ld ext_save_writes=%ld",
              (unsigned)g_installed,
              (long)g_stat_snsel_builds,
              (long)g_stat_ext_save_loads,
              (long)g_stat_ext_save_writes);
}

void content_ui_save_shutdown(int process_terminating) {
    if (g_save_cs_ready) {
        g_save_cs_ready = 0;
        if (!process_terminating) {
            DeleteCriticalSection(&g_save_cs);
        }
    }
}
