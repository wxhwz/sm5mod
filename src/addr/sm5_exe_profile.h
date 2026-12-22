/* ============================================================================
 * sm5_exe_profile.h - Multi-Language EXE Profile Descriptor
 *
 * Encapsulates BOTH code/data VA tables AND non-VA language differences
 * (ANSI codepage, LINKDATA filenames/counts/offsets, Savedata relative path).
 * ============================================================================ */
#ifndef SM5_EXE_PROFILE_H
#define SM5_EXE_PROFILE_H

#include "sm5_va.h"

#define SM5_ANCHOR_MAX_BYTES 16u

typedef struct sm5_anchor_s {
    const char *name;
    uintptr_t   va;                             /* Default-base VA (rebased at runtime) */
    uint8_t     len;
    uint8_t     expect[SM5_ANCHOR_MAX_BYTES];
    uint8_t     mask[SM5_ANCHOR_MAX_BYTES];     /* 0xFF = verify byte, 0x00 = ignore (rel32/abs32) */
} sm5_anchor_t;

typedef enum sm5_exe_id_e {
    SM5_EXE_UNKNOWN = 0,
    SM5_EXE_TW_PC   = 1,    /* Traditional Chinese PC (SM5_clean_fix7 / SM5_hd_laa / SM5_WIN) */
    SM5_EXE_EN_PC   = 2     /* English PC (DW6_WIN.exe) */
} sm5_exe_id_t;

/* Profile feature capability bits (3-tier batch opt-in for multi-language rollout) */
#define SM5_CAP_CONTENT_PORT  (1u << 0) /* Batch 1: PortVfs + CombatMix + hd_vfs S27 + moveset/map/ui_save/scenario */
#define SM5_CAP_CONTENT_B2    (1u << 1) /* Batch 2: 23-slot Musou Mode + 410-slot Gallery / 43-track BGM */
#define SM5_CAP_CONTENT_B3    (1u << 2) /* Batch 3: Meng Huo cid=41 (+ save 41->42 migration & audio/ext hooks) */
#define SM5_CAP_CONTENT_ALL   (SM5_CAP_CONTENT_PORT | SM5_CAP_CONTENT_B2 | SM5_CAP_CONTENT_B3)

/* Per-EXE UI Routine object sizes & HUD struct offsets used by ui_hud_layout.c (0 = unknown/skip safely) */
typedef struct sm5_ui_routine_sizes_s {
    uint32_t briefing_mgr;       /* TW: 0x315C0, EN: 0x75000 */
    uint32_t challenge_pause;    /* TW: 0x05F60, EN: 0x061A0 */
    uint32_t loading_screen;     /* TW: 0x02380, EN: 0x07C80 */
    uint32_t movie_overlay;      /* TW: 0x01D10, EN: 0x03AC0 */
    uint32_t modal_dialog;       /* TW: 0x038A0, EN: 0x038A0 */
    uint32_t key_guide;          /* TW: 0x008B0, EN: 0x01B90 */
    uint32_t menu_header;        /* TW: 0x007D8, EN: 0x007D8 */
    uint32_t hud_bar_count_off;  /* HudPanel health-bar counter offset: TW 0xD5B8, EN 0x7A50 */
    uint32_t hud_name_entry_id;  /* LINKDATA entry ID of pre-rendered name atlas (EN: 8, TW: 0) */
} sm5_ui_routine_sizes_t;

/* Per-EXE engine struct offsets used by fix_engine.c (0 = unknown/skip safely) */
typedef struct sm5_fix_offsets_s {
    uint32_t stage_musou_var_off; /* StageCtx musou-officer variant table: TW 0x71B68, EN 0x71DEC */
    uint32_t base_spawn_pts_off;  /* Base struct spawn-points array (entry stride 0x18, n_kind +0x14): TW 0x000E0, EN 0x000FC */
    uint32_t base_init_ebp_off;   /* InitBaseTable20 (ebp - &base[0]):     TW 0x00118, EN 0x00134 */
} sm5_fix_offsets_t;

