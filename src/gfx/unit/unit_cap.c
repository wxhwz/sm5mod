/* ============================================================================
 * unit_cap.c - Unified External-Pool & Continuous-ID-Space Unit Capacity
 *
 * Consumes the profile's flat `g_va.uc_sites[]` table (970 sites on TW PC)
 * and `g_va.unit.*` addresses to externalize:
 *   P1a: StageCtx.subofficer_states         (N * 0x2C)
 *   P1b: StageCtx.init_buffers.a_state_ids  (N * 4)
 *   P2 : CActListData.a_main_slots          (N * 0x2D8)
 *   P3 : BattleSingleton.tableB             (N * 0x90)
 *   P4 : BattleSingleton.unit_states.nodes  (N * 0x0C)
 *   P5 : CActListData.a_weapon_slots_300    (N_WPN * 0xA4)
 *   P6 : CActList_CActData_600.a_act_ptrs   ((N_ACTLIST + 1) * 4, NULL-terminated)
 *   P7 : CampData.a_id_pool_buf[4]          (4 * N * 4)
 *   P8 : BattleHeap.ActionRecords           (0x1EB8 + (N_REC - 150) * 0x30)
 *   P9 : ActorQuadTree 20B entry pool       (N_QTREE * 20)
 *   P10A/P10B: Melee & Bullet hit bitmasks  (N * 256 / 100 * 128)
 *   MatBanks : Double-buffered skinning matrix banks (2 * matbank_bytes)
 * ============================================================================ */
#include "unit_cap.h"
#include "sm5_exe_detect.h"
#include "sm5_hook.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_va.h"

#include <stdlib.h>
#include <string.h>

/* ---- Pool element sizes & stock offsets ----------------------------- */
#define UC_SZ_P1_STATE       0x2Cu
#define UC_SZ_P2_MAIN        0x2D8u
#define UC_SZ_P3_TABLEB      0x90u
#define UC_SZ_P4_NODE        0x0Cu
#define UC_SZ_P5_WEAPON      0xA4u
#define UC_SZ_P8_STOCK       0x1EB8u
#define UC_SZ_P8_REC         0x30u
#define UC_P8_TAIL_ABS_OFF   0x1C38u  /* 0x4BBC - 0x2F84 */

#define UC_STOCK_P1_DISP     0x00032200u
#define UC_STOCK_P2_DISP     0x00001410u
#define UC_STOCK_P3_DISP     0x0000FB40u
#define UC_STOCK_P4_DISP     0x00027AC4u
#define UC_STOCK_P5_DISP     0x00024CD0u
#define UC_STOCK_P7_DISP     0x00054600u

#define UC_MAX_SITES         1536u
#define UC_MAX_JOURNAL       1024

/* ---- Live CE-inspectable telemetry block ---------------------------- */
typedef struct {
    char     magic[16];          /* "SM5MOD_UNITCAP1" */
    uint32_t active;
    uint32_t cap_n;
    uint32_t horse_base;
    uint32_t p50_base;
    uint32_t n_wpn;
    uint32_t n_actlist;
    uint32_t n_rec;
    uint32_t reserve_2p;

    uint32_t ext_arena;
    uint32_t ext_arena_bytes;
    uint32_t ext_p1_states;
    uint32_t ext_p1_ids;
    uint32_t ext_p2_main;
    uint32_t ext_p3_tableb;
    uint32_t ext_p4_nodes;
    uint32_t ext_p5_wpn;
    uint32_t ext_p6_actlist;
    uint32_t ext_p7_camp;
    uint32_t ext_p8_actrec;

    uint32_t cur_stage_ctx;
    uint32_t cur_act_data;
    uint32_t cur_bs;
    uint32_t cur_camp;
    uint32_t cur_bh;

    uint32_t ext_matbank0;
    uint32_t ext_matbank1;
    uint32_t ext_matbank_bytes;
    uint32_t ext_p9_qtree;
    uint32_t n_qtree;
    uint32_t ext_p10a_melee;
    uint32_t ext_p10b_bullet;

    uint32_t n_stagectx_ctor;
    uint32_t n_stagectx_dtor;
    uint32_t n_initbuf;
    uint32_t n_midsave_load;
    uint32_t n_midsave_save_rows;
    uint32_t n_midsave_save_pbr;
    uint32_t n_actcont_ctor;
    uint32_t n_actcont_dtor;
    uint32_t n_actcont_reset;
    uint32_t n_bs_ctor;
    uint32_t n_bs_dtor;
    uint32_t n_camp_init;
    uint32_t n_bh_init;
    uint32_t n_comp_matbank_bind;
    uint32_t mm_drops;
    uint32_t mm_evicts;
    uint32_t qtree_drops;
    uint32_t p10a_oob;
    uint32_t p10b_oob;
    uint32_t reloc_errors;
} uc_diag_t;

__attribute__((used))
volatile uc_diag_t g_uc_diag = {
    "SM5MOD_UNITCAP1",
    0, 150, 150, 250, 300, 600, 300, 75,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0,
    0, 0, 0, 0, 4096, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};

/* ---- INI / Param configuration -------------------------------------- */
static int g_cfg_unit_cap     = 1024;/* 0=Off, 1=150 externalized, 150..1024=N */
static int g_cfg_horse_base   = 0;   /* 0=auto (N) */
static int g_cfg_wpn_cap      = 0;   /* 0=auto (2*N) */
static int g_cfg_actrec_cap   = 0;   /* 0=auto (max(300, N)) */
static int g_cfg_reserve_2p   = -1;  /* -1=auto (75) */
static int g_cfg_matbank_mb   = 0;   /* 0=auto */

static const sm5_param_t k_unitcap_params[] = {
    {
        .section = "Unit", .key = "UnitCap", .env_alias = "SM5GFX_UNITCAP",
        .label = "Active Unit Capacity",
        .tooltip = "0=Stock(150), 1=Externalize@150, 150..1024=Active human unit cap. [Experimental] Values >150 may affect game logic (spawning, AI, battle events).",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_EXPERIMENTAL,
        .value_ptr = &g_cfg_unit_cap, .def_val = 1024, .min_val = 0, .max_val = 1024, .step = 50
    },
    {
        .section = "Unit", .key = "HorseBase", .env_alias = "SM5GFX_UNITCAP_HORSE_BASE",
        .label = "Horse Slot ID Base",
        .tooltip = "0=Auto (=UnitCap); >=UnitCap overrides horse ID base",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_horse_base, .def_val = 0, .min_val = 0, .max_val = 2048, .step = 1
    },
    {
        .section = "Unit", .key = "WeaponCap", .env_alias = "SM5GFX_UNITCAP_WPN",
        .label = "Weapon Pool Capacity",
        .tooltip = "0=Auto (2 * UnitCap); max 4096",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_wpn_cap, .def_val = 0, .min_val = 0, .max_val = 4096, .step = 50
    },
    {
        .section = "Unit", .key = "ActionRecCap", .env_alias = "SM5GFX_UNITCAP_REC",
        .label = "ActionRecord Capacity",
        .tooltip = "0=Auto (max(300, UnitCap)); max 2048",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_actrec_cap, .def_val = 0, .min_val = 0, .max_val = 2048, .step = 50
    },
    {
        .section = "Unit", .key = "Reserve2P", .env_alias = "SM5GFX_UNITCAP_2P_RESERVE",
        .label = "2P Split-Screen Reserve",
        .tooltip = "-1=Auto (75); 0..127 slots reserved in 2P mode",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_reserve_2p, .def_val = -1, .min_val = -1, .max_val = 127, .step = 5
    },
    {
        .section = "Unit", .key = "MatBankMB", .env_alias = "SM5GFX_UNITCAP_MATBANK_MB",
        .label = "Skinning Matrix Bank (MiB)",
        .tooltip = "0=Auto (20 KiB/unit, min 4.5 MiB); 5..64 MiB per double-buffer bank",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_matbank_mb, .def_val = 0, .min_val = 0, .max_val = 64, .step = 1
    }
};

/* ---- Runtime state & asm-shared globals ----------------------------- */
static uint8_t  *g_arena          = NULL;
static uint32_t  g_arena_bytes    = 0;
static uint8_t  *g_matbank_alloc  = NULL;
static uint32_t  g_matbank_bytes  = 0x480000u;
static intptr_t  g_rebase_delta   = 0;

uint32_t __attribute__((used)) g_uc_n             = 150u;
static uint32_t g_uc_horse_base                   = 150u;
static uint32_t g_uc_p50_base                     = 250u;
static uint32_t g_uc_n_wpn                        = 300u;
static uint32_t g_uc_n_rec                        = 300u;
static uint32_t g_uc_reserve_2p                   = 75u;
static int      g_uc_active                       = 0;

uint32_t __attribute__((used)) g_uc_n_actlist      = 600u;
uint32_t __attribute__((used)) g_uc_n_qtree        = 4096u;
void    *__attribute__((used)) g_uc_ext_p1_states  = NULL;
int     *__attribute__((used)) g_uc_ext_p1_ids     = NULL;
void    *__attribute__((used)) g_uc_ext_p2_main    = NULL;
void    *__attribute__((used)) g_uc_ext_p3_tableb  = NULL;
void    *__attribute__((used)) g_uc_ext_p4_nodes   = NULL;
void    *__attribute__((used)) g_uc_ext_p5_wpn     = NULL;
void   **__attribute__((used)) g_uc_ext_p6_actlist = NULL;
void    *__attribute__((used)) g_uc_ext_p7_camp    = NULL;
void    *__attribute__((used)) g_uc_ext_p8_actrec  = NULL;
void    *__attribute__((used)) g_uc_ext_p9_qtree   = NULL;
void    *__attribute__((used)) g_uc_ext_p10a       = NULL;
void    *__attribute__((used)) g_uc_ext_p10b       = NULL;
void    *__attribute__((used)) g_uc_ext_matbank[2] = { NULL, NULL };

uint32_t __attribute__((used)) g_uc_mm_drops       = 0;
uint32_t __attribute__((used)) g_uc_mm_evicts      = 0;
uint32_t __attribute__((used)) g_uc_qtree_drops    = 0;
uint32_t __attribute__((used)) g_uc_p10a_oob       = 0;
uint32_t __attribute__((used)) g_uc_p10b_oob       = 0;

/* Trampoline pointers & resume targets (populated from g_va.unit.* at install) */
void *__attribute__((used)) g_uc_tramp_stagectx_ctor    = NULL;
void *__attribute__((used)) g_uc_tramp_stagectx_dtor    = NULL;
void *__attribute__((used)) g_uc_tramp_midsave_row_save = NULL;
void *__attribute__((used)) g_uc_tramp_midsave_pbr_save = NULL;
void *__attribute__((used)) g_uc_tramp_actcont_ctor     = NULL;
void *__attribute__((used)) g_uc_tramp_actcont_dtor     = NULL;
void *__attribute__((used)) g_uc_tramp_actcont_soft     = NULL;
void *__attribute__((used)) g_uc_tramp_actcont_hard     = NULL;
void *__attribute__((used)) g_uc_tramp_bs_ctor          = NULL;
void *__attribute__((used)) g_uc_tramp_bs_dtor          = NULL;
void *__attribute__((used)) g_uc_tramp_campdata_init    = NULL;
void *__attribute__((used)) g_uc_tramp_bh_init          = NULL;
void *__attribute__((used)) g_uc_tramp_comp_release     = NULL;
void *__attribute__((used)) g_uc_tramp_p10b_init        = NULL;

uintptr_t __attribute__((used)) g_uc_ret_midsave_load   = 0;
uintptr_t __attribute__((used)) g_uc_ret_p4_relink      = 0;
uintptr_t __attribute__((used)) g_uc_ret_p9_ecx         = 0;
uintptr_t __attribute__((used)) g_uc_ret_p9_eax         = 0;
uintptr_t __attribute__((used)) g_uc_ret_p10b_test      = 0;
uintptr_t __attribute__((used)) g_uc_ret_p10b_set       = 0;
uintptr_t __attribute__((used)) g_uc_ret_comp_matbank   = 0;
uintptr_t __attribute__((used)) g_uc_ret_p10a_test      = 0;
uintptr_t __attribute__((used)) g_uc_ret_p10a_set1      = 0;
uintptr_t __attribute__((used)) g_uc_ret_p10a_set2      = 0;
uintptr_t __attribute__((used)) g_uc_ret_p10a_clear     = 0;
uintptr_t __attribute__((used)) g_uc_ret_mm_off         = 0;
uintptr_t __attribute__((used)) g_uc_ret_mm_mob         = 0;
uintptr_t __attribute__((used)) g_uc_ret_mm_skip        = 0;
uintptr_t __attribute__((used)) g_uc_fn_qpush           = 0;

/* Runtime relocation cur_val tracking indexed by flat g_va.uc_sites[] index */
static uint32_t g_uc_cur_vals[UC_MAX_SITES];

/* Atomic boot patch journal for 100% reverse-order rollback */
typedef struct {
    uintptr_t va;
    uint8_t   len;
    uint8_t   orig[24];
} uc_journal_entry_t;

static uc_journal_entry_t g_journal[UC_MAX_JOURNAL];
static int                g_journal_cnt = 0;

/* ---- Custom hook & inline-patch descriptors (42 sites, masked) ------ */
enum {
    CS_STAGECTX_CTOR = 0,
    CS_STAGECTX_DTOR,
    CS_INITBUF_POST,
    CS_MIDSAVE_LOAD,
    CS_MIDSAVE_ROW_SAVE,
    CS_MIDSAVE_PBR_SAVE,
    CS_ACTCONT_CTOR,
    CS_ACTCONT_DTOR,
    CS_ACTCONT_SOFT,
    CS_ACTCONT_HARD,
    CS_BS_CTOR,
    CS_BS_DTOR,
    CS_CAMPDATA_INIT,
    CS_BH_INIT,
    CS_P4_RESET_ALL,
    CS_P4_RESET_RELNK,
    CS_P4_RELINK_HOOK,
    CS_P6_INS_0,
    CS_P6_INS_1,
    CS_P6_INS_2,
    CS_P6_REM,
    CS_MINIMAP_GUARD,
    CS_GUARD_2P_SETZ,
    CS_COMP_COORD0_EFF,
    CS_COMP_COORD0_SLOT,
    CS_COMP_COORD2_EFF,
    CS_COMP_COORD2_SLOT,
    CS_COMP_MATBANK,
    CS_COMP_MODEL_225,
    CS_COMP_MODEL_675,
    CS_COMP_MODEL_450,
    CS_COMP_RELEASE,
    CS_STAGECTX_SCRATCH,
    CS_P9_QTREE_ECX,
    CS_P9_QTREE_EAX,
    CS_P10A_CLEAR,
    CS_P10A_TEST,
    CS_P10A_SET1,
    CS_P10A_SET2,
    CS_P10B_INIT,
    CS_P10B_TEST,
    CS_P10B_SET,
    CS_COUNT
};

typedef struct {
    const char *name;
    uintptr_t   va;
    uint8_t     len;
    uint8_t     orig[24];
    uint8_t     mask[24];
} uc_custom_site_t;

static uc_custom_site_t g_cs[CS_COUNT];

