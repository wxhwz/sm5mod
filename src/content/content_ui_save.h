/* ============================================================================
 * content_ui_save.h - Free Mode 36x4 UI, Banners, Extended Font & Sidecar Save v3
 *
 * Persists SP stages (45..108), SP Musou campaigns (17..31), SP movies,
 * SP BGM tracks, and extra officers (cid 41..48, [41]=Meng Huo) in a CRC32-
 * protected sidecar file inside `sm5_exe_profile()->savedata_rel_dir` without
 * polluting vanilla save.dat.
 * ============================================================================ */
#ifndef SM5_CONTENT_UI_SAVE_H
#define SM5_CONTENT_UI_SAVE_H

#include "sm5_core.h"

/* ---- Shared 20B stage record (1:1 with vanilla KsgTableSet + 0x2640) ---- */
#pragma pack(push, 1)
typedef struct content_stage_record_s {
    uint32_t merit;
    uint32_t ko;
    uint32_t best_time;
    uint8_t  cleared;
    uint8_t  targets_mask;
    uint8_t  pad0[2];
    uint8_t  unlocked;
    uint8_t  pad1[3];
} content_stage_record_t;

typedef struct content_officer_weapon_s {
    uint32_t weapon_id;                 /* 174 = empty; Meng Huo = 144..146 */
    uint32_t atk_bonus;
    uint32_t element;                   /* 3 = none */
    uint32_t trait_bits;
} content_officer_weapon_t;

typedef struct content_officer_save_s {
    uint32_t                 skill_bits_lo;        /* +0x00 */
    uint32_t                 skill_bits_hi;        /* +0x04 */
    content_officer_weapon_t weapons[8];           /* +0x08..+0x87 */
    uint32_t                 officer_id;           /* +0x88 */
    uint32_t                 costume_idx;          /* +0x8C */
    uint32_t                 title_id;             /* +0x90 */
    uint32_t                 level;                /* +0x94 */
    uint32_t                 exp;                  /* +0x98 */
    uint32_t                 skill_points;         /* +0x9C */
    uint32_t                 equipped_weapon_slot; /* +0xA0 */
    uint8_t                  unlocked;             /* +0xA4 */
    uint8_t                  pad_A5[3];
} content_officer_save_t;
#pragma pack(pop)

_Static_assert(sizeof(content_stage_record_t) == 20,   "content_stage_record_t must be 20B");
_Static_assert(sizeof(content_officer_save_t) == 0xA8, "content_officer_save_t must be 0xA8B");

/* Shared buffers referenced by x86 assembly stubs in content_scenario / content_menghuo */
extern content_stage_record_t g_sm5_ext_stage_records[64];
extern content_officer_save_t g_sm5_ext_officer_saves[49];

void content_ui_save_register_params(void);
int  content_ui_save_install(void);
int  content_ui_save_is_active(void);
void content_ui_save_shutdown(int process_terminating);
void content_ui_save_log_stats(void);

/* Unified sidecar save v3 read/write APIs */
int  content_save_is_musou_unlocked(int musou_slot);
int  content_save_is_musou_cleared(int musou_slot);
void content_save_set_musou_unlocked(int musou_slot, int val);
void content_save_set_musou_cleared(int musou_slot, int val);
void content_save_unlock_stage(int scen_id);
int  content_save_is_movie_unlocked(int movie_idx);
void content_save_set_movie_unlocked(int movie_idx);
int  content_save_is_bgm_unlocked(int bgm_idx);
void content_save_set_bgm_unlocked(int bgm_idx);
void content_save_apply_sp_starter_unlocks(void);
void content_save_init_menghuo_default(content_officer_save_t *dst);
void content_save_activate_ext_officer_table(void);
content_officer_save_t *content_save_get_officer_ptr(void *p_tableset, int cid);
void content_save_flush_sidecar(void);

/* Decoupled callbacks registered by content_scenario / content_menghuo */
typedef int (*content_bgroup_resolver_fn)(int scen_id);
void content_ui_save_set_bgroup_resolver(content_bgroup_resolver_fn fn);
void content_ui_save_set_menghuo_opts(int enabled, int unlock_all);

#endif /* SM5_CONTENT_UI_SAVE_H */