/* Per-EXE ContentPort struct offsets & UI/Dictionary ABI descriptors (locked in Phase 9A) */
typedef struct sm5_content_offsets_s {
    /* Battle / StageCtx / Base offsets */
    uint32_t base_stride;           /* Base[0..19] element stride:  TW 0x00288, EN 0x002A4 (+0x1C) */
    uint32_t base_towers_off;       /* Base.n_tower_count:          TW 0x0027C, EN 0x00298 (+0x1C) */
    uint32_t stage_gates_off;       /* StageCtx.CastleGate[0..2]:   TW 0x687A8, EN 0x689D8 (+0x230) */
    uint32_t stage_pend_bgm_off;    /* StageCtx.PendingBgm:         TW 0x6BBA8, EN 0x6BE2C (+0x284) */
    uint32_t stage_sluice_flag_off; /* StageCtx.Sluice/Flag:        TW 0x6BBB4, EN 0x6BE38 (+0x284) */

    /* CCamSelRoutine offsets (+0x2940 on EN) */
    uint32_t camsel_cur_slot_off;   /* Current Musou slot:          TW 0x04B6C, EN 0x074AC */
    uint32_t camsel_ring_arr_off;   /* 96B glowing ring quad:       TW 0x04F84, EN 0x078C4 */
    uint32_t camsel_ring_state_off; /* Ring state machine:          TW 0x04FE4, EN 0x07924 */

    /* CCampRoutine offsets */
    uint32_t camp_list_idx_off;     /* List slot index:             TW 0x01424, EN 0x01B74 (+0x750) */
    uint32_t camp_gallery_cnt_off;  /* Gallery movie count:         TW 0x01430, EN 0x01B80 (+0x750) */
    uint32_t camp_list_cid_off;     /* List officer ID:             TW 0x0143C, EN 0x01B8C (+0x750) */
    uint32_t camp_info_cid_off;     /* Info panel officer ID:       TW 0x014D0, EN 0x01B50 (+0x680) */
    uint32_t camp_skill_cid_off;    /* Skill tree officer ID:       TW 0x0C7A4, EN 0x0E004 (+0x1860) */
    uint32_t camp_list_reg_off;     /* List region state:           TW 0x103E8, EN 0x12F94 (+0x2BAC) */
    uint32_t camp_gal_base_off;     /* Gallery sub-block base:      TW 0x10460, EN 0x1300C (+0x2BAC) */

    /* CSnSelRoutine offsets */
    uint32_t snsel_max_st_off;      /* Max battle groups 1:         TW 0x03C88, EN 0x03EC8 (+0x240) */
    uint32_t snsel_max_st2_off;     /* Max battle groups 2:         TW 0x05218, EN 0x06B18 (+0x1900) */
    uint32_t snsel_max_sc_off;      /* Max scenario sentinel:       TW 0x07084, EN 0x0B084 (+0x4000) */

    /* CCharaSelRoutine & CDictionaryRoutine offsets */
    uint32_t charasel_cid_off;      /* Selected officer ID:         TW 0x08378, EN 0x08C38 (+0x8C0) */
    uint32_t dict_battle_sel_off;   /* Dictionary battle sel:       TW 0x02E14, EN 0x0BAD8 (+0x8CC4) */
    uint32_t dict_battle_cnt_off;   /* Dictionary battle cnt:       TW 0x02E30, EN 0x0BAF4 (+0x8CC4) */
    uint32_t dict_char_sel_off;     /* Dictionary char sel:         TW 0x02EB0, EN 0x09B90 (+0x6CE0) */

    /* UI / Dictionary / Save ABI differences */
    uint32_t station_ext_tex_base;  /* First appended tex in #5 station_*.lzp: TW=35, EN=39 */
    uint32_t narr_tex4_w;           /* Narration tex[4] 2x HD row width: TW=288 (144*2), EN=480 (240*2) */
    uint32_t dict_tab_count;        /* DICC index tab count per faction: TW=24 (Zhuyin), EN=10 (Alpha) */
    uint32_t dict_reloc_abi;        /* fn_dict_relocate_dicc ABI: 0=TW (esi, 7B), 1=EN (ecx, 8B) */
    uint32_t midsave_has_flag_off;  /* KsgTableSet b_has_midsave offset: TW=0x33CB8, EN=0x33D08 (+0x50) */
} sm5_content_offsets_t;