/* ---- Forward declarations of asm stubs & C callbacks ---------------- */
extern void uc_hook_stagectx_ctor(void);
extern void uc_hook_stagectx_dtor(void);
extern void uc_hook_initbuf_post(void);
extern void uc_hook_midsave_load(void);
extern void uc_hook_midsave_row_save(void);
extern void uc_hook_midsave_pbr_save(void);
extern void uc_hook_actcont_ctor(void);
extern void uc_hook_actcont_dtor(void);
extern void uc_hook_actcont_soft(void);
extern void uc_hook_actcont_hard(void);
extern void uc_hook_bs_ctor(void);
extern void uc_hook_bs_dtor(void);
extern void uc_hook_campdata_init(void);
extern void uc_hook_bh_init(void);
extern void uc_hook_comp_matbanks(void);
extern void uc_hook_comp_release(void);
extern void uc_p4_relink_stub(void);
extern void uc_p6_remove_act(void);
extern void uc_p9_qtree_alloc_ecx(void);
extern void uc_p9_qtree_alloc_eax(void);
extern void uc_p10a_clear_stub(void);
extern void uc_p10a_test_stub(void);
extern void uc_p10a_set1_stub(void);
extern void uc_p10a_set2_stub(void);
extern void uc_p10b_init_stub(void);
extern void uc_p10b_test_stub(void);
extern void uc_p10b_set_stub(void);
extern void uc_minimap_guard_stub(void);
extern void uc_call_queue_push(void *p_init_buffers, uint32_t state_id);

void __attribute__((used, target("no-sse,fpmath=387"))) uc_on_stagectx_ctor(void *p_stage_ctx);
void __attribute__((used, target("no-sse,fpmath=387"))) uc_on_stagectx_dtor(void *p_stage_ctx);
void __attribute__((used, target("no-sse,fpmath=387"))) uc_on_initbuf_post(void *p_buffers);
void __attribute__((used, target("no-sse,fpmath=387"))) uc_on_midsave_load_post(void *p_stage_ctx);
void __attribute__((used, target("no-sse,fpmath=387"))) uc_on_midsave_row_save_post(void *p_save_dst, void *p_row);
void __attribute__((used, target("no-sse,fpmath=387"))) uc_on_midsave_pbr_save_post(void *p_save_rec);
void __attribute__((used, target("no-sse,fpmath=387"))) uc_on_actcont_ctor(void *p_act_data);
void __attribute__((used, target("no-sse,fpmath=387"))) uc_on_actcont_dtor(void *p_act_data);
void __attribute__((used, target("no-sse,fpmath=387"))) uc_on_actcont_reset(void *p_act_data);
void __attribute__((used, target("no-sse,fpmath=387"))) uc_on_bs_ctor(void *p_bs);
void __attribute__((used, target("no-sse,fpmath=387"))) uc_on_bs_dtor(void *p_bs);
void __attribute__((used, target("no-sse,fpmath=387"))) uc_on_campdata_init(void *p_camp_data);
void __attribute__((used, target("no-sse,fpmath=387"))) uc_on_campdata_init_post(void *p_camp_data);
void __attribute__((used, target("no-sse,fpmath=387"))) uc_on_bh_init(void *p_bh);
void __attribute__((used, target("no-sse,fpmath=387"))) uc_on_comp_matbanks(void *p_comp);
void __attribute__((used, target("no-sse,fpmath=387"))) uc_on_comp_release(void *p_comp);

/* ---- Low-level helpers ---------------------------------------------- */
static inline uintptr_t uc_site_va(const struct uc_site *s)
{
    return (uintptr_t)((intptr_t)s->va + g_rebase_delta);
}

static inline void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static inline uint32_t align64(uint32_t x)
{
    return (x + 63u) & ~63u;
}

/* Direct code write used for runtime disp32 relocations and atomic rollback */
static int uc_write_code_bytes(uintptr_t va, const uint8_t *data, size_t len)
{
    uint8_t *dst = (uint8_t *)va;
    DWORD old_prot = 0;

    if (!VirtualProtect(dst, len, PAGE_EXECUTE_READWRITE, &old_prot)) {
        SM5_LOGE("unitcap", "VirtualProtect failed @ 0x%08X (len=%u err=%lu)",
                 (unsigned)va, (unsigned)len, (unsigned long)GetLastError());
        return 0;
    }
    memcpy(dst, data, len);
    VirtualProtect(dst, len, old_prot, &old_prot);
    FlushInstructionCache(GetCurrentProcess(), dst, len);
    if (memcmp(dst, data, len) != 0) {
        SM5_LOGE("unitcap", "readback verify failed @ 0x%08X (len=%u)",
                 (unsigned)va, (unsigned)len);
        return 0;
    }
    return 1;
}

static uint32_t g_boot_hook_mark = 0;

static int boot_patch_masked(uintptr_t va, const uint8_t *expect,
                             const uint8_t *mask, const uint8_t *repl,
                             size_t len, const char *tag)
{
    const uint8_t *dst = (const uint8_t *)va;

    if (len == 0 || len > 24u || g_journal_cnt >= UC_MAX_JOURNAL) {
        SM5_LOGE("unitcap", "boot_patch limit @ 0x%08X (%s)", (unsigned)va, tag);
        return 0;
    }
    if (!sm5_hook_verify_masked(va, expect, mask, len)) {
        SM5_LOGE("unitcap", "boot_patch mismatch @ 0x%08X (%s)", (unsigned)va, tag);
        return 0;
    }
    g_journal[g_journal_cnt].va  = va;
    g_journal[g_journal_cnt].len = (uint8_t)len;
    memcpy(g_journal[g_journal_cnt].orig, dst, len);

    if (!sm5_hook_write_bytes(va, repl, len, tag, SM5_HOOK_FLAG_NONE)) {
        SM5_LOGE("unitcap", "boot_patch write failed @ 0x%08X (%s)", (unsigned)va, tag);
        return 0;
    }
    g_journal_cnt++;
    return 1;
}

static void boot_rollback(void)
{
    int i;
    SM5_LOGW("unitcap", "rolling back %d boot patch(es)...", g_journal_cnt);
    for (i = g_journal_cnt - 1; i >= 0; --i) {
        uc_write_code_bytes(g_journal[i].va, g_journal[i].orig, g_journal[i].len);
    }
    g_journal_cnt = 0;
    sm5_hook_rollback_regions(g_boot_hook_mark);
}

static int boot_patch_imm(const struct uc_site *s, uint32_t new_val, const char *tag)
{
    uint8_t repl[16];
    uintptr_t va = uc_site_va(s);

    if (s->len > 16u || (uint32_t)s->op_off + (uint32_t)s->op_sz > (uint32_t)s->len) {
        SM5_LOGE("unitcap", "invalid site metadata @ 0x%08X (%s)", (unsigned)va, tag);
        return 0;
    }
    if (new_val == s->stock_val)
        return 1;
    memcpy(repl, s->orig, s->len);
    if (s->op_sz == 4u) {
        put32(repl + s->op_off, new_val);
    } else if (s->op_sz == 2u) {
        put16(repl + s->op_off, new_val);
    } else if (s->op_sz == 1u) {
        repl[s->op_off] = (uint8_t)(new_val & 0xFFu);
    } else {
        SM5_LOGE("unitcap", "unsupported op_sz=%u @ 0x%08X (%s)", s->op_sz, (unsigned)va, tag);
        return 0;
    }
    return boot_patch_masked(va, s->orig, NULL, repl, s->len, tag);
}

static void *alloc_trampoline(const uc_custom_site_t *cs)
{
    uint8_t *t = sm5_hook_arena_alloc((size_t)cs->len + 5u);
    uintptr_t resume_va = cs->va + (uintptr_t)cs->len;
    uint32_t rel;

    if (!t)
        return NULL;

    /* Copy actual live bytes (so masked abs32/EH operands stay exact per EXE) */
    memcpy(t, (const void *)cs->va, cs->len);
    t[cs->len] = 0xE9u;
    rel = (uint32_t)(resume_va - ((uintptr_t)(t + cs->len) + 5u));
    put32(t + cs->len + 1u, rel);
    FlushInstructionCache(GetCurrentProcess(), t, (size_t)cs->len + 5u);
    return (void *)t;
}

static int boot_install_jmp(const uc_custom_site_t *cs, void *target)
{
    uint8_t repl[24];
    uint32_t rel;

    if (cs->len < 5u || cs->len > 24u)
        return 0;
    memset(repl, 0x90, cs->len);
    repl[0] = 0xE9u;
    rel = (uint32_t)((uintptr_t)target - (cs->va + 5u));
    put32(repl + 1u, rel);
    return boot_patch_masked(cs->va, cs->orig, cs->mask, repl, cs->len, cs->name);
}

/* ---- Runtime displacement relocation with 100% opcode + cur_val check */
static int reloc_one_disp32(const struct uc_site *s, uint32_t *p_cur_val,
                            uint32_t new_val, const char *pool_tag)
{
    uintptr_t va = uc_site_va(s);
    const uint8_t *mem = (const uint8_t *)va;
    uint8_t b4[4];
    uint32_t i, actual_val;

    if (s->op_sz != 4u || s->len > 16u) {
        SM5_LOGE("unitcap", "%s: bad site 0x%08X", pool_tag, (unsigned)va);
        g_uc_diag.reloc_errors++;
        return 0;
    }
    for (i = 0; i < s->len; ++i) {
        if (i >= s->op_off && i < (uint32_t)(s->op_off + 4u))
            continue;
        if (mem[i] != s->orig[i]) {
            SM5_LOGE("unitcap", "%s: opcode mismatch @ 0x%08X byte[%u] got=%02X exp=%02X",
                     pool_tag, (unsigned)va, i, mem[i], s->orig[i]);
            g_uc_diag.reloc_errors++;
            return 0;
        }
    }
    actual_val = get32(mem + s->op_off);
    if (actual_val != *p_cur_val) {
        SM5_LOGE("unitcap", "%s: cur_val mismatch @ 0x%08X got=%08X exp=%08X",
                 pool_tag, (unsigned)va, actual_val, *p_cur_val);
        g_uc_diag.reloc_errors++;
        return 0;
    }
    if (new_val == actual_val)
        return 1;

    put32(b4, new_val);
    if (!uc_write_code_bytes(va + s->op_off, b4, 4u)) {
        g_uc_diag.reloc_errors++;
        return 0;
    }
    *p_cur_val = new_val;
    return 1;
}

static int reloc_kind(uint8_t kind, uint32_t base_obj, uint32_t ext_base,
                      uint32_t stock_base_off, uintptr_t skip_va1, uintptr_t skip_va2,
                      const char *pool_tag)
{
    uint32_t prev_idx[256];
    uint32_t prev_val[256];
    uint32_t n_mod = 0u;
    uint32_t base_disp = ext_base - base_obj;
    uint32_t i;
    int ok = 0;

    for (i = 0; i < g_va.uc_site_count; ++i) {
        const struct uc_site *s = &g_va.uc_sites[i];
        uintptr_t va;
        uint32_t new_disp;

        if (s->kind != kind)
            continue;
        va = uc_site_va(s);
        if (va == skip_va1 || va == skip_va2)
            continue;
        if (n_mod >= 256u) {
            SM5_LOGE("unitcap", "%s: relocated site count exceeds 256", pool_tag);
            goto rollback;
        }
        prev_idx[n_mod] = i;
        prev_val[n_mod] = g_uc_cur_vals[i];
        new_disp = base_disp + (s->stock_val - stock_base_off);
        if (!reloc_one_disp32(s, &g_uc_cur_vals[i], new_disp, pool_tag))
            goto rollback;
        n_mod++;
        ok++;
    }
    return ok;

rollback:
    SM5_LOGW("unitcap", "%s: rolling back %u relocated site(s)", pool_tag, n_mod);
    while (n_mod > 0u) {
        uint32_t idx;
        --n_mod;
        idx = prev_idx[n_mod];
        if (g_uc_cur_vals[idx] != prev_val[n_mod]) {
            const struct uc_site *s = &g_va.uc_sites[idx];
            uint8_t b4[4];
            put32(b4, prev_val[n_mod]);
            uc_write_code_bytes(uc_site_va(s) + s->op_off, b4, 4u);
            g_uc_cur_vals[idx] = prev_val[n_mod];
        }
    }
    return 0;
}

static int reloc_p8_for_bh(void *p_bh, uint32_t *out_total)
{
    uint32_t prev_idx[32];
    uint32_t prev_val[32];
    uint32_t n_mod = 0u, total = 0u;
    uint32_t obj = (uint32_t)(uintptr_t)p_bh;
    uint32_t ext = (uint32_t)(uintptr_t)g_uc_ext_p8_actrec;
    uint32_t delta_rec = (g_uc_n_rec - 150u) * UC_SZ_P8_REC;
    uint32_t i;

    for (i = 0; i < g_va.uc_site_count; ++i) {
        const struct uc_site *s = &g_va.uc_sites[i];
        uint32_t new_disp;

        if (s->kind == UC_K_DISP_P8_BASE) {
            new_disp = ext - obj;
        } else if (s->kind == UC_K_DISP_P8_TAIL_ABS) {
            new_disp = (ext + UC_P8_TAIL_ABS_OFF + delta_rec) - obj;
        } else {
            continue;
        }
        total++;
        if (n_mod >= 32u)
            goto rollback_p8;
        prev_idx[n_mod] = i;
        prev_val[n_mod] = g_uc_cur_vals[i];
        if (!reloc_one_disp32(s, &g_uc_cur_vals[i], new_disp, "P8"))
            goto rollback_p8;
        n_mod++;
    }
    g_uc_diag.cur_bh = obj;
    if (out_total) *out_total = total;
    return (int)n_mod;

rollback_p8:
    while (n_mod > 0u) {
        uint32_t idx;
        --n_mod;
        idx = prev_idx[n_mod];
        if (g_uc_cur_vals[idx] != prev_val[n_mod]) {
            const struct uc_site *s = &g_va.uc_sites[idx];
            uint8_t b4[4];
            put32(b4, prev_val[n_mod]);
            uc_write_code_bytes(uc_site_va(s) + s->op_off, b4, 4u);
            g_uc_cur_vals[idx] = prev_val[n_mod];
        }
    }
    if (out_total) *out_total = total;
    return 0;
}

/* ---- Lifecycle callbacks (called from asm hooks) -------------------- */
void uc_on_stagectx_ctor(void *p_stage_ctx)
{
    uint32_t obj = (uint32_t)(uintptr_t)p_stage_ctx;
    int n_patched;

    memset(g_uc_ext_p1_states, 0, (size_t)g_uc_n * UC_SZ_P1_STATE);
    n_patched = reloc_kind(UC_K_DISP_P1_STATES, obj,
                           (uint32_t)(uintptr_t)g_uc_ext_p1_states,
                           UC_STOCK_P1_DISP, 0u, 0u, "P1");
    g_uc_diag.cur_stage_ctx = obj;
    g_uc_diag.n_stagectx_ctor++;
    SM5_LOGI("unitcap", "P1 StageCtx_Ctor: obj=0x%08X ext=0x%08X sites=%d",
             obj, (unsigned)(uintptr_t)g_uc_ext_p1_states, n_patched);
}

void uc_on_stagectx_dtor(void *p_stage_ctx)
{
    uint32_t obj = (uint32_t)(uintptr_t)p_stage_ctx;
    g_uc_diag.mm_drops    = g_uc_mm_drops;
    g_uc_diag.mm_evicts   = g_uc_mm_evicts;
    g_uc_diag.qtree_drops = g_uc_qtree_drops;
    g_uc_diag.p10a_oob    = g_uc_p10a_oob;
    g_uc_diag.p10b_oob    = g_uc_p10b_oob;
    g_uc_diag.n_stagectx_dtor++;
    if (g_uc_diag.cur_stage_ctx == obj)
        g_uc_diag.cur_stage_ctx = 0;
    SM5_LOGI("unitcap", "P1 StageCtx_Dtor: obj=0x%08X (mm=%u/%u qtree=%u p10=%u/%u reloc_err=%u)",
             obj, g_uc_mm_drops, g_uc_mm_evicts, g_uc_qtree_drops,
             g_uc_p10a_oob, g_uc_p10b_oob, g_uc_diag.reloc_errors);
}

void uc_on_initbuf_post(void *p_buffers)
{
    uint8_t *b = (uint8_t *)p_buffers;
    uint32_t i;

    for (i = 0; i < g_uc_n; ++i)
        g_uc_ext_p1_ids[i] = (int)i;

    *(int **)(b + 0x258u)     = g_uc_ext_p1_ids;
    *(uint32_t *)(b + 0x25Cu) = g_uc_n;
    *(uint32_t *)(b + 0x260u) = g_uc_n;
    *(uint32_t *)(b + 0x264u) = 0u;
    *(uint8_t *)(b + 0x268u)  = 0u; /* b_state_owned = 0 so dtor never frees DLL arena */

    g_uc_diag.n_initbuf++;
    SM5_LOGD("unitcap", "P1b InitFreeIdBuffers: buf=0x%08X ext_ids=0x%08X cap=%u",
             (unsigned)(uintptr_t)p_buffers, (unsigned)(uintptr_t)g_uc_ext_p1_ids, g_uc_n);
}

void uc_on_midsave_load_post(void *p_stage_ctx)
{
    uint8_t *sc = (uint8_t *)p_stage_ctx;
    void *p_init_buffers = (void *)(sc + 0x34F34u);
    uint32_t i, fixed_rows = 0u, fixed_pbr = 0u;

    g_uc_diag.n_midsave_load++;
    if (g_uc_n > 150u) {
        uint8_t *pbr = *(uint8_t *const *)g_va.unit.dat_pbr_ptr;
        if (sm5_is_valid_ptr(pbr)) {
            for (i = 0u; i < 2u; ++i) {
                uint32_t *p_sid = (uint32_t *)(pbr + i * 0xF8u + 0xA0u);
                uint32_t *p_tid = (uint32_t *)(pbr + i * 0xF8u + 0xA8u);
                if (*p_sid >= 150u) { *p_sid = g_uc_n; fixed_pbr++; }
                if (*p_tid >= 150u) { *p_tid = g_uc_n; fixed_pbr++; }
            }
        }
        for (i = 0u; i < 300u; ++i) {
            uint32_t *p_sub_idx = (uint32_t *)(sc + 0x5020u + i * 0x268u + 0x34u);
            if (*p_sub_idx >= 150u) {
                *p_sub_idx = g_uc_n;
                fixed_rows++;
            }
        }
        for (i = 150u; i < g_uc_n; ++i)
            uc_call_queue_push(p_init_buffers, i);
    }
    SM5_LOGI("unitcap", "MidSave load: stage=0x%08X fixed_pbr=%u fixed_rows=%u pushed=%u",
             (unsigned)(uintptr_t)p_stage_ctx, fixed_pbr, fixed_rows,
             g_uc_n > 150u ? (g_uc_n - 150u) : 0u);
}

void uc_on_midsave_pbr_save_post(void *p_save_rec)
{
    uint8_t *rec = (uint8_t *)p_save_rec;

    g_uc_diag.n_midsave_save_pbr++;
    if (!sm5_is_valid_ptr(rec) || g_uc_n <= 150u)
        return;

    if (*(uint16_t *)(rec + 0x74u) >= 150u)
        *(uint16_t *)(rec + 0x74u) = 150u;
    if (*(uint16_t *)(rec + 0x76u) >= 150u)
        *(uint16_t *)(rec + 0x76u) = 150u;
}

void uc_on_midsave_row_save_post(void *p_save_dst, void *p_row)
{
    uint8_t *dst = (uint8_t *)p_save_dst;
    const uint8_t *row = (const uint8_t *)p_row;
    const uint8_t *ring_head;
    const uint8_t *node;
    uint16_t *slots;
    uint32_t saved_f14, ring_cnt, guard, written = 0u;

    g_uc_diag.n_midsave_save_rows++;
    if (!sm5_is_valid_ptr(dst) || !sm5_is_valid_ptr(row) || g_uc_n <= 150u)
        return;

    if (*(uint16_t *)(dst + 0x18u) >= 150u)
        *(uint16_t *)(dst + 0x18u) = 150u;

    slots = (uint16_t *)(dst + 0x20u);
    for (guard = 0u; guard < 30u; ++guard)
        slots[guard] = 150u;

    saved_f14 = *(uint32_t *)(dst + 0x10u);
    ring_head = row + 0x234u;
    ring_cnt  = *(const uint32_t *)(row + 0x248u);
    if (ring_cnt != 0u) {
        node = *(const uint8_t *const *)(row + 0x23Cu);
        for (guard = 0u; sm5_is_valid_ptr(node) && node != ring_head && guard < 32u; ++guard) {
            const uint8_t *sub = *(const uint8_t *const *)node;
            if (sm5_is_valid_ptr(sub)) {
                uint32_t sid = *(const uint32_t *)(sub + 0x0Cu);
                uint32_t bit = *(const uint32_t *)(sub + 0x18u);
                if (sid < 150u) {
                    if (written < 30u)
                        slots[written++] = (uint16_t)sid;
                } else {
                    if (bit < 32u)
                        saved_f14 &= ~(1u << bit);
                }
            }
            node = *(const uint8_t *const *)(node + 8u);
        }
    }
    *(uint32_t *)(dst + 0x10u) = saved_f14;
}

static void bind_act_container(void *p_act_data, const char *reason)
{
    uint32_t obj = (uint32_t)(uintptr_t)p_act_data;
    int n_p2, n_p5;

    n_p2 = reloc_kind(UC_K_DISP_P2_MAIN, obj,
                      (uint32_t)(uintptr_t)g_uc_ext_p2_main,
                      UC_STOCK_P2_DISP, 0u, 0u, "P2");
    n_p5 = reloc_kind(UC_K_DISP_P5_WPN300, obj,
                      (uint32_t)(uintptr_t)g_uc_ext_p5_wpn,
                      UC_STOCK_P5_DISP, 0u, 0u, "P5");
    g_uc_diag.cur_act_data = obj;
    SM5_LOGI("unitcap", "P2/P5/P6 %s: act_data=0x%08X p2=%d p5=%d",
             reason, obj, n_p2, n_p5);
}

void uc_on_actcont_ctor(void *p_act_data)
{
    memset(g_uc_ext_p2_main, 0, (size_t)g_uc_n * UC_SZ_P2_MAIN);
    memset(g_uc_ext_p5_wpn, 0, (size_t)g_uc_n_wpn * UC_SZ_P5_WEAPON);
    memset(g_uc_ext_p6_actlist, 0, (size_t)(g_uc_n_actlist + 1u) * sizeof(void *));
    memset(g_uc_ext_p10a, 0, (size_t)g_uc_n * 256u);
    memset(g_uc_ext_p10b, 0, 100u * 128u);
    bind_act_container(p_act_data, "CActContainer_ctor");
    g_uc_diag.n_actcont_ctor++;
}

void uc_on_actcont_dtor(void *p_act_data)
{
    uint32_t obj = (uint32_t)(uintptr_t)p_act_data;
    memset(g_uc_ext_p6_actlist, 0, (size_t)(g_uc_n_actlist + 1u) * sizeof(void *));
    memset(g_uc_ext_p10a, 0, (size_t)g_uc_n * 256u);
    memset(g_uc_ext_p10b, 0, 100u * 128u);
    g_uc_diag.n_actcont_dtor++;
    if (g_uc_diag.cur_act_data == obj)
        g_uc_diag.cur_act_data = 0;
    SM5_LOGD("unitcap", "P2/P5/P6 CActContainer_dtor: act_data=0x%08X", obj);
}

void uc_on_actcont_reset(void *p_act_data)
{
    uint32_t obj = (uint32_t)(uintptr_t)p_act_data;
    if (g_uc_diag.cur_act_data != obj)
        bind_act_container(p_act_data, "CActContainer_rebind");
    memset(g_uc_ext_p6_actlist, 0, (size_t)(g_uc_n_actlist + 1u) * sizeof(void *));
    memset(g_uc_ext_p10a, 0, (size_t)g_uc_n * 256u);
    memset(g_uc_ext_p10b, 0, 100u * 128u);
    g_uc_diag.n_actcont_reset++;
}

void uc_on_bs_ctor(void *p_bs)
{
    uint32_t obj = (uint32_t)(uintptr_t)p_bs;
    uint32_t ext_p4 = (uint32_t)(uintptr_t)g_uc_ext_p4_nodes;
    int n_p3, ok_p4a = 0, ok_p4b = 0;
    uint32_t i;

    memset(g_uc_ext_p3_tableb, 0, (size_t)g_uc_n * UC_SZ_P3_TABLEB);
    memset(g_uc_ext_p4_nodes, 0, (size_t)g_uc_n * UC_SZ_P4_NODE);

    n_p3 = reloc_kind(UC_K_DISP_P3_TABLEB, obj,
                      (uint32_t)(uintptr_t)g_uc_ext_p3_tableb,
                      UC_STOCK_P3_DISP,
                      g_va.unit.va_uc_skip_p3_reloc[0],
                      g_va.unit.va_uc_skip_p3_reloc[1], "P3");

    for (i = 0; i < g_va.uc_site_count; ++i) {
        const struct uc_site *s = &g_va.uc_sites[i];
        uintptr_t va;
        if (s->kind != UC_K_P4_GRID_BASE)
            continue;
        va = uc_site_va(s);
        if (va == g_va.unit.va_uc_p4_unlink_p4) {
            ok_p4a = reloc_one_disp32(s, &g_uc_cur_vals[i], (ext_p4 + 4u) - obj, "P4-unlink+4");
        } else if (va == g_va.unit.va_uc_p4_unlink_p0) {
            ok_p4b = reloc_one_disp32(s, &g_uc_cur_vals[i], ext_p4 - obj, "P4-unlink+0");
        }
    }

    g_uc_diag.cur_bs = obj;
    g_uc_diag.n_bs_ctor++;
    SM5_LOGI("unitcap", "P3/P4 BattleSingleton_ctor: bs=0x%08X p3=%d p4_unlink=%d+%d",
             obj, n_p3, ok_p4a, ok_p4b);
}

void uc_on_bs_dtor(void *p_bs)
{
    uint32_t obj = (uint32_t)(uintptr_t)p_bs;
    g_uc_diag.n_bs_dtor++;
    if (g_uc_diag.cur_bs == obj)
        g_uc_diag.cur_bs = 0;
    SM5_LOGD("unitcap", "P3/P4 BattleSingleton_dtor: bs=0x%08X", obj);
}

void uc_on_campdata_init(void *p_camp_data)
{
    uint32_t obj = (uint32_t)(uintptr_t)p_camp_data;
    uint32_t new_disp = (uint32_t)(uintptr_t)g_uc_ext_p7_camp - obj;
    int ok = 0;
    uint32_t i;

    memset(g_uc_ext_p7_camp, 0, (size_t)4u * g_uc_n * sizeof(uint32_t));
    for (i = 0; i < g_va.uc_site_count; ++i) {
        if (g_va.uc_sites[i].kind == UC_K_P7_CAMP_BASE) {
            ok = reloc_one_disp32(&g_va.uc_sites[i], &g_uc_cur_vals[i], new_disp, "P7");
            break;
        }
    }
    g_uc_diag.cur_camp = obj;
    g_uc_diag.n_camp_init++;
    SM5_LOGI("unitcap", "P7 CampData_Init: camp=0x%08X ext=0x%08X ok=%d",
             obj, (unsigned)(uintptr_t)g_uc_ext_p7_camp, ok);
}

void uc_on_campdata_init_post(void *p_camp_data)
{
    uint8_t *camp = (uint8_t *)p_camp_data;
    const uint8_t *srun;
    uint32_t *q;
    int is_2p;

    if (!sm5_is_valid_ptr(camp) || g_uc_n <= 150u)
        return;

    q = (uint32_t *)(camp + 0x54FA0u);
    srun = *(const uint8_t *const *)g_va.unit.dat_stage_rt_ptr;
    is_2p = (sm5_is_valid_ptr(srun) && (srun[0] & 1u) != 0u) ? 1 : 0;

    if (!is_2p) {
        q[0] = (g_uc_n * 20u) / 150u;
        q[1] = (g_uc_n * 15u) / 150u;
        q[2] = (g_uc_n * 50u) / 150u;
        q[3] = (g_uc_n * 20u) / 150u;
    } else {
        uint32_t n2p = (g_uc_n > g_uc_reserve_2p) ? (g_uc_n - g_uc_reserve_2p) : 32u;
        q[0] = (n2p * 10u) / 75u;
        q[1] = (n2p *  5u) / 75u;
        q[2] = (n2p * 40u) / 75u;
        q[3] = (n2p * 10u) / 75u;
        while (q[0] + q[1] + q[2] + q[3] > (n2p * 85u) / 100u && q[2] > 10u)
            q[2]--;
    }
    SM5_LOGI("unitcap", "P7 quotas (%s): {%u, %u, %u, %u} (sum=%u / N=%u)",
             is_2p ? "2P" : "1P", q[0], q[1], q[2], q[3],
             q[0] + q[1] + q[2] + q[3], g_uc_n);
}

void uc_on_comp_matbanks(void *p_comp)
{
    uint32_t *d = (uint32_t *)p_comp;
    if (!sm5_is_valid_ptr(d) || !g_uc_ext_matbank[0] || !g_uc_ext_matbank[1])
        return;

    d[0] = (uint32_t)(uintptr_t)g_uc_ext_matbank[0];
    d[1] = 0u;
    d[2] = g_matbank_bytes;
    d[3] = (uint32_t)(uintptr_t)g_uc_ext_matbank[1];
    d[4] = 0u;
    d[5] = g_matbank_bytes;
    g_uc_diag.n_comp_matbank_bind++;
    SM5_LOGI("unitcap", "MatBanks bind: comp=0x%08X bank0=0x%08X bank1=0x%08X cap=%u KiB",
             (unsigned)(uintptr_t)p_comp, d[0], d[3], g_matbank_bytes / 1024u);
}

void uc_on_comp_release(void *p_comp)
{
    uint32_t *d = (uint32_t *)p_comp;
    if (!sm5_is_valid_ptr(d))
        return;
    if (d[0] == (uint32_t)(uintptr_t)g_uc_ext_matbank[0]) {
        d[0] = 0u; d[1] = 0u; d[2] = 0u;
    }
    if (d[3] == (uint32_t)(uintptr_t)g_uc_ext_matbank[1]) {
        d[3] = 0u; d[4] = 0u; d[5] = 0u;
    }
}