/* Piecewise TW-baseline .sm5pak entry_id -> active EXE entry_id remap rule.
 * Evaluated in order; first matching [tw_min, tw_max] applies (tw_id + delta).
 * Shared .sm5pak archives store TW LINKDATA indices (0..1570); non-TW EXEs
 * remap them automatically without repacking (e.g. EN: [8..1570] -> +1). */
typedef struct sm5_pak_id_shift_s {
    int32_t tw_min;   /* Inclusive TW entry_id range start */
    int32_t tw_max;   /* Inclusive TW entry_id range end */
    int32_t delta;    /* Signed offset added to TW entry_id */
} sm5_pak_id_shift_t;

typedef struct sm5_exe_profile_s {
    sm5_exe_id_t        id;
    const char         *lang_tag;               /* "tw", "en", "jp", "sc" */
    const char         *display_name;
    uint32_t            caps;                   /* SM5_CAP_* bitmask */

    /* PE fingerprint */
    uint32_t            pe_timestamp;           /* COFF TimeDateStamp */
    uint32_t            unpacked_ep_rva;        /* AddressOfEntryPoint when unpacked */
    uint32_t            packed_ep_rva;          /* SafeDisc EP RVA (0 if unknown) */
    uintptr_t           expected_base;          /* Usually 0x00400000 */
    uintptr_t           iat_range_start;        /* Game IAT VA start at expected_base (packed M4 check) */
    uintptr_t           iat_range_end;          /* Game IAT VA end (exclusive) at expected_base */

    /* Non-VA language attributes */
    uint32_t            ansi_codepage;          /* 950=Big5, 1252=Latin1, 932=SJIS, 936=GBK */
    const char         *linkdata_idx_name;      /* "./LINKDATA_T.IDX" vs "./LINKDATA_UK.IDX" */
    const char         *linkdata_bin_name;      /* "LINKDATA_T.BIN" vs "LINKDATA_UK.BIN" */
    uint32_t            linkdata_entry_count;   /* TW=1571 */
    uint32_t            linkdata_voice_id;      /* TW=1570 */
    uint32_t            linkdata_lzp2_tbl_off;  /* TW=0x7CFC (= 0x240 + 1571*20) */
    uint32_t            stock_movie_count;      /* TW=192 (0xC0), EN=193 (0xC1) */
    const char         *savedata_rel_dir;       /* "KOEI\\Shin Sangokumusou 5\\Savedata" */
    sm5_ui_routine_sizes_t ui_sizes;            /* Per-EXE UI routine object sizes */
    sm5_fix_offsets_t   fix_offs;               /* Per-EXE engine struct offsets for fix_engine */
    sm5_content_offsets_t content_offs;         /* Per-EXE ContentPort struct offsets & ABI descriptors */

    /* Shared TW-indexed .sm5pak entry_id -> active EXE entry_id remap table (NULL = identity) */
    const sm5_pak_id_shift_t *pak_id_shifts;
    uint32_t                  pak_id_shift_count;

    /* Read-only masked anchors for .text/.data unpack detection & sanity verification */
    const sm5_anchor_t *anchors;
    uint32_t            anchor_count;

    /* Full VA table at expected_base */
    sm5_va_t            va;
} sm5_exe_profile_t;

/* Built-in profiles */
extern const sm5_exe_profile_t g_sm5_profile_tw;
extern const sm5_exe_profile_t g_sm5_profile_en;

#endif /* SM5_EXE_PROFILE_H */