void uc_on_bh_init(void *p_bh)
{
    uint32_t p8_bytes = UC_SZ_P8_STOCK + (g_uc_n_rec - 150u) * UC_SZ_P8_REC;
    uint32_t total = 0u;
    int n_p8;

    memset(g_uc_ext_p8_actrec, 0, (size_t)p8_bytes);
    n_p8 = reloc_p8_for_bh(p_bh, &total);
    g_uc_diag.n_bh_init++;
    SM5_LOGI("unitcap", "P8 BattleHeap_InitGlobal: bh=0x%08X ext=0x%08X sites=%d/%u n_rec=%u",
             (unsigned)(uintptr_t)p_bh, (unsigned)(uintptr_t)g_uc_ext_p8_actrec,
             n_p8, total, g_uc_n_rec);
}

/* ---- Assembly stubs (GCC -masm=intel -m32) -------------------------- */
__asm__(
".text\n"

".globl _uc_call_queue_push\n"
"_uc_call_queue_push:\n"
"    push edi\n"
"    mov  ecx, dword ptr [esp+8]\n"
"    mov  edi, dword ptr [esp+12]\n"
"    call dword ptr [_g_uc_fn_qpush]\n"
"    pop  edi\n"
"    ret\n"

".globl _uc_hook_stagectx_ctor\n"
"_uc_hook_stagectx_ctor:\n"
"    pushad\n"
"    push dword ptr [esp+36]\n"
"    call _uc_on_stagectx_ctor\n"
"    add  esp, 4\n"
"    popad\n"
"    jmp  dword ptr [_g_uc_tramp_stagectx_ctor]\n"

".globl _uc_hook_stagectx_dtor\n"
"_uc_hook_stagectx_dtor:\n"
"    push dword ptr [esp+4]\n"
"    call dword ptr [_g_uc_tramp_stagectx_dtor]\n"
"    pushad\n"
"    push dword ptr [esp+36]\n"
"    call _uc_on_stagectx_dtor\n"
"    add  esp, 4\n"
"    popad\n"
"    ret  4\n"

".globl _uc_hook_initbuf_post\n"
"_uc_hook_initbuf_post:\n"
"    pushad\n"
"    push esi\n"
"    call _uc_on_initbuf_post\n"
"    add  esp, 4\n"
"    popad\n"
"    pop  edi\n"
"    pop  ebp\n"
"    pop  ebx\n"
"    pop  ecx\n"
"    ret\n"

".globl _uc_hook_midsave_load\n"
"_uc_hook_midsave_load:\n"
"    pushad\n"
"    push ebp\n"
"    call _uc_on_midsave_load_post\n"
"    add  esp, 4\n"
"    popad\n"
"    mov  eax, dword ptr [ebp+0x35650]\n"
"    jmp  dword ptr [_g_uc_ret_midsave_load]\n"

".globl _uc_hook_midsave_row_save\n"
"_uc_hook_midsave_row_save:\n"
"    push eax\n"
"    push ecx\n"
"    call dword ptr [_g_uc_tramp_midsave_row_save]\n"
"    pop  ecx\n"
"    pop  edx\n"
"    pushad\n"
"    push ecx\n"
"    push edx\n"
"    call _uc_on_midsave_row_save_post\n"
"    add  esp, 8\n"
"    popad\n"
"    ret\n"

".globl _uc_hook_midsave_pbr_save\n"
"_uc_hook_midsave_pbr_save:\n"
"    call dword ptr [_g_uc_tramp_midsave_pbr_save]\n"
"    pushad\n"
"    push esi\n"
"    call _uc_on_midsave_pbr_save_post\n"
"    add  esp, 4\n"
"    popad\n"
"    ret\n"

".globl _uc_hook_actcont_ctor\n"
"_uc_hook_actcont_ctor:\n"
"    pushad\n"
"    push dword ptr [esp+36]\n"
"    call _uc_on_actcont_ctor\n"
"    add  esp, 4\n"
"    popad\n"
"    jmp  dword ptr [_g_uc_tramp_actcont_ctor]\n"

".globl _uc_hook_actcont_dtor\n"
"_uc_hook_actcont_dtor:\n"
"    push dword ptr [esp+4]\n"
"    call dword ptr [_g_uc_tramp_actcont_dtor]\n"
"    pushad\n"
"    push dword ptr [esp+36]\n"
"    call _uc_on_actcont_dtor\n"
"    add  esp, 4\n"
"    popad\n"
"    ret  4\n"

".globl _uc_hook_actcont_soft\n"
"_uc_hook_actcont_soft:\n"
"    pushad\n"
"    push dword ptr [esp+36]\n"
"    call _uc_on_actcont_reset\n"
"    add  esp, 4\n"
"    popad\n"
"    jmp  dword ptr [_g_uc_tramp_actcont_soft]\n"

".globl _uc_hook_actcont_hard\n"
"_uc_hook_actcont_hard:\n"
"    pushad\n"
"    push dword ptr [esp+36]\n"
"    call _uc_on_actcont_reset\n"
"    add  esp, 4\n"
"    popad\n"
"    jmp  dword ptr [_g_uc_tramp_actcont_hard]\n"

".globl _uc_hook_bs_ctor\n"
"_uc_hook_bs_ctor:\n"
"    pushad\n"
"    push dword ptr [esp+36]\n"
"    call _uc_on_bs_ctor\n"
"    add  esp, 4\n"
"    popad\n"
"    jmp  dword ptr [_g_uc_tramp_bs_ctor]\n"

".globl _uc_hook_bs_dtor\n"
"_uc_hook_bs_dtor:\n"
"    push dword ptr [esp+4]\n"
"    call dword ptr [_g_uc_tramp_bs_dtor]\n"
"    pushad\n"
"    push dword ptr [esp+36]\n"
"    call _uc_on_bs_dtor\n"
"    add  esp, 4\n"
"    popad\n"
"    ret  4\n"

".globl _uc_hook_campdata_init\n"
"_uc_hook_campdata_init:\n"
"    pushad\n"
"    push esi\n"
"    call _uc_on_campdata_init\n"
"    add  esp, 4\n"
"    popad\n"
"    call dword ptr [_g_uc_tramp_campdata_init]\n"
"    pushad\n"
"    push esi\n"
"    call _uc_on_campdata_init_post\n"
"    add  esp, 4\n"
"    popad\n"
"    ret\n"

".globl _uc_hook_bh_init\n"
"_uc_hook_bh_init:\n"
"    pushad\n"
"    push dword ptr [esp+36]\n"
"    call _uc_on_bh_init\n"
"    add  esp, 4\n"
"    popad\n"
"    jmp  dword ptr [_g_uc_tramp_bh_init]\n"

".globl _uc_hook_comp_matbanks\n"
"_uc_hook_comp_matbanks:\n"
"    pushad\n"
"    push esi\n"
"    call _uc_on_comp_matbanks\n"
"    add  esp, 4\n"
"    popad\n"
"    jmp  dword ptr [_g_uc_ret_comp_matbank]\n"

".globl _uc_hook_comp_release\n"
"_uc_hook_comp_release:\n"
"    pushad\n"
"    push dword ptr [esp+36]\n"
"    call _uc_on_comp_release\n"
"    add  esp, 4\n"
"    popad\n"
"    jmp  dword ptr [_g_uc_tramp_comp_release]\n"

".globl _uc_p4_relink_stub\n"
"_uc_p4_relink_stub:\n"
"    lea  eax, [eax+eax*2]\n"
"    push esi\n"
"    mov  esi, dword ptr [_g_uc_ext_p4_nodes]\n"
"    lea  esi, [esi+eax*4]\n"
"    mov  ecx, dword ptr [esi+8]\n"
"    jmp  dword ptr [_g_uc_ret_p4_relink]\n"

".globl _uc_p6_remove_act\n"
"_uc_p6_remove_act:\n"
"    xor  eax, eax\n"
"    mov  ecx, dword ptr [_g_uc_ext_p6_actlist]\n"
"    mov  edx, dword ptr [_g_uc_n_actlist]\n"
"1:\n"
"    cmp  dword ptr [ecx+eax*4], 0\n"
"    je   4f\n"
"    cmp  dword ptr [ecx+eax*4], edi\n"
"    je   2f\n"
"    inc  eax\n"
"    cmp  eax, edx\n"
"    jl   1b\n"
"    ret\n"
"2:\n"
"    cmp  eax, edx\n"
"    jge  4f\n"
"    push ebx\n"
"3:\n"
"    cmp  dword ptr [ecx+eax*4], 0\n"
"    je   5f\n"
"    mov  ebx, dword ptr [ecx+eax*4+4]\n"
"    mov  dword ptr [ecx+eax*4], ebx\n"
"    inc  eax\n"
"    cmp  eax, edx\n"
"    jl   3b\n"
"5:\n"
"    pop  ebx\n"
"4:\n"
"    ret\n"

".globl _uc_minimap_guard_stub\n"
"_uc_minimap_guard_stub:\n"
"    mov  edx, dword ptr [edi+0x45C8]\n"
"    add  edx, dword ptr [edi+0x45CC]\n"
"    cmp  dword ptr [eax], 0x14B\n"
"    ja   2f\n"
"    cmp  edx, 300\n"
"    jb   1f\n"
"    cmp  dword ptr [edi+0x45C8], 0\n"
"    je   4f\n"
"    sub  dword ptr [edi+0x45C8], 1\n"
"    sub  dword ptr [esp+0x14], 0x34\n"
"    inc  dword ptr [_g_uc_mm_evicts]\n"
"1:\n"
"    jmp  dword ptr [_g_uc_ret_mm_off]\n"
"2:\n"
"    cmp  edx, 300\n"
"    jae  3f\n"
"    jmp  dword ptr [_g_uc_ret_mm_mob]\n"
"3:\n"
"    inc  dword ptr [_g_uc_mm_drops]\n"
"4:\n"
"    mov  esi, dword ptr [esp+0x18]\n"
"    mov  ebp, dword ptr [esp+0x20]\n"
"    jmp  dword ptr [_g_uc_ret_mm_skip]\n"

".globl _uc_p9_qtree_alloc_ecx\n"
"_uc_p9_qtree_alloc_ecx:\n"
"    movzx edx, word ptr [ebx+0x92EE2]\n"
"    cmp  edx, dword ptr [_g_uc_n_qtree]\n"
"    jae  1f\n"
"    lea  ecx, [edx+edx*4]\n"
"    shl  ecx, 2\n"
"    add  ecx, dword ptr [_g_uc_ext_p9_qtree]\n"
"    inc  edx\n"
"    mov  word ptr [ebx+0x92EE2], dx\n"
"    test ecx, ecx\n"
"    jmp  dword ptr [_g_uc_ret_p9_ecx]\n"
"1:\n"
"    inc  dword ptr [_g_uc_qtree_drops]\n"
"    xor  ecx, ecx\n"
"    jmp  dword ptr [_g_uc_ret_p9_ecx]\n"

".globl _uc_p9_qtree_alloc_eax\n"
"_uc_p9_qtree_alloc_eax:\n"
"    movzx edx, word ptr [ebx+0x92EE2]\n"
"    cmp  edx, dword ptr [_g_uc_n_qtree]\n"
"    jae  1f\n"
"    lea  eax, [edx+edx*4]\n"
"    shl  eax, 2\n"
"    add  eax, dword ptr [_g_uc_ext_p9_qtree]\n"
"    inc  edx\n"
"    mov  word ptr [ebx+0x92EE2], dx\n"
"    test eax, eax\n"
"    jmp  dword ptr [_g_uc_ret_p9_eax]\n"
"1:\n"
"    inc  dword ptr [_g_uc_qtree_drops]\n"
"    xor  eax, eax\n"
"    jmp  dword ptr [_g_uc_ret_p9_eax]\n"

".globl _uc_p10a_clear_stub\n"
"_uc_p10a_clear_stub:\n"
"    pxor xmm0, xmm0\n"
"    movq qword ptr [esi], xmm0\n"
"    movq qword ptr [esi+8], xmm0\n"
"    mov  dword ptr [esi+0x10], ebp\n"
"    mov  dword ptr [esi+0x14], ebp\n"
"    movzx eax, word ptr [edi+0x38]\n"
"    cmp  eax, dword ptr [_g_uc_n]\n"
"    jae  1f\n"
"    shl  eax, 8\n"
"    mov  edx, ebx\n"
"    and  edx, 1\n"
"    shl  edx, 7\n"
"    add  eax, edx\n"
"    add  eax, dword ptr [_g_uc_ext_p10a]\n"
"    movdqa xmmword ptr [eax+0x00], xmm0\n"
"    movdqa xmmword ptr [eax+0x10], xmm0\n"
"    movdqa xmmword ptr [eax+0x20], xmm0\n"
"    movdqa xmmword ptr [eax+0x30], xmm0\n"
"    movdqa xmmword ptr [eax+0x40], xmm0\n"
"    movdqa xmmword ptr [eax+0x50], xmm0\n"
"    movdqa xmmword ptr [eax+0x60], xmm0\n"
"    movdqa xmmword ptr [eax+0x70], xmm0\n"
"    jmp  dword ptr [_g_uc_ret_p10a_clear]\n"
"1:\n"
"    inc  dword ptr [_g_uc_p10a_oob]\n"
"    jmp  dword ptr [_g_uc_ret_p10a_clear]\n"

".globl _uc_p10a_test_stub\n"
"_uc_p10a_test_stub:\n"
"    mov  eax, dword ptr [ebp+0x0C]\n"
"    movzx eax, word ptr [eax+0x38]\n"
"    cmp  eax, dword ptr [_g_uc_n]\n"
"    jae  1f\n"
"    movzx ecx, word ptr [edi+0x38]\n"
"    cmp  ecx, dword ptr [_g_uc_n]\n"
"    jae  1f\n"
"    shl  eax, 8\n"
"    and  esi, 1\n"
"    shl  esi, 7\n"
"    add  eax, esi\n"
"    add  eax, dword ptr [_g_uc_ext_p10a]\n"
"    mov  edx, ecx\n"
"    shr  edx, 5\n"
"    and  ecx, 31\n"
"    mov  eax, dword ptr [eax+edx*4]\n"
"    mov  edx, 1\n"
"    shl  edx, cl\n"
"    test eax, edx\n"
"    jmp  dword ptr [_g_uc_ret_p10a_test]\n"
"1:\n"
"    inc  dword ptr [_g_uc_p10a_oob]\n"
"    or   eax, 1\n"
"    jmp  dword ptr [_g_uc_ret_p10a_test]\n"

".globl _uc_p10a_set1_stub\n"
"_uc_p10a_set1_stub:\n"
"    mov  eax, dword ptr [ebp+0x0C]\n"
"    movzx eax, word ptr [eax+0x38]\n"
"    cmp  eax, dword ptr [_g_uc_n]\n"
"    jae  1f\n"
"    movzx ecx, word ptr [esi+0x38]\n"
"    cmp  ecx, dword ptr [_g_uc_n]\n"
"    jae  1f\n"
"    shl  eax, 8\n"
"    mov  edx, edi\n"
"    and  edx, 1\n"
"    shl  edx, 7\n"
"    add  eax, edx\n"
"    add  eax, dword ptr [_g_uc_ext_p10a]\n"
"    mov  edx, ecx\n"
"    shr  edx, 5\n"
"    lea  eax, [eax+edx*4]\n"
"    and  ecx, 31\n"
"    mov  edx, 1\n"
"    shl  edx, cl\n"
"    or   dword ptr [eax], edx\n"
"    jmp  dword ptr [_g_uc_ret_p10a_set1]\n"
"1:\n"
"    inc  dword ptr [_g_uc_p10a_oob]\n"
"    jmp  dword ptr [_g_uc_ret_p10a_set1]\n"

".globl _uc_p10a_set2_stub\n"
"_uc_p10a_set2_stub:\n"
"    mov  eax, dword ptr [ebp+0x0C]\n"
"    movzx eax, word ptr [eax+0x38]\n"
"    cmp  eax, dword ptr [_g_uc_n]\n"
"    jae  1f\n"
"    movzx ecx, word ptr [esi+0x38]\n"
"    cmp  ecx, dword ptr [_g_uc_n]\n"
"    jae  1f\n"
"    shl  eax, 8\n"
"    mov  edx, edi\n"
"    xor  edx, 1\n"
"    and  edx, 1\n"
"    shl  edx, 7\n"
"    add  eax, edx\n"
"    add  eax, dword ptr [_g_uc_ext_p10a]\n"
"    mov  edx, ecx\n"
"    shr  edx, 5\n"
"    lea  eax, [eax+edx*4]\n"
"    and  ecx, 31\n"
"    mov  edx, 1\n"
"    shl  edx, cl\n"
"    or   dword ptr [eax], edx\n"
"    jmp  dword ptr [_g_uc_ret_p10a_set2]\n"
"1:\n"
"    inc  dword ptr [_g_uc_p10a_oob]\n"
"    jmp  dword ptr [_g_uc_ret_p10a_set2]\n"

".globl _uc_p10b_init_stub\n"
"_uc_p10b_init_stub:\n"
"    push ecx\n"
"    movzx ecx, byte ptr [eax+0x99]\n"
"    cmp  ecx, 100\n"
"    jae  1f\n"
"    shl  ecx, 7\n"
"    add  ecx, dword ptr [_g_uc_ext_p10b]\n"
"    pxor xmm0, xmm0\n"
"    movdqa xmmword ptr [ecx+0x00], xmm0\n"
"    movdqa xmmword ptr [ecx+0x10], xmm0\n"
"    movdqa xmmword ptr [ecx+0x20], xmm0\n"
"    movdqa xmmword ptr [ecx+0x30], xmm0\n"
"    movdqa xmmword ptr [ecx+0x40], xmm0\n"
"    movdqa xmmword ptr [ecx+0x50], xmm0\n"
"    movdqa xmmword ptr [ecx+0x60], xmm0\n"
"    movdqa xmmword ptr [ecx+0x70], xmm0\n"
"1:\n"
"    pop  ecx\n"
"    jmp  dword ptr [_g_uc_tramp_p10b_init]\n"

".globl _uc_p10b_test_stub\n"
"_uc_p10b_test_stub:\n"
"    movsx edi, ax\n"
"    movzx eax, byte ptr [ebx+0x99]\n"
"    cmp  eax, 100\n"
"    jae  1f\n"
"    cmp  edi, dword ptr [_g_uc_n]\n"
"    jae  1f\n"
"    shl  eax, 7\n"
"    add  eax, dword ptr [_g_uc_ext_p10b]\n"
"    mov  edx, edi\n"
"    shr  edx, 5\n"
"    mov  ecx, edi\n"
"    and  ecx, 31\n"
"    mov  eax, dword ptr [eax+edx*4]\n"
"    mov  edx, 1\n"
"    shl  edx, cl\n"
"    test eax, edx\n"
"    setnz al\n"
"    jmp  dword ptr [_g_uc_ret_p10b_test]\n"
"1:\n"
"    inc  dword ptr [_g_uc_p10b_oob]\n"
"    mov  al, 1\n"
"    jmp  dword ptr [_g_uc_ret_p10b_test]\n"

".globl _uc_p10b_set_stub\n"
"_uc_p10b_set_stub:\n"
"    movzx eax, byte ptr [ebx+0x99]\n"
"    cmp  eax, 100\n"
"    jae  1f\n"
"    movzx ecx, word ptr [ebp+0x38]\n"
"    cmp  ecx, dword ptr [_g_uc_n]\n"
"    jae  1f\n"
"    shl  eax, 7\n"
"    add  eax, dword ptr [_g_uc_ext_p10b]\n"
"    mov  edx, ecx\n"
"    shr  edx, 5\n"
"    lea  eax, [eax+edx*4]\n"
"    and  ecx, 31\n"
"    mov  edx, 1\n"
"    shl  edx, cl\n"
"    or   dword ptr [eax], edx\n"
"    jmp  dword ptr [_g_uc_ret_p10b_set]\n"
"1:\n"
"    inc  dword ptr [_g_uc_p10b_oob]\n"
"    jmp  dword ptr [_g_uc_ret_p10b_set]\n"
);

/* ---- Build custom site descriptors from g_va.unit.* ----------------- */
static void set_cs(int idx, const char *name, uintptr_t va, uint8_t len,
                   const uint8_t *orig, const uint8_t *mask)
{
    g_cs[idx].name = name;
    g_cs[idx].va   = va;
    g_cs[idx].len  = len;
    memset(g_cs[idx].orig, 0, sizeof(g_cs[idx].orig));
    memset(g_cs[idx].mask, 0xFF, sizeof(g_cs[idx].mask));
    memcpy(g_cs[idx].orig, orig, len);
    if (mask)
        memcpy(g_cs[idx].mask, mask, len);
}

static int init_custom_sites(void)
{
    static const uint8_t k_eh_orig[7]      = { 0x6A,0xFF,0x68,0,0,0,0 };
    static const uint8_t k_eh_mask[7]      = { 0xFF,0xFF,0xFF,0,0,0,0 };
    static const uint8_t k_initbuf[5]      = { 0x5F,0x5D,0x5B,0x59,0xC3 };
    static const uint8_t k_ms_load[6]      = { 0x8B,0x85,0x50,0x56,0x03,0x00 };
    static const uint8_t k_ms_row[8]       = { 0xD9,0x01,0x83,0xC0,0x20,0xD9,0x58,0xE0 };
    static const uint8_t k_ms_pbr[6]       = { 0x53,0x57,0x8B,0x02,0x89,0x06 };
    static const uint8_t k_ac_soft[6]      = { 0x51,0x53,0x8B,0x5C,0x24,0x0C };
    static const uint8_t k_ac_hard[5]      = { 0x53,0x8B,0x5C,0x24,0x08 };
    static const uint8_t k_camp_init[5]    = { 0x68,0x00,0xC2,0x01,0x00 };
    static const uint8_t k_p4_ra_o[20]     = { 0x8B,0x15,0,0,0,0, 0x57,0x33,0xC9,0x33,0xFF,0x81,0xC2,0x40,0xFB,0x00,0x00,0x8B,0xC6,0x53 };
    static const uint8_t k_p4_ra_m[20]     = { 0xFF,0xFF,0,0,0,0, 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF };
    static const uint8_t k_p4_rr_o[21]     = { 0x8B,0x15,0,0,0,0, 0x56,0x57,0x33,0xC9,0x33,0xF6,0x81,0xC2,0x40,0xFB,0x00,0x00,0x8B,0xF8,0x53 };
    static const uint8_t k_p4_rr_m[21]     = { 0xFF,0xFF,0,0,0,0, 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF };
    static const uint8_t k_p4_relink[11]   = { 0x8D,0x04,0x40,0x8B,0x4C,0x87,0x08,0x56,0x8D,0x34,0x87 };
    static const uint8_t k_p6_ins0[12]     = { 0x8B,0x50,0x08,0x33,0xC0,0x8D,0x4A,0x04,0x8D,0x64,0x24,0x00 };
    static const uint8_t k_p6_ins1_o[22]   = { 0xA1,0,0,0,0, 0x85,0xC0,0x75,0x05, 0xA1,0,0,0,0, 0x8B,0x50,0x08,0x33,0xC0,0x8D,0x4A,0x04 };
    static const uint8_t k_p6_ins1_m[22]   = { 0xFF,0,0,0,0, 0xFF,0xFF,0xFF,0xFF, 0xFF,0,0,0,0, 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF };
    static const uint8_t k_p6_ins2[14]     = { 0x8B,0x50,0x08,0x33,0xC0,0x8D,0x4A,0x04,0x8D,0x9B,0x00,0x00,0x00,0x00 };
    static const uint8_t k_p6_rem[5]       = { 0x33,0xC0,0x8D,0x4E,0x04 };
    static const uint8_t k_mm_guard[8]     = { 0x81,0x38,0x4B,0x01,0x00,0x00,0x77,0x1B };
    static const uint8_t k_2p_setz[5]      = { 0x85,0xF6,0x0F,0x94,0xC3 };
    static const uint8_t k_c0_eff[5]       = { 0x68,0x90,0x01,0x00,0x00 };
    static const uint8_t k_c0_slt[5]       = { 0xBF,0x20,0x03,0x00,0x00 };
    static const uint8_t k_c2_eff[5]       = { 0x68,0x2C,0x01,0x00,0x00 };
    static const uint8_t k_c2_slt[5]       = { 0xBF,0x58,0x02,0x00,0x00 };
    static const uint8_t k_matbank_o[5]    = { 0xE8,0,0,0,0 };
    static const uint8_t k_matbank_m[5]    = { 0xFF,0,0,0,0 };
    static const uint8_t k_m225[5]         = { 0xB8,0xE1,0x00,0x00,0x00 };
    static const uint8_t k_m675[8]         = { 0xC7,0x44,0x24,0x78,0xA3,0x02,0x00,0x00 };
    static const uint8_t k_m450[11]        = { 0xC7,0x84,0x24,0x98,0x00,0x00,0x00,0xC2,0x01,0x00,0x00 };
    static const uint8_t k_comp_rel[6]     = { 0x53,0x55,0x8B,0x6C,0x24,0x0C };
    static const uint8_t k_sc_scratch[5]   = { 0x68,0x00,0x10,0x00,0x00 };
    static const uint8_t k_p9_qtree[7]     = { 0x0F,0xB7,0x93,0xE2,0x2E,0x09,0x00 };
    static const uint8_t k_p10a_clr[19]    = { 0x66,0x0F,0xEF,0xC0,0x66,0x0F,0xD6,0x06,0x66,0x0F,0xD6,0x46,0x08,0x89,0x6E,0x10,0x89,0x6E,0x14 };
    static const uint8_t k_p10a_tst[12]    = { 0x0F,0xBF,0x4F,0x38,0x8B,0xC1,0x99,0x83,0xE2,0x1F,0x03,0xC2 };
    static const uint8_t k_p10a_s1_o[19]   = { 0x8B,0x45,0x10,0x0F,0xBF,0x4E,0x38,0x8D,0x14,0x7F,0x8D,0x14,0xD0,0x52,0xE8,0,0,0,0 };
    static const uint8_t k_p10a_s1_m[19]   = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0 };
    static const uint8_t k_p10a_s2[12]     = { 0x0F,0xBF,0x4E,0x38,0x8D,0x47,0x01,0x25,0x01,0x00,0x00,0x80 };
    static const uint8_t k_p10b_ini_o[8]   = { 0xF3,0x0F,0x7E,0x05,0,0,0,0 };
    static const uint8_t k_p10b_ini_m[8]   = { 0xFF,0xFF,0xFF,0xFF,0,0,0,0 };
    static const uint8_t k_p10b_tst_o[12]  = { 0x0F,0xBF,0xF8,0x8D,0x43,0x50,0x50,0xE8,0,0,0,0 };
    static const uint8_t k_p10b_tst_m[12]  = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0 };
    static const uint8_t k_p10b_set_o[13]  = { 0x0F,0xBF,0x4D,0x38,0x8D,0x43,0x50,0x50,0xE8,0,0,0,0 };
    static const uint8_t k_p10b_set_m[13]  = { 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0,0,0,0 };
    int i;

    set_cs(CS_STAGECTX_CTOR,    "uc.stagectx_ctor",  g_va.unit.va_uc_stagectx_ctor,    7,  k_eh_orig,   k_eh_mask);
    set_cs(CS_STAGECTX_DTOR,    "uc.stagectx_dtor",  g_va.unit.va_uc_stagectx_dtor,    7,  k_eh_orig,   k_eh_mask);
    set_cs(CS_INITBUF_POST,     "uc.initbuf_post",   g_va.unit.va_uc_initbuf_post,     5,  k_initbuf,   NULL);
    set_cs(CS_MIDSAVE_LOAD,     "uc.midsave_load",   g_va.unit.va_uc_midsave_load,     6,  k_ms_load,   NULL);
    set_cs(CS_MIDSAVE_ROW_SAVE, "uc.midsave_row",    g_va.unit.va_uc_midsave_rowsave,  8,  k_ms_row,    NULL);
    set_cs(CS_MIDSAVE_PBR_SAVE, "uc.midsave_pbr",    g_va.unit.va_uc_midsave_pbrsave,  6,  k_ms_pbr,    NULL);
    set_cs(CS_ACTCONT_CTOR,     "uc.actcont_ctor",   g_va.unit.va_uc_actcont_ctor,     7,  k_eh_orig,   k_eh_mask);
    set_cs(CS_ACTCONT_DTOR,     "uc.actcont_dtor",   g_va.unit.va_uc_actcont_dtor,     7,  k_eh_orig,   k_eh_mask);
    set_cs(CS_ACTCONT_SOFT,     "uc.actcont_soft",   g_va.unit.va_uc_actcont_soft,     6,  k_ac_soft,   NULL);
    set_cs(CS_ACTCONT_HARD,     "uc.actcont_hard",   g_va.unit.va_uc_actcont_hard,     5,  k_ac_hard,   NULL);
    set_cs(CS_BS_CTOR,          "uc.bs_ctor",        g_va.unit.va_uc_bs_ctor,          7,  k_eh_orig,   k_eh_mask);
    set_cs(CS_BS_DTOR,          "uc.bs_dtor",        g_va.unit.va_uc_bs_dtor,          7,  k_eh_orig,   k_eh_mask);
    set_cs(CS_CAMPDATA_INIT,    "uc.campdata_init",  g_va.unit.va_uc_campdata_init,    5,  k_camp_init, NULL);
    set_cs(CS_BH_INIT,          "uc.bh_init",        g_va.unit.va_uc_bh_init,          7,  k_eh_orig,   k_eh_mask);
    set_cs(CS_P4_RESET_ALL,     "uc.p4_reset_all",   g_va.unit.va_uc_p4_reset_all,    20,  k_p4_ra_o,   k_p4_ra_m);
    set_cs(CS_P4_RESET_RELNK,   "uc.p4_reset_relnk", g_va.unit.va_uc_p4_reset_relnk,  21,  k_p4_rr_o,   k_p4_rr_m);
    set_cs(CS_P4_RELINK_HOOK,   "uc.p4_relink",      g_va.unit.va_uc_p4_relink_hook,  11,  k_p4_relink, NULL);
    set_cs(CS_P6_INS_0,         "uc.p6_ins0",        g_va.unit.va_uc_p6_ins[0],       12,  k_p6_ins0,   NULL);
    set_cs(CS_P6_INS_1,         "uc.p6_ins1",        g_va.unit.va_uc_p6_ins[1],       22,  k_p6_ins1_o, k_p6_ins1_m);
    set_cs(CS_P6_INS_2,         "uc.p6_ins2",        g_va.unit.va_uc_p6_ins[2],       14,  k_p6_ins2,   NULL);
    set_cs(CS_P6_REM,           "uc.p6_rem",         g_va.unit.va_uc_p6_rem,           5,  k_p6_rem,    NULL);
    set_cs(CS_MINIMAP_GUARD,    "uc.minimap_guard",  g_va.unit.va_uc_minimap_guard,    8,  k_mm_guard,  NULL);
    set_cs(CS_GUARD_2P_SETZ,    "uc.guard_2p_setz",  g_va.unit.va_uc_guard_2p_setz,    5,  k_2p_setz,   NULL);
    set_cs(CS_COMP_COORD0_EFF,  "uc.comp_c0_eff",    g_va.unit.va_uc_comp_coord0_eff,  5,  k_c0_eff,    NULL);
    set_cs(CS_COMP_COORD0_SLOT, "uc.comp_c0_slt",    g_va.unit.va_uc_comp_coord0_slt,  5,  k_c0_slt,    NULL);
    set_cs(CS_COMP_COORD2_EFF,  "uc.comp_c2_eff",    g_va.unit.va_uc_comp_coord2_eff,  5,  k_c2_eff,    NULL);
    set_cs(CS_COMP_COORD2_SLOT, "uc.comp_c2_slt",    g_va.unit.va_uc_comp_coord2_slt,  5,  k_c2_slt,    NULL);
    set_cs(CS_COMP_MATBANK,     "uc.comp_matbank",   g_va.unit.va_uc_comp_matbank,     5,  k_matbank_o, k_matbank_m);
    set_cs(CS_COMP_MODEL_225,   "uc.comp_m225",      g_va.unit.va_uc_comp_model_225,   5,  k_m225,      NULL);
    set_cs(CS_COMP_MODEL_675,   "uc.comp_m675",      g_va.unit.va_uc_comp_model_675,   8,  k_m675,      NULL);
    set_cs(CS_COMP_MODEL_450,   "uc.comp_m450",      g_va.unit.va_uc_comp_model_450,  11,  k_m450,      NULL);
    set_cs(CS_COMP_RELEASE,     "uc.comp_release",   g_va.unit.va_uc_comp_release,     6,  k_comp_rel,  NULL);
    set_cs(CS_STAGECTX_SCRATCH, "uc.sc_scratch",     g_va.unit.va_uc_stagectx_scratch, 5,  k_sc_scratch,NULL);
    set_cs(CS_P9_QTREE_ECX,     "uc.p9_qtree_ecx",   g_va.unit.va_uc_p9_qtree_ecx,     7,  k_p9_qtree,  NULL);
    set_cs(CS_P9_QTREE_EAX,     "uc.p9_qtree_eax",   g_va.unit.va_uc_p9_qtree_eax,     7,  k_p9_qtree,  NULL);
    set_cs(CS_P10A_CLEAR,       "uc.p10a_clear",     g_va.unit.va_uc_p10a_clear,      19,  k_p10a_clr,  NULL);
    set_cs(CS_P10A_TEST,        "uc.p10a_test",      g_va.unit.va_uc_p10a_test,       12,  k_p10a_tst,  NULL);
    set_cs(CS_P10A_SET1,        "uc.p10a_set1",      g_va.unit.va_uc_p10a_set1,       19,  k_p10a_s1_o, k_p10a_s1_m);
    set_cs(CS_P10A_SET2,        "uc.p10a_set2",      g_va.unit.va_uc_p10a_set2,       12,  k_p10a_s2,   NULL);
    set_cs(CS_P10B_INIT,        "uc.p10b_init",      g_va.unit.va_uc_p10b_init,        8,  k_p10b_ini_o,k_p10b_ini_m);
    set_cs(CS_P10B_TEST,        "uc.p10b_test",      g_va.unit.va_uc_p10b_test,       12,  k_p10b_tst_o,k_p10b_tst_m);
    set_cs(CS_P10B_SET,         "uc.p10b_set",       g_va.unit.va_uc_p10b_set,        13,  k_p10b_set_o,k_p10b_set_m);

    for (i = 0; i < CS_COUNT; ++i) {
        if (!g_cs[i].va) {
            SM5_LOGW("unitcap", "missing VA for custom site %s", g_cs[i].name);
            return 0;
        }
    }
    return 1;
}

/* ---- Pre-flight 100% signature verification ------------------------- */
static int preflight_verify_all(void)
{
    uint32_t i, mismatches = 0u;

    for (i = 0; i < g_va.uc_site_count; ++i) {
        const struct uc_site *s = &g_va.uc_sites[i];
        uintptr_t va = uc_site_va(s);
        if (!sm5_hook_verify_masked(va, s->orig, NULL, s->len)) {
            if (mismatches < 16u) {
                SM5_LOGE("unitcap", "preflight: site[%u] kind=%u mismatch @ 0x%08X (len=%u)",
                         i, s->kind, (unsigned)va, s->len);
            }
            mismatches++;
        }
    }

    for (i = 0; i < (uint32_t)CS_COUNT; ++i) {
        const uc_custom_site_t *cs = &g_cs[i];
        if (!sm5_hook_verify_masked(cs->va, cs->orig, cs->mask, cs->len)) {
            if (mismatches < 16u) {
                SM5_LOGE("unitcap", "preflight: custom site %s mismatch @ 0x%08X (len=%u)",
                         cs->name, (unsigned)cs->va, cs->len);
            }
            mismatches++;
        }
    }

    /* Extra abs32 operand checks on P4_RESET_ALL / P4_RESET_RELNK / P6_INS_1 */
    if (!sm5_hook_verify_abs32_operand(g_cs[CS_P4_RESET_ALL].va, 2u, g_va.unit.dat_bs_ptr) ||
        !sm5_hook_verify_abs32_operand(g_cs[CS_P4_RESET_RELNK].va, 2u, g_va.unit.dat_bs_ptr) ||
        !sm5_hook_verify_abs32_operand(g_cs[CS_P6_INS_1].va, 1u, g_va.unit.dat_actmgr_ptr) ||
        !sm5_hook_verify_abs32_operand(g_cs[CS_P6_INS_1].va, 10u, g_va.unit.dat_ifacemgr_ptr)) {
        SM5_LOGE("unitcap", "preflight: abs32 global pointer operand mismatch");
        mismatches++;
    }

    if (mismatches != 0u) {
        SM5_LOGE("unitcap", "preflight FAILED (%u mismatch(es) across %u gen + %d custom) - ZERO bytes modified",
                 mismatches, g_va.uc_site_count, CS_COUNT);
        return 0;
    }

    SM5_LOGI("unitcap", "preflight PASSED (%u generated + %d custom sites verified)",
             g_va.uc_site_count, CS_COUNT);
    return 1;
}

/* ---- Arena allocation ----------------------------------------------- */
static int allocate_arena(void)
{
    uint32_t sz_p1_states = align64(g_uc_n * UC_SZ_P1_STATE);
    uint32_t sz_p1_ids    = align64(g_uc_n * (uint32_t)sizeof(int));
    uint32_t sz_p2_main   = align64(g_uc_n * UC_SZ_P2_MAIN);
    uint32_t sz_p3_tableb = align64(g_uc_n * UC_SZ_P3_TABLEB);
    uint32_t sz_p4_nodes  = align64(g_uc_n * UC_SZ_P4_NODE);
    uint32_t sz_p5_wpn    = align64(g_uc_n_wpn * UC_SZ_P5_WEAPON);
    uint32_t sz_p6_list   = align64((g_uc_n_actlist + 2u) * (uint32_t)sizeof(void *) + 64u);
    uint32_t sz_p7_camp   = align64(4u * g_uc_n * (uint32_t)sizeof(uint32_t));
    uint32_t sz_p8_actrec = align64(UC_SZ_P8_STOCK + (g_uc_n_rec - 150u) * UC_SZ_P8_REC + 64u);
    uint32_t sz_p9_qtree  = align64(g_uc_n_qtree * 20u);
    uint32_t sz_p10a      = align64(g_uc_n * 256u);
    uint32_t sz_p10b      = align64(100u * 128u);
    uint32_t total = sz_p1_states + sz_p1_ids + sz_p2_main + sz_p3_tableb
                   + sz_p4_nodes + sz_p5_wpn + sz_p6_list + sz_p7_camp
                   + sz_p8_actrec + sz_p9_qtree + sz_p10a + sz_p10b;
    uint32_t off = 0u;

    g_arena = (uint8_t *)VirtualAlloc(NULL, (SIZE_T)total,
                                      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_arena) {
        SM5_LOGE("unitcap", "VirtualAlloc arena (%u B) failed (err=%lu)",
                 total, (unsigned long)GetLastError());
        return 0;
    }
    g_arena_bytes = total;

    g_matbank_alloc = (uint8_t *)VirtualAlloc(NULL, (SIZE_T)g_matbank_bytes * 2u,
                                              MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_matbank_alloc) {
        SM5_LOGE("unitcap", "VirtualAlloc matbanks (%u MiB x 2) failed (err=%lu)",
                 g_matbank_bytes / (1024u * 1024u), (unsigned long)GetLastError());
        VirtualFree(g_arena, 0, MEM_RELEASE);
        g_arena = NULL;
        g_arena_bytes = 0;
        return 0;
    }
    g_uc_ext_matbank[0]         = (void *)g_matbank_alloc;
    g_uc_ext_matbank[1]         = (void *)(g_matbank_alloc + g_matbank_bytes);
    g_uc_diag.ext_matbank0      = (uint32_t)(uintptr_t)g_uc_ext_matbank[0];
    g_uc_diag.ext_matbank1      = (uint32_t)(uintptr_t)g_uc_ext_matbank[1];
    g_uc_diag.ext_matbank_bytes = g_matbank_bytes;

    g_uc_ext_p1_states  = (void *)(g_arena + off);        off += sz_p1_states;
    g_uc_ext_p1_ids     = (int *)(g_arena + off);         off += sz_p1_ids;
    g_uc_ext_p2_main    = (void *)(g_arena + off);        off += sz_p2_main;
    g_uc_ext_p3_tableb  = (void *)(g_arena + off);        off += sz_p3_tableb;
    g_uc_ext_p4_nodes   = (void *)(g_arena + off);        off += sz_p4_nodes;
    g_uc_ext_p5_wpn     = (void *)(g_arena + off);        off += sz_p5_wpn;
    g_uc_ext_p6_actlist = (void **)(g_arena + off + 64u); off += sz_p6_list;
    g_uc_ext_p7_camp    = (void *)(g_arena + off);        off += sz_p7_camp;
    g_uc_ext_p8_actrec  = (void *)(g_arena + off);        off += sz_p8_actrec;
    g_uc_ext_p9_qtree   = (void *)(g_arena + off);        off += sz_p9_qtree;
    g_uc_ext_p10a       = (void *)(g_arena + off);        off += sz_p10a;
    g_uc_ext_p10b       = (void *)(g_arena + off);        off += sz_p10b;

    g_uc_diag.ext_arena       = (uint32_t)(uintptr_t)g_arena;
    g_uc_diag.ext_arena_bytes = total;
    g_uc_diag.ext_p1_states   = (uint32_t)(uintptr_t)g_uc_ext_p1_states;
    g_uc_diag.ext_p1_ids      = (uint32_t)(uintptr_t)g_uc_ext_p1_ids;
    g_uc_diag.ext_p2_main     = (uint32_t)(uintptr_t)g_uc_ext_p2_main;
    g_uc_diag.ext_p3_tableb   = (uint32_t)(uintptr_t)g_uc_ext_p3_tableb;
    g_uc_diag.ext_p4_nodes    = (uint32_t)(uintptr_t)g_uc_ext_p4_nodes;
    g_uc_diag.ext_p5_wpn      = (uint32_t)(uintptr_t)g_uc_ext_p5_wpn;
    g_uc_diag.ext_p6_actlist  = (uint32_t)(uintptr_t)g_uc_ext_p6_actlist;
    g_uc_diag.ext_p7_camp     = (uint32_t)(uintptr_t)g_uc_ext_p7_camp;
    g_uc_diag.ext_p8_actrec   = (uint32_t)(uintptr_t)g_uc_ext_p8_actrec;
    g_uc_diag.ext_p9_qtree    = (uint32_t)(uintptr_t)g_uc_ext_p9_qtree;
    g_uc_diag.ext_p10a_melee  = (uint32_t)(uintptr_t)g_uc_ext_p10a;
    g_uc_diag.ext_p10b_bullet = (uint32_t)(uintptr_t)g_uc_ext_p10b;

    SM5_LOGI("unitcap", "arena: %u KiB @ 0x%08X + MatBanks %u KiB x2 @ 0x%08X/0x%08X",
             (total + 1023u) / 1024u, g_uc_diag.ext_arena,
             g_matbank_bytes / 1024u, g_uc_diag.ext_matbank0, g_uc_diag.ext_matbank1);
    return 1;
}

static void free_arena(void)
{
    if (g_matbank_alloc) {
        VirtualFree(g_matbank_alloc, 0, MEM_RELEASE);
        g_matbank_alloc     = NULL;
        g_uc_ext_matbank[0] = NULL;
        g_uc_ext_matbank[1] = NULL;
    }
    if (g_arena) {
        VirtualFree(g_arena, 0, MEM_RELEASE);
        g_arena = NULL;
    }
    g_arena_bytes = 0;
}

/* ---- Boot-time static immediate patches ----------------------------- */
static int apply_static_immediates(void)
{
    uint32_t i;
    uint32_t delta_rec = (g_uc_n_rec - 150u) * UC_SZ_P8_REC;

    for (i = 0; i < g_va.uc_site_count; ++i) {
        const struct uc_site *s = &g_va.uc_sites[i];
        uintptr_t va = uc_site_va(s);

        switch (s->kind) {
        case UC_K_P4_CAP:
            if (va == g_va.unit.va_uc_skip_p4_cap[0] ||
                va == g_va.unit.va_uc_skip_p4_cap[1] ||
                va == g_va.unit.va_uc_skip_p4_cap[2])
                continue;
            if (!boot_patch_imm(s, g_uc_n, "uc.p4_cap")) return 0;
            break;

        case UC_K_CNT_WPN_2N:
            if (!boot_patch_imm(s, g_uc_n_wpn, "uc.p5_wpn_cnt")) return 0;
            break;

        case UC_K_P6_CAP_4N:
            /* Skip sites inside P6 remover (replaced whole-function) */
            if (va >= g_va.unit.va_uc_p6_rem && va < g_va.unit.va_uc_p6_rem + 0x40u)
                continue;
            if (!boot_patch_imm(s, g_uc_n_actlist, "uc.p6_cmp")) return 0;
            break;

        case UC_K_P6_PSENT_PACKED:
            if (!boot_patch_imm(s, (g_uc_n_actlist << 16) | (g_uc_n_actlist & 0xFFFFu),
                                "uc.p6_psent"))
                return 0;
            break;

        case UC_K_P6_PSENT_U16:
            if (!boot_patch_imm(s, g_uc_n_actlist & 0xFFFFu, "uc.p6_psent")) return 0;
            break;

        case UC_K_P7_CAMP_CAP:
            if (!boot_patch_imm(s, g_uc_n, "uc.p7_cap")) return 0;
            break;

        case UC_K_P7_CAMP_STRIDE:
            if (!boot_patch_imm(s, g_uc_n * 4u, "uc.p7_stride")) return 0;
            break;

        case UC_K_DISP_P8_TAIL_REL:
            if (!boot_patch_imm(s, s->stock_val + delta_rec, "uc.p8_tail")) return 0;
            break;

        case UC_K_P8_CNT:
            if (!boot_patch_imm(s, g_uc_n_rec, "uc.p8_cnt")) return 0;
            break;

        case UC_K_P8_CNT_M1:
            if (!boot_patch_imm(s, g_uc_n_rec - 1u, "uc.p8_cnt_m1")) return 0;
            break;

        case UC_K_IMM_HUMAN_N:
            if (va == g_va.unit.va_uc_skip_human_cap[0] ||
                va == g_va.unit.va_uc_skip_human_cap[1] ||
                va == g_va.unit.va_uc_skip_human_cap[2] ||
                va == g_va.unit.va_uc_skip_human_cap[3])
                continue;
            if (!boot_patch_imm(s, g_uc_n, "uc.id_human_cap")) return 0;
            break;

        case UC_K_IMM_HUMAN_NM1:
            if (!boot_patch_imm(s, g_uc_n - 1u, "uc.id_human_m1")) return 0;
            break;

        case UC_K_SPAN_STATES_2C:
            if (!boot_patch_imm(s, g_uc_n * UC_SZ_P1_STATE, "uc.span_states")) return 0;
            break;

        case UC_K_SPAN_MAIN_2D8:
            if (!boot_patch_imm(s, g_uc_n * UC_SZ_P2_MAIN, "uc.span_main")) return 0;
            break;

        case UC_K_SPAN_U16_N:
            if (!boot_patch_imm(s, g_uc_n * 2u, "uc.span_u16")) return 0;
            break;

        case UC_K_IMM_HORSE_BASE:
            if (!boot_patch_imm(s, g_uc_horse_base, "uc.id_horse_base")) return 0;
            break;

        case UC_K_DISP_PAIR_FOLDED:
            if (!boot_patch_imm(s, s->stock_val - (g_uc_horse_base - 150u) * 0x70u,
                                "uc.id_pair_folded"))
                return 0;
            break;

        case UC_K_LEA_NEG_P50_BASE:
            if (!boot_patch_imm(s, (uint32_t)(-(int32_t)g_uc_p50_base), "uc.id_p50_neg"))
                return 0;
            break;

        case UC_K_LEA_POS_P50_BASE:
        case UC_K_IMM_P50_LO:
            if (!boot_patch_imm(s, g_uc_p50_base, "uc.id_p50_lo")) return 0;
            break;

        case UC_K_IMM_P50_HI:
            if (!boot_patch_imm(s, g_uc_p50_base + 49u, "uc.id_p50_hi")) return 0;
            break;

        case UC_K_DISP_P50_FOLDED:
            if (!boot_patch_imm(s, s->stock_val - (g_uc_p50_base - 250u) * UC_SZ_P2_MAIN,
                                "uc.id_p50_folded"))
                return 0;
            break;

        case UC_K_GUARD_2P_SUB75:
            if (!boot_patch_imm(s, g_uc_reserve_2p, "uc.guard_2p_sub")) return 0;
            break;

        case UC_K_GUARD_MINIMAP:
            if (!boot_patch_imm(s, g_uc_n, "uc.guard_minimap_cap")) return 0;
            break;

        default:
            /* Runtime-relocated disp32 sites, P6_READ_9B, and verified-only sites */
            break;
        }
    }
    return 1;
}

/* ---- Inline redirects, Composite scaling, and lifecycle hooks ------- */
static int apply_inline_redirects_and_hooks(void)
{
    uint8_t buf[24];
    uint32_t ext_p3 = (uint32_t)(uintptr_t)g_uc_ext_p3_tableb;
    uint32_t ext_p4 = (uint32_t)(uintptr_t)g_uc_ext_p4_nodes;
    uint32_t ext_p6 = (uint32_t)(uintptr_t)g_uc_ext_p6_actlist;
    uint32_t ext_p6_m4 = ext_p6 - 4u;
    uint32_t i;

    /* P4 ResetAll (20B) in-place prologue */
    memset(buf, 0x90, 20);
    buf[0] = 0xBAu; put32(buf + 1, ext_p3);
    buf[5] = 0x57u;
    buf[6] = 0x33u; buf[7] = 0xC9u;
    buf[8] = 0x33u; buf[9] = 0xFFu;
    buf[10] = 0xB8u; put32(buf + 11, ext_p4);
    buf[15] = 0x53u;
    if (!boot_patch_masked(g_cs[CS_P4_RESET_ALL].va, g_cs[CS_P4_RESET_ALL].orig,
                           g_cs[CS_P4_RESET_ALL].mask, buf, 20u, "uc.p4_reset_all"))
        return 0;

    /* P4 ResetAndRelink (21B) in-place prologue */
    memset(buf, 0x90, 21);
    buf[0] = 0xBAu; put32(buf + 1, ext_p3);
    buf[5] = 0x56u;
    buf[6] = 0x57u;
    buf[7] = 0x33u; buf[8] = 0xC9u;
    buf[9] = 0x33u; buf[10] = 0xF6u;
    buf[11] = 0x8Bu; buf[12] = 0xF8u;
    buf[13] = 0xB8u; put32(buf + 14, ext_p4);
    buf[18] = 0x53u;
    if (!boot_patch_masked(g_cs[CS_P4_RESET_RELNK].va, g_cs[CS_P4_RESET_RELNK].orig,
                           g_cs[CS_P4_RESET_RELNK].mask, buf, 21u, "uc.p4_reset_relnk"))
        return 0;

    if (!boot_install_jmp(&g_cs[CS_P4_RELINK_HOOK], (void *)uc_p4_relink_stub))
        return 0;

    /* P6 in-place NULL-terminated readers (all 9B generated sites) */
    for (i = 0; i < g_va.uc_site_count; ++i) {
        const struct uc_site *s = &g_va.uc_sites[i];
        uint32_t ptr_reg, val_reg;
        if (s->kind != UC_K_P6_READ_9B)
            continue;
        ptr_reg = s->stock_val & 7u;
        val_reg = (s->stock_val >> 8) & 7u;
        if (s->len != 9u || ptr_reg == 4u || ptr_reg == 5u) {
            SM5_LOGE("unitcap", "invalid P6 reader metadata @ 0x%08X", (unsigned)uc_site_va(s));
            return 0;
        }
        buf[0] = (uint8_t)(0xB8u | ptr_reg);
        put32(buf + 1, ext_p6);
        buf[5] = 0x8Bu;
        buf[6] = (uint8_t)((val_reg << 3) | ptr_reg);
        buf[7] = 0x66u; buf[8] = 0x90u;
        if (!boot_patch_masked(uc_site_va(s), s->orig, NULL, buf, 9u, "uc.p6_read_9b"))
            return 0;
    }

    /* P6 in-place inserters (3 sites) */
    memset(buf, 0x90, 24);
    buf[0] = 0xBAu; put32(buf + 1, ext_p6_m4);
    buf[5] = 0x33u; buf[6] = 0xC0u;
    buf[7] = 0x8Du; buf[8] = 0x4Au; buf[9] = 0x04u;
    if (!boot_patch_masked(g_cs[CS_P6_INS_0].va, g_cs[CS_P6_INS_0].orig,
                           g_cs[CS_P6_INS_0].mask, buf, 12u, "uc.p6_ins0")) return 0;
    if (!boot_patch_masked(g_cs[CS_P6_INS_1].va, g_cs[CS_P6_INS_1].orig,
                           g_cs[CS_P6_INS_1].mask, buf, 22u, "uc.p6_ins1")) return 0;
    if (!boot_patch_masked(g_cs[CS_P6_INS_2].va, g_cs[CS_P6_INS_2].orig,
                           g_cs[CS_P6_INS_2].mask, buf, 14u, "uc.p6_ins2")) return 0;

    /* P6 remover whole-function replace */
    if (!boot_install_jmp(&g_cs[CS_P6_REM], (void *)uc_p6_remove_act))
        return 0;

    /* Special guards: MiniMap 300-dot & 2P setz -> setle */
    if (!boot_install_jmp(&g_cs[CS_MINIMAP_GUARD], (void *)uc_minimap_guard_stub))
        return 0;

    buf[0] = 0x85u; buf[1] = 0xF6u; buf[2] = 0x0Fu; buf[3] = 0x9Eu; buf[4] = 0xC3u;
    if (!boot_patch_masked(g_cs[CS_GUARD_2P_SETZ].va, g_cs[CS_GUARD_2P_SETZ].orig,
                           g_cs[CS_GUARD_2P_SETZ].mask, buf, 5u, "uc.guard_2p_setle"))
        return 0;

    /* Composite render capacities (Coord0/Coord2/ModelChannels) */
    if (g_uc_n > 150u) {
        uint32_t eff0 = (g_uc_n * 3u > 400u) ? (g_uc_n * 3u) : 400u;
        uint32_t slt0 = eff0 * 2u;
        uint32_t eff2 = (g_uc_n * 3u > 300u) ? (g_uc_n * 3u) : 300u;
        uint32_t slt2 = eff2 * 2u;
        uint32_t m225 = (225u * g_uc_n + 149u) / 150u;
        uint32_t m675 = (675u * g_uc_n + 149u) / 150u;
        uint32_t m450 = (450u * g_uc_n + 149u) / 150u;

        memcpy(buf, g_cs[CS_COMP_COORD0_EFF].orig, 5); put32(buf + 1, eff0);
        if (!boot_patch_masked(g_cs[CS_COMP_COORD0_EFF].va, g_cs[CS_COMP_COORD0_EFF].orig, NULL, buf, 5u, "uc.comp_c0_eff")) return 0;
        memcpy(buf, g_cs[CS_COMP_COORD0_SLOT].orig, 5); put32(buf + 1, slt0);
        if (!boot_patch_masked(g_cs[CS_COMP_COORD0_SLOT].va, g_cs[CS_COMP_COORD0_SLOT].orig, NULL, buf, 5u, "uc.comp_c0_slt")) return 0;
        memcpy(buf, g_cs[CS_COMP_COORD2_EFF].orig, 5); put32(buf + 1, eff2);
        if (!boot_patch_masked(g_cs[CS_COMP_COORD2_EFF].va, g_cs[CS_COMP_COORD2_EFF].orig, NULL, buf, 5u, "uc.comp_c2_eff")) return 0;
        memcpy(buf, g_cs[CS_COMP_COORD2_SLOT].orig, 5); put32(buf + 1, slt2);
        if (!boot_patch_masked(g_cs[CS_COMP_COORD2_SLOT].va, g_cs[CS_COMP_COORD2_SLOT].orig, NULL, buf, 5u, "uc.comp_c2_slt")) return 0;

        memcpy(buf, g_cs[CS_COMP_MODEL_225].orig, 5); put32(buf + 1, m225);
        if (!boot_patch_masked(g_cs[CS_COMP_MODEL_225].va, g_cs[CS_COMP_MODEL_225].orig, NULL, buf, 5u, "uc.comp_m225")) return 0;
        memcpy(buf, g_cs[CS_COMP_MODEL_675].orig, 8); put32(buf + 4, m675);
        if (!boot_patch_masked(g_cs[CS_COMP_MODEL_675].va, g_cs[CS_COMP_MODEL_675].orig, NULL, buf, 8u, "uc.comp_m675")) return 0;
        memcpy(buf, g_cs[CS_COMP_MODEL_450].orig, 11); put32(buf + 7, m450);
        if (!boot_patch_masked(g_cs[CS_COMP_MODEL_450].va, g_cs[CS_COMP_MODEL_450].orig, NULL, buf, 11u, "uc.comp_m450")) return 0;

        SM5_LOGI("unitcap", "Composite scale: Coord0=%u/%u Coord2=%u/%u ModelCh=%u/%u/%u MatBank=%u KiB x2",
                 eff0, slt0, eff2, slt2, m225, m675, m450, g_matbank_bytes / 1024u);
    }

    /* StageCtx+0x6BBB8 shared scratch buffer (fire-field 3 * 2*N = 6*N bytes) */
    {
        uint32_t need = 6u * g_uc_n;
        uint32_t scratch_sz = (need > 4096u) ? ((need + 4095u) & ~4095u) : 4096u;
        if (scratch_sz > 4096u) {
            memcpy(buf, g_cs[CS_STAGECTX_SCRATCH].orig, 5);
            put32(buf + 1, scratch_sz);
            if (!boot_patch_masked(g_cs[CS_STAGECTX_SCRATCH].va,
                                   g_cs[CS_STAGECTX_SCRATCH].orig, NULL,
                                   buf, 5u, "uc.sc_scratch"))
                return 0;
            SM5_LOGI("unitcap", "StageCtx+0x6BBB8 scratch: 4096 -> %u B (need=%u B)",
                     scratch_sz, need);
        }
    }

    /* Allocate lifecycle trampolines from unified sm5_hook arena */
    g_uc_tramp_stagectx_ctor    = alloc_trampoline(&g_cs[CS_STAGECTX_CTOR]);
    g_uc_tramp_stagectx_dtor    = alloc_trampoline(&g_cs[CS_STAGECTX_DTOR]);
    g_uc_tramp_midsave_row_save = alloc_trampoline(&g_cs[CS_MIDSAVE_ROW_SAVE]);
    g_uc_tramp_midsave_pbr_save = alloc_trampoline(&g_cs[CS_MIDSAVE_PBR_SAVE]);
    g_uc_tramp_actcont_ctor     = alloc_trampoline(&g_cs[CS_ACTCONT_CTOR]);
    g_uc_tramp_actcont_dtor     = alloc_trampoline(&g_cs[CS_ACTCONT_DTOR]);
    g_uc_tramp_actcont_soft     = alloc_trampoline(&g_cs[CS_ACTCONT_SOFT]);
    g_uc_tramp_actcont_hard     = alloc_trampoline(&g_cs[CS_ACTCONT_HARD]);
    g_uc_tramp_bs_ctor          = alloc_trampoline(&g_cs[CS_BS_CTOR]);
    g_uc_tramp_bs_dtor          = alloc_trampoline(&g_cs[CS_BS_DTOR]);
    g_uc_tramp_campdata_init    = alloc_trampoline(&g_cs[CS_CAMPDATA_INIT]);
    g_uc_tramp_bh_init          = alloc_trampoline(&g_cs[CS_BH_INIT]);
    g_uc_tramp_comp_release     = alloc_trampoline(&g_cs[CS_COMP_RELEASE]);
    g_uc_tramp_p10b_init        = alloc_trampoline(&g_cs[CS_P10B_INIT]);
    if (!g_uc_tramp_stagectx_ctor    || !g_uc_tramp_stagectx_dtor    ||
        !g_uc_tramp_midsave_row_save || !g_uc_tramp_midsave_pbr_save ||
        !g_uc_tramp_actcont_ctor     || !g_uc_tramp_actcont_dtor     ||
        !g_uc_tramp_actcont_soft     || !g_uc_tramp_actcont_hard     ||
        !g_uc_tramp_bs_ctor          || !g_uc_tramp_bs_dtor          ||
        !g_uc_tramp_campdata_init    || !g_uc_tramp_bh_init          ||
        !g_uc_tramp_comp_release     || !g_uc_tramp_p10b_init) {
        SM5_LOGE("unitcap", "trampoline allocation failed");
        return 0;
    }

    if (!boot_install_jmp(&g_cs[CS_STAGECTX_CTOR],    (void *)uc_hook_stagectx_ctor))    return 0;
    if (!boot_install_jmp(&g_cs[CS_STAGECTX_DTOR],    (void *)uc_hook_stagectx_dtor))    return 0;
    if (!boot_install_jmp(&g_cs[CS_INITBUF_POST],     (void *)uc_hook_initbuf_post))     return 0;
    if (!boot_install_jmp(&g_cs[CS_MIDSAVE_LOAD],     (void *)uc_hook_midsave_load))     return 0;
    if (!boot_install_jmp(&g_cs[CS_MIDSAVE_ROW_SAVE], (void *)uc_hook_midsave_row_save)) return 0;
    if (!boot_install_jmp(&g_cs[CS_MIDSAVE_PBR_SAVE], (void *)uc_hook_midsave_pbr_save)) return 0;
    if (!boot_install_jmp(&g_cs[CS_ACTCONT_CTOR],     (void *)uc_hook_actcont_ctor))     return 0;
    if (!boot_install_jmp(&g_cs[CS_ACTCONT_DTOR],     (void *)uc_hook_actcont_dtor))     return 0;
    if (!boot_install_jmp(&g_cs[CS_ACTCONT_SOFT],     (void *)uc_hook_actcont_soft))     return 0;
    if (!boot_install_jmp(&g_cs[CS_ACTCONT_HARD],     (void *)uc_hook_actcont_hard))     return 0;
    if (!boot_install_jmp(&g_cs[CS_BS_CTOR],          (void *)uc_hook_bs_ctor))          return 0;
    if (!boot_install_jmp(&g_cs[CS_BS_DTOR],          (void *)uc_hook_bs_dtor))          return 0;
    if (!boot_install_jmp(&g_cs[CS_CAMPDATA_INIT],    (void *)uc_hook_campdata_init))    return 0;
    if (!boot_install_jmp(&g_cs[CS_BH_INIT],          (void *)uc_hook_bh_init))          return 0;
    if (!boot_install_jmp(&g_cs[CS_COMP_MATBANK],     (void *)uc_hook_comp_matbanks))    return 0;
    if (!boot_install_jmp(&g_cs[CS_COMP_RELEASE],     (void *)uc_hook_comp_release))     return 0;
    if (!boot_install_jmp(&g_cs[CS_P9_QTREE_ECX],     (void *)uc_p9_qtree_alloc_ecx))    return 0;
    if (!boot_install_jmp(&g_cs[CS_P9_QTREE_EAX],     (void *)uc_p9_qtree_alloc_eax))    return 0;
    if (!boot_install_jmp(&g_cs[CS_P10A_CLEAR],       (void *)uc_p10a_clear_stub))       return 0;
    if (!boot_install_jmp(&g_cs[CS_P10A_TEST],        (void *)uc_p10a_test_stub))        return 0;
    if (!boot_install_jmp(&g_cs[CS_P10A_SET1],        (void *)uc_p10a_set1_stub))        return 0;
    if (!boot_install_jmp(&g_cs[CS_P10A_SET2],        (void *)uc_p10a_set2_stub))        return 0;
    if (!boot_install_jmp(&g_cs[CS_P10B_INIT],        (void *)uc_p10b_init_stub))        return 0;
    if (!boot_install_jmp(&g_cs[CS_P10B_TEST],        (void *)uc_p10b_test_stub))        return 0;
    if (!boot_install_jmp(&g_cs[CS_P10B_SET],         (void *)uc_p10b_set_stub))         return 0;

    return 1;
}

/* ---- Public API ----------------------------------------------------- */
void gfx_unitcap_register_params(void)
{
    sm5_param_register_list(k_unitcap_params, SM5_ARRAY_LEN(k_unitcap_params));
}

int gfx_unitcap_is_active(void)
{
    return g_uc_active;
}

uint32_t gfx_unitcap_get_cap(void)
{
    return g_uc_active ? g_uc_n : 150u;
}

uint32_t gfx_unitcap_get_2p_reserve(void)
{
    return g_uc_active ? g_uc_reserve_2p : 75u;
}

void *gfx_unitcap_get_p1_states(void)
{
    return g_uc_active ? g_uc_ext_p1_states : NULL;
}

void *gfx_unitcap_get_p2_main(void)
{
    return g_uc_active ? g_uc_ext_p2_main : NULL;
}

void gfx_unitcap_shutdown(int proc_term)
{
    if (proc_term)
        return;
    /* Once boot patches and runtime disp32 relocations are live in game code,
     * freeing the external pool arena on explicit FreeLibrary would UAF the
     * process. Keep the arena pinned when active; only release if inactive. */
    if (g_uc_active) {
        SM5_LOGW("unitcap", "shutdown(proc_term=0) while active: keeping pool arena pinned");
        return;
    }
    g_uc_diag.active = 0;
    free_arena();
}

int gfx_unitcap_install(void)
{
    const sm5_exe_info_t *exe_info = sm5_exe_get_info();
    int n_cfg = g_cfg_unit_cap;
    uint32_t i;
    uint32_t live_sc, live_bs, live_am, live_im, live_bh;

    g_uc_active = 0;
    g_uc_diag.active = 0;
    g_boot_hook_mark = sm5_hook_region_mark();

    if (n_cfg <= 0) {
        SM5_LOGI("unitcap", "OFF (UnitCap=%d -> 0 patches)", n_cfg);
        return 1;
    }

    if (!g_va.uc_sites || g_va.uc_site_count == 0u || g_va.uc_site_count > UC_MAX_SITES) {
        SM5_LOGW("unitcap", "unavailable on this EXE profile (uc_site_count=%u)", g_va.uc_site_count);
        return 0;
    }

    if (exe_info && exe_info->profile)
        g_rebase_delta = (intptr_t)exe_info->image_base - (intptr_t)exe_info->profile->expected_base;
    else
        g_rebase_delta = 0;

    /* Legacy SM5GFX_UNITCAP=1 + SM5GFX_UNITCAP_N compatibility */
    if (n_cfg < 150) {
        char env_n[32];
        if (GetEnvironmentVariableA("SM5GFX_UNITCAP_N", env_n, sizeof(env_n)) > 0)
            n_cfg = atoi(env_n);
        else
            n_cfg = 150;
    }
    if (n_cfg < 150) n_cfg = 150;
    if (n_cfg > 1024) n_cfg = 1024;
    g_uc_n = (uint32_t)n_cfg;

    if (g_cfg_horse_base <= 0) {
        g_uc_horse_base = g_uc_n;
    } else {
        uint32_t hb = (uint32_t)g_cfg_horse_base;
        if (hb < g_uc_n) hb = g_uc_n;
        if (hb > 2048u) hb = 2048u;
        g_uc_horse_base = hb;
    }
    g_uc_p50_base = g_uc_horse_base + 100u;

    if (g_cfg_wpn_cap <= 0) {
        g_uc_n_wpn = g_uc_n * 2u;
    } else {
        uint32_t wc = (uint32_t)g_cfg_wpn_cap;
        if (wc < g_uc_n * 2u) wc = g_uc_n * 2u;
        if (wc > 4096u) wc = 4096u;
        g_uc_n_wpn = wc;
    }

    g_uc_n_actlist = g_uc_n * 4u;
    if (g_uc_n_actlist <= g_uc_p50_base + 50u)
        g_uc_n_actlist = ((g_uc_p50_base + 100u + 63u) & ~63u);

    if (g_cfg_actrec_cap <= 0) {
        g_uc_n_rec = (g_uc_n > 300u) ? g_uc_n : 300u;
    } else {
        uint32_t rc = (uint32_t)g_cfg_actrec_cap;
        if (rc < 150u) rc = 150u;
        if (rc > 2048u) rc = 2048u;
        g_uc_n_rec = rc;
    }

    if (g_cfg_reserve_2p < 0)
        g_uc_reserve_2p = 75u;
    else if (g_cfg_reserve_2p > 127)
        g_uc_reserve_2p = 127u;
    else
        g_uc_reserve_2p = (uint32_t)g_cfg_reserve_2p;

    if (g_cfg_matbank_mb > 0) {
        int mb = g_cfg_matbank_mb;
        if (mb < 5) mb = 5;
        if (mb > 64) mb = 64;
        g_matbank_bytes = (uint32_t)mb * 1024u * 1024u;
    } else {
        uint32_t need = (g_uc_n * 20480u + 0xFFFFu) & ~0xFFFFu;
        g_matbank_bytes = (need > 0x480000u) ? need : 0x480000u;
    }

    g_uc_n_qtree = (g_uc_n * 8u > 4096u) ? (g_uc_n * 8u) : 4096u;
    if (g_uc_n_qtree > 16384u) g_uc_n_qtree = 16384u;

    /* Populate asm resume targets & helpers from g_va.unit.* */
    g_uc_ret_midsave_load = g_va.unit.va_uc_midsave_load_ret;
    g_uc_ret_p4_relink    = g_va.unit.va_uc_p4_relink_ret;
    g_uc_ret_p9_ecx       = g_va.unit.va_uc_p9_qtree_ecx_ret;
    g_uc_ret_p9_eax       = g_va.unit.va_uc_p9_qtree_eax_ret;
    g_uc_ret_p10b_test    = g_va.unit.va_uc_p10b_test_ret;
    g_uc_ret_p10b_set     = g_va.unit.va_uc_p10b_set_ret;
    g_uc_ret_comp_matbank = g_va.unit.va_uc_comp_matbank_ret;
    g_uc_ret_p10a_test    = g_va.unit.va_uc_p10a_test_ret;
    g_uc_ret_p10a_set1    = g_va.unit.va_uc_p10a_set1_ret;
    g_uc_ret_p10a_set2    = g_va.unit.va_uc_p10a_set2_ret;
    g_uc_ret_p10a_clear   = g_va.unit.va_uc_p10a_clear_ret;
    g_uc_ret_mm_off       = g_va.unit.va_uc_minimap_ret_off;
    g_uc_ret_mm_mob       = g_va.unit.va_uc_minimap_ret_mob;
    g_uc_ret_mm_skip      = g_va.unit.va_uc_minimap_ret_skip;
    g_uc_fn_qpush         = g_va.unit.fn_queue_push;

    if (!g_uc_ret_midsave_load || !g_uc_ret_p4_relink || !g_uc_ret_p9_ecx ||
        !g_uc_ret_p9_eax || !g_uc_ret_p10b_test || !g_uc_ret_p10b_set ||
        !g_uc_ret_comp_matbank || !g_uc_ret_p10a_test || !g_uc_ret_p10a_set1 ||
        !g_uc_ret_p10a_set2 || !g_uc_ret_p10a_clear || !g_uc_ret_mm_off ||
        !g_uc_ret_mm_mob || !g_uc_ret_mm_skip || !g_uc_fn_qpush ||
        !g_va.unit.dat_stage_ctx_ptr || !g_va.unit.dat_pbr_ptr ||
        !g_va.unit.dat_bs_ptr || !g_va.unit.dat_actmgr_ptr ||
        !g_va.unit.dat_ifacemgr_ptr || !g_va.unit.dat_stage_rt_ptr ||
        !g_va.unit.dat_bh_ptr || !g_va.unit.fn_init_actrec) {
        SM5_LOGW("unitcap", "incomplete g_va.unit addresses for this EXE profile");
        return 0;
    }

    if (!init_custom_sites())
        return 0;

    g_uc_diag.cap_n      = g_uc_n;
    g_uc_diag.horse_base = g_uc_horse_base;
    g_uc_diag.p50_base   = g_uc_p50_base;
    g_uc_diag.n_wpn      = g_uc_n_wpn;
    g_uc_diag.n_actlist  = g_uc_n_actlist;
    g_uc_diag.n_rec      = g_uc_n_rec;
    g_uc_diag.reserve_2p = g_uc_reserve_2p;
    g_uc_diag.n_qtree    = g_uc_n_qtree;

    SM5_LOGI("unitcap", "cfg N=%u horse=%u..%u p50=%u..%u wpn=%u actlist=%u rec=%u 2p_res=%u (diag=0x%08X)",
             g_uc_n, g_uc_horse_base, g_uc_horse_base + 99u,
             g_uc_p50_base, g_uc_p50_base + 49u,
             g_uc_n_wpn, g_uc_n_actlist, g_uc_n_rec, g_uc_reserve_2p,
             (unsigned)(uintptr_t)&g_uc_diag);

    /* Guard against late attachment when battle containers already exist */
    live_sc = *(volatile uint32_t *)g_va.unit.dat_stage_ctx_ptr;
    live_bs = *(volatile uint32_t *)g_va.unit.dat_bs_ptr;
    live_am = *(volatile uint32_t *)g_va.unit.dat_actmgr_ptr;
    live_im = *(volatile uint32_t *)g_va.unit.dat_ifacemgr_ptr;
    if (live_sc || live_bs || live_am || live_im) {
        SM5_LOGW("unitcap", "ABORT - battle/interface objects already live (sc=%08X bs=%08X am=%08X im=%08X)",
                 live_sc, live_bs, live_am, live_im);
        return 0;
    }

    /* Step 1: 100% pre-flight signature verification */
    if (!preflight_verify_all())
        return 0;

    /* Step 2: Allocate single 64B-aligned arena + MatBanks */
    if (!allocate_arena())
        return 0;

    /* Step 3: Initialize cur_val table and apply boot patches atomically */
    for (i = 0; i < g_va.uc_site_count; ++i)
        g_uc_cur_vals[i] = g_va.uc_sites[i].stock_val;
    g_journal_cnt = 0;

    if (!apply_static_immediates() || !apply_inline_redirects_and_hooks()) {
        boot_rollback();
        free_arena();
        SM5_LOGE("unitcap", "FAILED during boot install - rolled back cleanly");
        return 0;
    }

    /* Step 4: Handle startup race where BattleHeap already exists before install */
    live_bh = *(volatile uint32_t *)g_va.unit.dat_bh_ptr;
    if (live_bh != 0u) {
        typedef int (__stdcall *pfn_init_actrec_t)(void *);
        pfn_init_actrec_t fn_init = (pfn_init_actrec_t)g_va.unit.fn_init_actrec;
        uint32_t p8_bytes = UC_SZ_P8_STOCK + (g_uc_n_rec - 150u) * UC_SZ_P8_REC;
        uint32_t total = 0u;
        int n_p8;

        SM5_LOGI("unitcap", "P8: BattleHeap 0x%08X already live - relocating & re-initializing", live_bh);
        memset(g_uc_ext_p8_actrec, 0, (size_t)p8_bytes);
        n_p8 = reloc_p8_for_bh((void *)(uintptr_t)live_bh, &total);
        if ((uint32_t)n_p8 != total || total == 0u) {
            boot_rollback();
            free_arena();
            SM5_LOGE("unitcap", "late BattleHeap P8 reloc failed (%d/%u) - rolled back", n_p8, total);
            return 0;
        }
        fn_init(g_uc_ext_p8_actrec);
        g_uc_diag.n_bh_init++;
    }

    g_uc_active = 1;
    g_uc_diag.active = 1;
    SM5_LOGI("unitcap", "ACTIVE (%d boot patch entries applied)", g_journal_cnt);
    return 1;
}
