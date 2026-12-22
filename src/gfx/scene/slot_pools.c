/* ============================================================================
 * slot_pools.c - Unified Scene Capacity & Pool Relocator (PoolSwap + B80..B83)
 *
 * Zero hardcoded VAs (all VAs via g_va.gfx.*), 4GB LAA safe, zero polling
 * threads, zero hot-path logging, and IDA-audited minimal XMM protection:
 *   - B81 MDL slow path wrapped with SM5_ASM_SAVE_XMM / SM5_ASM_RESTORE_XMM
 *   - B82 scan/reset C helpers compiled with target("no-sse,fpmath=387") (0 XMM overhead)
 *   - B83 s1 (0x492634) saves/restores live xmm0 across InitArrays outer loop
 *   - B83 s2 & s18 C helpers compiled with target("no-sse,fpmath=387") (0 XMM overhead)
 * ============================================================================ */
#include "slot_pools.h"
#include "sm5_hook.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"
#include <string.h>

/* ============================================================================
 * Constants & Limits
 * ============================================================================ */
#define SP_B80_SLOT_BYTES       68u
#define SP_B80_MAX_SLOTS        40960
#define SP_B80_PRIMN_DEFAULT    40960
#define SP_B80_PRIMN_MAX        1048576
#define SP_B80_OTHER_ARENA      11520

#define SP_POOL_VT_N            12
#define SP_POOL_ARENA_OFF       0x10u
#define SP_OV_MAGIC             0x474D5346u
#define SP_OV_XOR               0xA5C3E1D7u

#define SP_B81_REF_MAX          8192u
#define SP_B81_REF_DEF          5120u
#define SP_B81_POOL_MAX         (4u * 1024u * 1024u)
#define SP_B81_MODEL_SLOTS      1344u
#define SP_B81_MODEL_BASES      32u
#define SP_B81_MODEL_UNK        0xFFFFFFFFu
#define SP_B81_COORD_STRIDE     0x25Cu

#define SP_B82_MAX_REC          2

#define SP_B83_WPOOL_SLOT       164u
#define SP_B83_NMAX             100
#define SP_B83_WPNMAX           1000
#define SP_B83_MOTION_NONE      0xFFFFu

/* ============================================================================
 * Configurable Parameters ([Pools])
 * ============================================================================ */
static int g_cfg_poolswap     = 2;       /* 0=off, 1=clone only, 2=private-heap overflow */
static int g_cfg_b80_on       = 1;
static int g_cfg_b80_slots    = 40960;
static int g_cfg_b80_primn    = SP_B80_PRIMN_DEFAULT;
static int g_cfg_b80_gate     = 40960;
static int g_cfg_b80_bcap     = 19000;
static int g_cfg_b80_poolcap  = 19000;
static int g_cfg_c80_on       = 1;
static int g_cfg_c80_n        = 16384;   /* 8192 or 16384 */

static int g_cfg_b81_on       = 1;
static int g_cfg_b81_ref_on   = 1;
static int g_cfg_b81_refcap   = 5120;
static int g_cfg_b81_reffield = 5120;
static int g_cfg_b81_validate = 1;
static int g_cfg_b81_pool_kb  = 4096;    /* 4 MiB */
static int g_cfg_b81_capgrp   = 1;
static int g_cfg_b81_model    = 1;
static int g_cfg_b81_rowclamp = 1;

static int g_cfg_b82_on       = 1;
static int g_cfg_b82_n700     = 14000;
static int g_cfg_b82_n200     = 4000;

static int g_cfg_b83_on       = 1;
static int g_cfg_b83_n        = 100;
static int g_cfg_b83_wpn      = 200;

/* Read-only telemetry */
static int g_stat_ref_peak    = 0;
static int g_stat_row_clamped = 0;
static int g_stat_dedup_hits  = 0;

static const char *const k_poolswap_names[] = { "Off", "Vtable Clone", "Pool Swap" };
static const int         k_poolswap_vals[]  = { 0, 1, 2 };

static const sm5_param_t k_slot_pool_params[] = {
    {
        .section = "Pools", .key = "PoolSwapMode", .env_alias = "SM5GFX_POOLSWAP",
        .label = "ResTable Pool Overflow Mode",
        .tooltip = "0=off, 1=vtable clone only, 2=private-heap overflow past 1 MiB (required for expanded pools)",
        .type = SM5_PARAM_ENUM, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_poolswap, .def_val = 2, .min_val = 0, .max_val = 2, .step = 1,
        .enum_names = k_poolswap_names, .enum_count = 3, .enum_values = k_poolswap_vals
    },
    {
        .section = "Pools", .key = "SlotReloc", .env_alias = "SM5GFX_SLOTRELOC",
        .label = "Expand Draw-Slot & Matrix Arena (B80)",
        .tooltip = "Relocate B-channel draw slots (1216->40960) and expand 1P+2P matrix arena",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_b80_on, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Pools", .key = "SlotCount", .env_alias = "SM5GFX_SLOTN",
        .label = "Draw-Slot Array Count", .tooltip = "B-channel draw slots (1216..40960)",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_b80_slots, .def_val = 40960, .min_val = 1216, .max_val = SP_B80_MAX_SLOTS, .step = 1024
    },
    {
        .section = "Pools", .key = "PrimEntryCount", .env_alias = "SM5GFX_PRIMN",
        .label = "Coordinator Prim Entries", .tooltip = "Coordinator n_slot & 48B/slot matrix arena budget",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_b80_primn, .def_val = SP_B80_PRIMN_DEFAULT, .min_val = 2048, .max_val = SP_B80_PRIMN_MAX, .step = 4096
    },
    {
        .section = "Pools", .key = "SlotGate", .env_alias = "SM5GFX_SLOTGATE",
        .label = "Draw-Slot Cursor Gate", .tooltip = "Per-frame cursor gate (<= SlotCount)",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_b80_gate, .def_val = 40960, .min_val = 1216, .max_val = SP_B80_MAX_SLOTS, .step = 1024
    },
    {
        .section = "Pools", .key = "SlotBCap", .env_alias = "SM5GFX_SLOTBCAP",
        .label = "B-Channel Static Cap", .tooltip = "Per-view static object B-channel slot cap",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_b80_bcap, .def_val = 19000, .min_val = 640, .max_val = 29440, .step = 512
    },
    {
        .section = "Pools", .key = "SlotPoolCap", .env_alias = "SM5GFX_SLOTPOOLCAP",
        .label = "Coordinator Record Pool Cap", .tooltip = "Coordinator #0/#1 pool cap (0 = match SlotBCap)",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_b80_poolcap, .def_val = 19000, .min_val = 0, .max_val = 29440, .step = 512
    },
    {
        .section = "Pools", .key = "CSlotReloc", .env_alias = "SM5GFX_CSLOTRELOC",
        .label = "Expand Tree/Grass C-Slots",
        .tooltip = "Relocate C-channel foliage slot array (512->16384/bank)",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_c80_on, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Pools", .key = "CSlotCount", .env_alias = "SM5GFX_CSLOTN",
        .label = "C-Channel Slots / Bank", .tooltip = "Must be 8192 or 16384",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_c80_n, .def_val = 16384, .min_val = 8192, .max_val = 16384, .step = 8192
    },
    {
        .section = "Pools", .key = "RefCapacityExpand", .env_alias = "SM5GFX_B81",
        .label = "Expand Ref/Shadow/Model Pools (B81)",
        .tooltip = "Expand shadow point pool (4 MiB), object ref table (5120), cap group, model counters & row clamp",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_b81_on, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Pools", .key = "RefTableCap", .env_alias = "SM5GFX_REFCAP",
        .label = "Object Reference Table Cap", .tooltip = "Per-view object reference table cap (1024..8192)",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_b81_refcap, .def_val = 5120, .min_val = 1024, .max_val = (int)SP_B81_REF_MAX, .step = 256
    },
    {
        .section = "Pools", .key = "RefFieldCap", .env_alias = "SM5GFX_REFFIELD",
        .label = "Coordinator #4 Ref Pool", .tooltip = "scene+0x2B55C reference coordinator capacity (1024..8192)",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_b81_reffield, .def_val = 5120, .min_val = 1024, .max_val = (int)SP_B81_REF_MAX, .step = 256
    },
    {
        .section = "Pools", .key = "ShadowPointPoolKB", .env_alias = "SM5GFX_SHADOW_POOL_KB",
        .label = "Shadow Point Pool (KiB)", .tooltip = "CLSPShadowMapper caster point pool (64..4096 KiB)",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_b81_pool_kb, .def_val = 4096, .min_val = 64, .max_val = 4096, .step = 256
    },
    {
        .section = "Pools", .key = "VisChainExpand", .env_alias = "SM5GFX_B82",
        .label = "Expand 700/200 Visible-Chain Pools (B82)",
        .tooltip = "Relocate CActionMgrComposite cloth/model visible-chain pools (700->14000, 200->4000)",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_b82_on, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Pools", .key = "VisPool700", .env_alias = "SM5GFX_B82N700",
        .label = "Visible Cloth Pool Count", .tooltip = "Expanded 700-pool count (700..14000)",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_b82_n700, .def_val = 14000, .min_val = 700, .max_val = 14000, .step = 700
    },
    {
        .section = "Pools", .key = "VisPool200", .env_alias = "SM5GFX_B82N200",
        .label = "Visible Model Pool Count", .tooltip = "Expanded 200-pool count (200..4000)",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_b82_n200, .def_val = 4000, .min_val = 200, .max_val = 4000, .step = 200
    },
    {
        .section = "Pools", .key = "EffectSlotsExpand", .env_alias = "SM5GFX_B83",
        .label = "Expand Effect & Weapon Motion Slots (B83)",
        .tooltip = "Expand per-view effect table (5->100), CActWeapon motion pool (10->200) & 2P dedupe",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_b83_on, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Pools", .key = "EffectSlotCount", .env_alias = "SM5GFX_B83N",
        .label = "Effect Slots / View", .tooltip = "Per-view effect slot table size (5..100)",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_b83_n, .def_val = 100, .min_val = 5, .max_val = SP_B83_NMAX, .step = 5
    },
    {
        .section = "Pools", .key = "WeaponMotionSlots", .env_alias = "SM5GFX_B83WPN",
        .label = "Weapon Motion Pool / Manager", .tooltip = "CActWeapon motion slots per manager (10..1000)",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_b83_wpn, .def_val = 200, .min_val = 10, .max_val = SP_B83_WPNMAX, .step = 20
    },
    /* Read-only telemetry */
    {
        .section = "Pools", .key = "StatRefTablePeak",
        .label = "Ref Table Peak Usage", .tooltip = "Peak simultaneous scene object references",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_READONLY | SM5_PF_NO_SAVE,
        .value_ptr = &g_stat_ref_peak, .def_val = 0, .min_val = 0, .max_val = 2147483647, .step = 1
    },
    {
        .section = "Pools", .key = "StatRowClamped",
        .label = "BindIndex Row Clamps", .tooltip = "Coordinator BindIndexStep11 rows clamped to bucket 1023",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_READONLY | SM5_PF_NO_SAVE,
        .value_ptr = &g_stat_row_clamped, .def_val = 0, .min_val = 0, .max_val = 2147483647, .step = 1
    },
    {
        .section = "Pools", .key = "StatEffect2PDedup",
        .label = "2P Motion Slot Dedups", .tooltip = "Duplicate 2P animated prop allocations merged into shared slot",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_READONLY | SM5_PF_NO_SAVE,
        .value_ptr = &g_stat_dedup_hits, .def_val = 0, .min_val = 0, .max_val = 2147483647, .step = 1
    }
};

void gfx_slot_pools_register_params(void)
{
    sm5_param_register_list(k_slot_pool_params, SM5_ARRAY_LEN(k_slot_pool_params));
}

static inline void put32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, 4u);
}

/* ============================================================================
 * Atomic Undo Log (reverse-order rollback on any partial-patch failure)
 * ============================================================================ */
#define SP_UNDO_MAX 160

typedef struct sp_undo_ent_s {
    uintptr_t va;
    uint8_t   orig[32];
    uint8_t   len;
} sp_undo_ent_t;

static sp_undo_ent_t g_sp_undo[SP_UNDO_MAX];
static int           g_sp_nundo = 0;

/* Recorded B80 B-channel and C-channel ranges for runtime reloc-failure rollback */
static int g_b80_undo_b_start = 0;
static int g_b80_undo_c_start = 0;
static int g_b80_undo_c_end   = 0;

static void sp_undo_restore_range(int start, int end)
{
    int i;
    if (start < 0) start = 0;
    if (end > g_sp_nundo) end = g_sp_nundo;
    for (i = end - 1; i >= start; i--) {
        if (g_sp_undo[i].va && g_sp_undo[i].len > 0u) {
            sm5_hook_write_bytes(g_sp_undo[i].va, g_sp_undo[i].orig, g_sp_undo[i].len,
                                 "gfx.sp_rb", SM5_HOOK_ALLOW_OVERLAP);
            g_sp_undo[i].va = 0u;
        }
    }
}

static void sp_undo_rollback_to(int mark)
{
    sp_undo_restore_range(mark, g_sp_nundo);
    if (mark < g_sp_nundo)
        g_sp_nundo = mark;
}

static void sp_undo_record(uintptr_t va, const uint8_t *snap, size_t len)
{
    if (g_sp_nundo < SP_UNDO_MAX && len <= sizeof(g_sp_undo[0].orig)) {
        g_sp_undo[g_sp_nundo].va  = va;
        g_sp_undo[g_sp_nundo].len = (uint8_t)len;
        memcpy(g_sp_undo[g_sp_nundo].orig, snap, len);
        g_sp_nundo++;
    }
}

static int sp_undo_patch_masked(uintptr_t va, const uint8_t *exp, const uint8_t *mask,
                                const uint8_t *pat, size_t len, const char *tag)
{
    uint8_t snap[32];
    if (len == 0u || len > sizeof(snap))
        return 0;
    memcpy(snap, (const void *)va, len);
    if (!sm5_hook_patch_masked(va, exp, mask, pat, len, tag))
        return 0;
    sp_undo_record(va, snap, len);
    return 1;
}

static int sp_undo_patch_jmp(uintptr_t va, const uint8_t *exp, const uint8_t *mask,
                             size_t len, void *stub, const char *tag)
{
    uint8_t pat[16];
    int32_t rel;
    if (len < 5u || len > sizeof(pat))
        return 0;
    rel = (int32_t)((uintptr_t)stub - (va + 5u));
    pat[0] = 0xE9u;
    memcpy(pat + 1, &rel, 4u);
    if (len > 5u) memset(pat + 5, 0x90, len - 5u);
    return sp_undo_patch_masked(va, exp, mask, pat, len, tag);
}

static int sp_undo_patch_rel_call(uintptr_t va, void *target, uintptr_t expect_tgt, const char *tag)
{
    uint8_t snap[5];
    memcpy(snap, (const void *)va, 5u);
    if (!sm5_hook_patch_rel_call(va, target, expect_tgt, NULL, tag))
        return 0;
    sp_undo_record(va, snap, 5u);
    return 1;
}

static int sp_undo_inline_call(uintptr_t va, const uint8_t *exp, size_t len,
                               void *callee, const char *tag)
{
    uint8_t snap[32];
    if (len < 5u || len > sizeof(snap))
        return 0;
    memcpy(snap, (const void *)va, len);
    if (!sm5_hook_install_inline_call(va, exp, NULL, len, callee, tag))
        return 0;
    sp_undo_record(va, snap, len);
    return 1;
}

/* ============================================================================
 * PART 1: S0 PoolSwap (ResTable 1 MiB CMemoryAllocator Overflow -> Win32 Heap)
 * ============================================================================ */
typedef void *(__thiscall *sp_pool_alloc_fn)(void *self, int n);
typedef void *(__thiscall *sp_pool_alloc_al_fn)(void *self, int n, uint32_t align);
typedef void *(__thiscall *sp_pool_realloc_fn)(void *self, void *p, int n);
typedef void *(__thiscall *sp_pool_realloc_al_fn)(void *self, void *p, int n, uint32_t align);
typedef void  (__thiscall *sp_pool_free_fn)(void *self, void *p);

typedef struct sp_ov_hdr_s {
    uint32_t m1;
    uint32_t m2;
    uint32_t size;
    uint32_t base;
} sp_ov_hdr_t;

static void                 *g_pool_vt[SP_POOL_VT_N];
static void                 *g_pool_orig[SP_POOL_VT_N];
static sp_pool_alloc_fn      g_p_alloc      = NULL;
static sp_pool_alloc_al_fn   g_p_alloc_al   = NULL;
static sp_pool_realloc_fn    g_p_realloc    = NULL;
static sp_pool_realloc_al_fn g_p_realloc_al = NULL;
static sp_pool_free_fn       g_p_free       = NULL;
static HANDLE                g_ov_heap      = NULL;
static int                   g_pool_applied = 0;
static volatile LONG         g_ov_live = 0, g_ov_freed = 0;

static void *ov_alloc(int n, uint32_t align)
{
    uint8_t *raw, *p;
    sp_ov_hdr_t *h;
    uint32_t total;

    if (!g_ov_heap || n < 0)
        return NULL;
    if (align < 16u || (align & (align - 1u)) != 0u)
        align = 16u;
    total = 16u + (uint32_t)n + align;
    raw = (uint8_t *)HeapAlloc(g_ov_heap, 0, total);
    if (!raw)
        return NULL;
    p = (uint8_t *)(((uintptr_t)(raw + 16) + align - 1u) & ~(uintptr_t)(align - 1u));
    h = (sp_ov_hdr_t *)(p - 16);
    h->m1   = SP_OV_MAGIC;
    h->m2   = (uint32_t)(uintptr_t)raw ^ SP_OV_XOR;
    h->size = (uint32_t)n;
    h->base = (uint32_t)(uintptr_t)raw;
    InterlockedIncrement(&g_ov_live);
    return p;
}

static sp_ov_hdr_t *ov_hdr_of(void *p)
{
    sp_ov_hdr_t *h;
    if (!sm5_is_valid_ptr(p) || !g_ov_heap)
        return NULL;
    h = (sp_ov_hdr_t *)((uint8_t *)p - 16);
    if (h->m1 != SP_OV_MAGIC)
        return NULL;
    if (h->m2 != (h->base ^ SP_OV_XOR))
        return NULL;
    if (!h->base || (uintptr_t)p <= (uintptr_t)h->base)
        return NULL;
    return h;
}

static void ov_free(void *p)
{
    sp_ov_hdr_t *h = ov_hdr_of(p);
    uintptr_t base;
    if (!h)
        return;
    base = (uintptr_t)h->base;
    h->m1 = 0u;
    HeapFree(g_ov_heap, 0, (void *)base);
    InterlockedDecrement(&g_ov_live);
    InterlockedIncrement(&g_ov_freed);
}

static void *ov_realloc(void *p, int n, uint32_t align)
{
    sp_ov_hdr_t *h = ov_hdr_of(p);
    uint32_t old;
    void *np;
    if (!h)
        return NULL;
    old = h->size;
    np = ov_alloc(n, align);
    if (!np)
        return NULL;
    memcpy(np, p, old < (uint32_t)n ? old : (uint32_t)n);
    ov_free(p);
    return np;
}

static void *__thiscall __attribute__((force_align_arg_pointer))
pool_w_alloc(void *self, int n)
{
    void *p;
    if (!self || *(const uint32_t *)((const uint8_t *)self + SP_POOL_ARENA_OFF) == 0u)
        return NULL;
    if (g_p_alloc) {
        p = g_p_alloc(self, n);
        if (p) return p;
    }
    return ov_alloc(n, 16u);
}

static void *__thiscall __attribute__((force_align_arg_pointer))
pool_w_alloc_al(void *self, int n, uint32_t align)
{
    void *p;
    if (!self || *(const uint32_t *)((const uint8_t *)self + SP_POOL_ARENA_OFF) == 0u)
        return NULL;
    if (g_p_alloc_al) {
        p = g_p_alloc_al(self, n, align);
        if (p) return p;
    }
    return ov_alloc(n, align);
}

static void *__thiscall __attribute__((force_align_arg_pointer))
pool_w_realloc(void *self, void *p, int n)
{
    if (!p) return pool_w_alloc(self, n);
    if (ov_hdr_of(p)) return ov_realloc(p, n, 16u);
    return g_p_realloc ? g_p_realloc(self, p, n) : NULL;
}

static void *__thiscall __attribute__((force_align_arg_pointer))
pool_w_realloc_al(void *self, void *p, int n, uint32_t align)
{
    if (!p) return pool_w_alloc_al(self, n, align);
    if (ov_hdr_of(p)) return ov_realloc(p, n, align);
    return g_p_realloc_al ? g_p_realloc_al(self, p, n, align) : NULL;
}

static void __thiscall __attribute__((force_align_arg_pointer))
pool_w_free(void *self, void *p)
{
    if (!p) return;
    if (ov_hdr_of(p)) { ov_free(p); return; }
    if (g_p_free) g_p_free(self, p);
}

static int poolswap_ensure(void)
{
    uintptr_t obj_va = g_va.gfx.dat_pool_alloc_obj;
    uintptr_t vft_va = g_va.gfx.vft_mem_allocator;
    uintptr_t cur_vt, new_vt;
    int i;

    if (g_cfg_poolswap <= 0 || !obj_va || !vft_va)
        return 0;

    cur_vt = *(const volatile uintptr_t *)obj_va;
    if (g_pool_applied) {
        if (cur_vt == vft_va) {
            new_vt = (uintptr_t)&g_pool_vt[0];
            sm5_hook_write_bytes(obj_va, &new_vt, 4u, "gfx.poolswap_vft", SM5_HOOK_ALLOW_OVERLAP);
        }
        return 1;
    }

    if (cur_vt != vft_va)
        return 0; /* CMemoryAllocator ctor hasn't run yet; will retry on ctor700/InitArrays */

    for (i = 0; i < SP_POOL_VT_N; i++) {
        uintptr_t fn = *(const uintptr_t *)(vft_va + (uintptr_t)i * 4u);
        if (!sm5_is_user_ptr(fn))
            return 0;
        g_pool_orig[i] = (void *)fn;
        g_pool_vt[i]   = g_pool_orig[i];
    }
    g_p_alloc      = (sp_pool_alloc_fn)g_pool_orig[5];
    g_p_alloc_al   = (sp_pool_alloc_al_fn)g_pool_orig[4];
    g_p_realloc    = (sp_pool_realloc_fn)g_pool_orig[9];
    g_p_realloc_al = (sp_pool_realloc_al_fn)g_pool_orig[8];
    g_p_free       = (sp_pool_free_fn)g_pool_orig[10];

    if (g_cfg_poolswap >= 2) {
        if (!g_ov_heap) {
            g_ov_heap = HeapCreate(0, 0, 0);
            if (!g_ov_heap)
                return 0;
        }
        g_pool_vt[4]  = (void *)pool_w_alloc_al;
        g_pool_vt[5]  = (void *)pool_w_alloc;
        g_pool_vt[8]  = (void *)pool_w_realloc_al;
        g_pool_vt[9]  = (void *)pool_w_realloc;
        g_pool_vt[10] = (void *)pool_w_free;
    }

    new_vt = (uintptr_t)&g_pool_vt[0];
    if (!sm5_hook_write_bytes(obj_va, &new_vt, 4u, "gfx.poolswap_vft", SM5_HOOK_ALLOW_OVERLAP))
        return 0;

    g_pool_applied = 1;
    SM5_LOGI("pools", "S0 PoolSwap active (mode=%d, obj=0x%08X vft=0x%08X -> %p)",
             g_cfg_poolswap, (unsigned)obj_va, (unsigned)vft_va, (void *)&g_pool_vt[0]);
    return 1;
}

/* ============================================================================
 * PART 2: B80 (B + C Draw-Slot Array Relocation & Matrix Arena Expansion)
 * ============================================================================ */
static void    *g_b80_slot_buf   = NULL;
static uintptr_t g_b80_last_disp = 0u;
static int      g_b80_active     = 0;
static int      g_b80_failed     = 0;
static int      g_b80_owns_arena = 0;

static void    *g_c80_buf        = NULL;
static uintptr_t g_c80_last_disp = 0u;
static int      g_c80_active     = 0;
static int      g_c80_failed     = 0;
static int      g_c80_shift      = 14;
static int      g_c80_total      = 32768;
static int      g_c80_stat1      = 7680;
static int      g_c80_stat2      = 3840;

/* Globals read directly by pure-ASM stubs (0 hardcoded VAs) */
static uintptr_t g_b80_seh_va     __attribute__((used)) = 0u;
static uintptr_t g_b80_init_ret   __attribute__((used)) = 0u;
static uintptr_t g_c80_fade_ret   __attribute__((used)) = 0u;
static uint32_t  g_c80_fade_sgl   __attribute__((used)) = 2560u;
static uint32_t  g_c80_fade_spl   __attribute__((used)) = 1280u;
static uint32_t  g_c80_stat_sgl   __attribute__((used)) = 7680u;

extern void sp_b80_init_stub(void);
extern void sp_c80_fade_stub(void);
void __cdecl __attribute__((used, noinline, force_align_arg_pointer))
sp_b80_reloc_c(uintptr_t p_scene);

__asm__(
".text\n"

/* RG_StageCtx_InitArrays_R12 (0x4921F0, 7B): 0 live XMM */
".globl _sp_b80_init_stub\n"
"_sp_b80_init_stub:\n"
"    pushad\n"
"    mov  eax, dword ptr [esp+36]\n"
"    push eax\n"
"    call _sp_b80_reloc_c\n"
"    add  esp, 4\n"
"    popad\n"
"    push -1\n"
"    push dword ptr [_g_b80_seh_va]\n"
"    jmp  dword ptr [_g_b80_init_ret]\n"

/* 0x490CED (6B): pure GPR asm, xmm0/xmm1 live -> 0 XMM touched */
".globl _sp_c80_fade_stub\n"
"_sp_c80_fade_stub:\n"
"    pushad\n"
"    mov  eax, dword ptr [edi+0x2B564]\n"
"    mov  ebx, dword ptr [_g_c80_fade_spl]\n"
"    cmp  eax, dword ptr [_g_c80_stat_sgl]\n"
"    jne  1f\n"
"    mov  ebx, dword ptr [_g_c80_fade_sgl]\n"
"1:\n"
"    mov  dword ptr [edi+0x2B568], ebx\n"
"    popad\n"
"    jmp  dword ptr [_g_c80_fade_ret]\n"
);

static const struct {
    uint8_t exp[10];
    uint8_t n;
    uint8_t off;
    uint8_t is_count;
} k_b80_imm[8] = {
    { { 0x81,0xBF,0xC4,0x7F,0x02,0x00,0xC0,0x04,0x00,0x00 }, 10, 6, 0 },
    { { 0x81,0xBD,0xC4,0x7F,0x02,0x00,0xC0,0x04,0x00,0x00 }, 10, 6, 0 },
    { { 0x81,0xBD,0xC4,0x7F,0x02,0x00,0xC0,0x04,0x00,0x00 }, 10, 6, 0 },
    { { 0x81,0xFE,0xC0,0x04,0x00,0x00 },                     6,  2, 0 },
    { { 0x81,0xBD,0xC4,0x7F,0x02,0x00,0xC0,0x04,0x00,0x00 }, 10, 6, 0 },
    { { 0x68,0xC0,0x04,0x00,0x00 },                          5,  1, 1 },
    { { 0x68,0xC0,0x04,0x00,0x00 },                          5,  1, 1 },
    { { 0xBF,0xC0,0x04,0x00,0x00 },                          5,  1, 1 },
};

static const struct {
    uint8_t exp[7];
    uint8_t n;
    uint8_t off;
} k_b80_disp[8] = {
    { { 0x8D,0xB4,0x8D,0xC4,0x21,0x00,0x00 }, 7, 3 },
    { { 0x8D,0xB4,0x95,0xC4,0x21,0x00,0x00 }, 7, 3 },
    { { 0x8D,0xB4,0x8D,0xC4,0x21,0x00,0x00 }, 7, 3 },
    { { 0x8D,0xB4,0x95,0xC4,0x21,0x00,0x00 }, 7, 3 },
    { { 0x8D,0xB4,0x8D,0xC4,0x21,0x00,0x00 }, 7, 3 },
    { { 0x8D,0xB5,0xC4,0x21,0x00,0x00 },      6, 2 },
    { { 0x8D,0x8E,0xC4,0x21,0x00,0x00 },      6, 2 },
    { { 0x05,0xC4,0x21,0x00,0x00 },           5, 1 },
};

static const struct {
    uint8_t exp[7];
    uint8_t n;
    uint8_t off;
} k_c80_disp[6] = {
    { { 0x8D,0xB4,0x93,0xF0,0x64,0x01,0x00 }, 7, 3 },
    { { 0x8D,0xB4,0x8B,0xF0,0x64,0x01,0x00 }, 7, 3 },
    { { 0x8D,0xB4,0x93,0xF0,0x64,0x01,0x00 }, 7, 3 },
    { { 0x8D,0xB5,0xF0,0x64,0x01,0x00 },      6, 2 },
    { { 0x8D,0x96,0xF0,0x64,0x01,0x00 },      6, 2 },
    { { 0x05,0xF0,0x64,0x01,0x00 },           5, 1 },
};

static const struct {
    uint8_t exp[10];
    uint8_t n;
    uint8_t off;
    uint8_t is_total;
} k_c80_imm[4] = {
    { { 0x81,0xBB,0xFC,0x7F,0x02,0x00,0x00,0x02,0x00,0x00 }, 10, 6, 0 },
    { { 0x68,0x00,0x04,0x00,0x00 },                          5,  1, 1 },
    { { 0x68,0x00,0x04,0x00,0x00 },                          5,  1, 1 },
    { { 0xBF,0x00,0x02,0x00,0x00 },                          5,  1, 0 },
};

static const struct {
    uint8_t exp[6];
    uint8_t reg_op;
} k_b80_pool[4] = {
    { { 0x8B,0x8B,0x4C,0xB5,0x02,0x00 }, 0xC1 },
    { { 0x8B,0xB3,0x4C,0xB5,0x02,0x00 }, 0xC6 },
    { { 0x8B,0x8B,0x4C,0xB5,0x02,0x00 }, 0xC1 },
    { { 0x8B,0xB3,0x4C,0xB5,0x02,0x00 }, 0xC6 },
};

static const struct {
    uint8_t exp[10];
    uint8_t half;
} k_b80_nslot[2] = {
    { { 0xC7,0x87,0x48,0xB5,0x02,0x00,0x00,0x04,0x00,0x00 }, 1 },
    { { 0xC7,0x87,0x48,0xB5,0x02,0x00,0x00,0x08,0x00,0x00 }, 0 },
};

static const struct {
    uint8_t exp[10];
    uint8_t is_split;
} k_c80_stat[2] = {
    { { 0xC7,0x87,0x64,0xB5,0x02,0x00,0x80,0x01,0x00,0x00 }, 0 },
    { { 0xC7,0x87,0x64,0xB5,0x02,0x00,0xC0,0x00,0x00,0x00 }, 1 },
};

static void b80_reloc_table(uintptr_t p_scene, void *buf,
                            const uintptr_t *vas, const uint8_t *offs, int count,
                            uint32_t inline_off, uintptr_t *io_last_disp,
                            int *io_failed, const char *tag)
{
    uint32_t disp = (uint32_t)((uintptr_t)buf - p_scene);
    uint32_t prev[8];
    int i, bad = 0;

    for (i = 0; i < count; i++) {
        uint32_t cur = 0u;
        memcpy(&cur, (const void *)(vas[i] + offs[i]), 4u);
        if (cur != inline_off && cur != (uint32_t)*io_last_disp) {
            SM5_LOGE("pools", "%s reloc mismatch @ 0x%08X (got 0x%08X)", tag, (unsigned)vas[i], cur);
            *io_failed = 1;
            return;
        }
        prev[i] = cur;
    }

    for (i = 0; i < count; i++) {
        uint32_t v = 0u;
        if (!sm5_hook_write_bytes(vas[i] + offs[i], &disp, 4u, tag, SM5_HOOK_ALLOW_OVERLAP)) {
            bad++;
            break;
        }
        memcpy(&v, (const void *)(vas[i] + offs[i]), 4u);
        if ((uint32_t)(p_scene + v) != (uint32_t)(uintptr_t)buf)
            bad++;
    }

    if (bad) {
        for (i = 0; i < count; i++)
            sm5_hook_write_bytes(vas[i] + offs[i], &prev[i], 4u, tag, SM5_HOOK_ALLOW_OVERLAP);
        *io_failed = 1;
        return;
    }
    *io_last_disp = disp;
}

static void b80_undo_c_runtime(void)
{
    if (g_b80_undo_c_end > g_b80_undo_c_start)
        sp_undo_restore_range(g_b80_undo_c_start, g_b80_undo_c_end);
    g_c80_active = 0;
}

static void b80_undo_b_runtime(void)
{
    /* Undo C-channel first (depends on B80 InitArrays/arena), then B-channel */
    b80_undo_c_runtime();
    if (g_b80_undo_c_start > g_b80_undo_b_start)
        sp_undo_restore_range(g_b80_undo_b_start, g_b80_undo_c_start);
    g_b80_active = 0;
    g_b80_owns_arena = 0;
}

void __cdecl __attribute__((used, noinline, force_align_arg_pointer))
sp_b80_reloc_c(uintptr_t p_scene)
{
    poolswap_ensure();
    if (!sm5_is_user_ptr(p_scene))
        return;

    if (g_c80_active && !g_c80_failed && g_c80_buf) {
        static const uint8_t k_coffs[6] = { 3, 3, 3, 2, 2, 1 };
        b80_reloc_table(p_scene, g_c80_buf, g_va.gfx.va_b80_cdisp, k_coffs, 6,
                        SM5_OFF_SCENE_C_SLOTS, &g_c80_last_disp, &g_c80_failed, "gfx.c80_disp");
        if (g_c80_failed) {
            SM5_LOGE("pools", "C80 reloc failed -> rolling back C-channel counts to prevent inline overflow");
            b80_undo_c_runtime();
        }
    }
    if (g_b80_active && !g_b80_failed && g_b80_slot_buf) {
        static const uint8_t k_boffs[8] = { 3, 3, 3, 3, 3, 2, 2, 1 };
        b80_reloc_table(p_scene, g_b80_slot_buf, g_va.gfx.va_b80_disp, k_boffs, 8,
                        SM5_OFF_SCENE_B_SLOTS, &g_b80_last_disp, &g_b80_failed, "gfx.b80_disp");
        if (g_b80_failed) {
            SM5_LOGE("pools", "B80 reloc failed -> rolling back B+C counts to prevent inline overflow");
            b80_undo_b_runtime();
        }
    }
}

static int install_b80(void)
{
    static const uint8_t k_exp_init[7]   = { 0x6A, 0xFF, 0x68, 0, 0, 0, 0 };
    static const uint8_t k_msk_init[7]   = { 0xFF, 0xFF, 0xFF, 0, 0, 0, 0 };
    static const uint8_t k_exp_bcap[6]   = { 0x3B, 0x85, 0x4C, 0xB5, 0x02, 0x00 };
    static const uint8_t k_exp_cfade[6]  = { 0x89, 0x87, 0x68, 0xB5, 0x02, 0x00 };
    static const uint8_t k_exp_cshift[3] = { 0xC1, 0xE0, 0x09 };
    static const uint8_t k_exp_apush[5]  = { 0x68, 0x00, 0x00, 0x01, 0x00 };
    static const uint8_t k_exp_aand[5]   = { 0x25, 0x00, 0x00, 0x01, 0x00 };
    int i, want_c, max_bcap, mark_b, mark_c;
    uint8_t pat[10];

    g_b80_active = 0;
    g_c80_active = 0;
    g_b80_owns_arena = 0;

    if (!g_cfg_b80_on || !g_va.gfx.fn_stage_init_arrays || !g_va.gfx.va_b80_seh_handler)
        return 0;

    /* Clamp parameters safely (prevent signed underflow when SlotGate < 12160) */
    if (g_cfg_b80_slots < 1216) g_cfg_b80_slots = 1216;
    if (g_cfg_b80_slots > SP_B80_MAX_SLOTS) g_cfg_b80_slots = SP_B80_MAX_SLOTS;
    if (g_cfg_b80_primn < 2048) g_cfg_b80_primn = 2048;
    if (g_cfg_b80_primn > SP_B80_PRIMN_MAX) g_cfg_b80_primn = SP_B80_PRIMN_MAX;
    if (g_cfg_b80_primn < g_cfg_b80_slots) g_cfg_b80_primn = g_cfg_b80_slots;
    if (g_cfg_b80_gate < 1216) g_cfg_b80_gate = 1216;
    if (g_cfg_b80_gate > g_cfg_b80_slots) g_cfg_b80_gate = g_cfg_b80_slots;
    max_bcap = (g_cfg_b80_gate > SP_B80_OTHER_ARENA + 640)
             ? (g_cfg_b80_gate - SP_B80_OTHER_ARENA) : 640;
    if (g_cfg_b80_bcap < 640) g_cfg_b80_bcap = 640;
    if (g_cfg_b80_bcap > max_bcap) g_cfg_b80_bcap = max_bcap;
    if (g_cfg_b80_poolcap <= 0) g_cfg_b80_poolcap = g_cfg_b80_bcap;
    if (g_cfg_b80_poolcap < 640) g_cfg_b80_poolcap = 640;
    if (g_cfg_b80_poolcap > max_bcap) g_cfg_b80_poolcap = max_bcap;

    want_c = g_cfg_c80_on;
    if (want_c) {
        int single, spl;
        if (g_cfg_c80_n != 8192 && g_cfg_c80_n != 16384)
            g_cfg_c80_n = 16384;
        g_c80_shift = (g_cfg_c80_n == 16384) ? 14 : 13;
        g_c80_total = g_cfg_c80_n * 2;
        single = (g_cfg_c80_n < 10240) ? g_cfg_c80_n : 10240;
        g_c80_stat1    = single * 3 / 4;
        g_c80_fade_sgl = (uint32_t)(single - g_c80_stat1);
        spl = (g_cfg_c80_n / 2) < 5120 ? (g_cfg_c80_n / 2) : 5120;
        g_c80_stat2    = spl * 3 / 4;
        g_c80_fade_spl = (uint32_t)(spl - g_c80_stat2);
        g_c80_stat_sgl = (uint32_t)g_c80_stat1;

        if (g_cfg_poolswap < 2 ||
            g_cfg_b80_primn < g_cfg_b80_bcap + SP_B80_OTHER_ARENA + single) {
            SM5_LOGW("pools", "C80 disabled: requires PoolSwapMode=2 and PrimEntryCount >= %d (got %d)",
                     g_cfg_b80_bcap + SP_B80_OTHER_ARENA + single, g_cfg_b80_primn);
            want_c = 0;
        }
    }

    /* Refuse if scene already initialized */
    if (g_va.gfx.dat_scene_ptr && *(void * const *)g_va.gfx.dat_scene_ptr != NULL) {
        SM5_LOGW("pools", "B80 skipped: scene already allocated");
        return 0;
    }

    /* All-or-nothing precheck */
    if (!sm5_hook_verify_masked(g_va.gfx.fn_stage_init_arrays, k_exp_init, k_msk_init, 7u) ||
        !sm5_hook_verify_abs32_operand(g_va.gfx.fn_stage_init_arrays, 3u, g_va.gfx.va_b80_seh_handler) ||
        !sm5_hook_verify_masked(g_va.gfx.va_b80_bcap, k_exp_bcap, NULL, 6u))
        return 0;

    for (i = 0; i < 8; i++) {
        if (!sm5_hook_verify_masked(g_va.gfx.va_b80_imm[i], k_b80_imm[i].exp, NULL, k_b80_imm[i].n) ||
            !sm5_hook_verify_masked(g_va.gfx.va_b80_disp[i], k_b80_disp[i].exp, NULL, k_b80_disp[i].n))
            return 0;
    }
    for (i = 0; i < 4; i++) {
        if (!sm5_hook_verify_masked(g_va.gfx.va_b80_pool[i], k_b80_pool[i].exp, NULL, 6u))
            return 0;
    }
    if (g_cfg_b80_primn > 2048) {
        for (i = 0; i < 2; i++)
            if (!sm5_hook_verify_masked(g_va.gfx.va_b80_nslot[i], k_b80_nslot[i].exp, NULL, 10u))
                return 0;
        for (i = 0; i < 8; i++)
            if (!sm5_hook_verify_masked(g_va.gfx.va_b80_arena[i], (i & 1) ? k_exp_aand : k_exp_apush, NULL, 5u))
                return 0;
    }
    if (want_c) {
        for (i = 0; i < 6; i++)
            if (!sm5_hook_verify_masked(g_va.gfx.va_b80_cdisp[i], k_c80_disp[i].exp, NULL, k_c80_disp[i].n))
                return 0;
        for (i = 0; i < 4; i++)
            if (!sm5_hook_verify_masked(g_va.gfx.va_b80_cimm[i], k_c80_imm[i].exp, NULL, k_c80_imm[i].n))
                return 0;
        for (i = 0; i < 3; i++)
            if (!sm5_hook_verify_masked(g_va.gfx.va_b80_cshift[i], k_exp_cshift, NULL, 3u))
                return 0;
        for (i = 0; i < 2; i++)
            if (!sm5_hook_verify_masked(g_va.gfx.va_b80_cstat[i], k_c80_stat[i].exp, NULL, 10u))
                return 0;
        if (!sm5_hook_verify_masked(g_va.gfx.va_b80_cfade, k_exp_cfade, NULL, 6u))
            return 0;
    }

    /* Allocate external slot arrays */
    g_b80_slot_buf = VirtualAlloc(NULL, (size_t)g_cfg_b80_slots * SP_B80_SLOT_BYTES,
                                  MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_b80_slot_buf)
        return 0;

    if (want_c) {
        g_c80_buf = VirtualAlloc(NULL, (size_t)g_c80_total * SP_B80_SLOT_BYTES,
                                 MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!g_c80_buf)
            want_c = 0;
    }

    mark_b = g_sp_nundo;
    g_b80_undo_b_start = mark_b;

    /* Install InitArrays hook FIRST so relocation always precedes count growth */
    g_b80_seh_va   = g_va.gfx.va_b80_seh_handler;
    g_b80_init_ret = g_va.gfx.fn_stage_init_arrays + 7u;
    if (!sp_undo_patch_jmp(g_va.gfx.fn_stage_init_arrays, k_exp_init, k_msk_init, 7u,
                           (void *)sp_b80_init_stub, "gfx.b80_init"))
        goto fail_b80;

    for (i = 0; i < 8; i++) {
        memcpy(pat, k_b80_imm[i].exp, k_b80_imm[i].n);
        put32(pat + k_b80_imm[i].off, (uint32_t)(k_b80_imm[i].is_count ? g_cfg_b80_slots : g_cfg_b80_gate));
        if (!sp_undo_patch_masked(g_va.gfx.va_b80_imm[i], k_b80_imm[i].exp, NULL, pat, k_b80_imm[i].n, "gfx.b80_imm"))
            goto fail_b80;
    }
    for (i = 0; i < 4; i++) {
        pat[0] = 0xC7u; pat[1] = k_b80_pool[i].reg_op;
        put32(pat + 2, (uint32_t)g_cfg_b80_poolcap);
        if (!sp_undo_patch_masked(g_va.gfx.va_b80_pool[i], k_b80_pool[i].exp, NULL, pat, 6u, "gfx.b80_pool"))
            goto fail_b80;
    }

    if (g_cfg_b80_primn > 2048) {
        uint32_t arena_bytes = (uint32_t)g_cfg_b80_primn * 48u;
        for (i = 0; i < 2; i++) {
            memcpy(pat, k_b80_nslot[i].exp, 10u);
            put32(pat + 6, (uint32_t)(k_b80_nslot[i].half ? (g_cfg_b80_primn / 2) : g_cfg_b80_primn));
            if (!sp_undo_patch_masked(g_va.gfx.va_b80_nslot[i], k_b80_nslot[i].exp, NULL, pat, 10u, "gfx.b80_nslot"))
                goto fail_b80;
        }
        for (i = 0; i < 8; i++) {
            const uint8_t *exp = (i & 1) ? k_exp_aand : k_exp_apush;
            memcpy(pat, exp, 5u);
            put32(pat + 1, arena_bytes);
            if (!sp_undo_patch_masked(g_va.gfx.va_b80_arena[i], exp, NULL, pat, 5u, "gfx.b80_arena"))
                goto fail_b80;
        }
        g_b80_owns_arena = 1;
    }

    /* B-channel static cap */
    pat[0] = 0x81u; pat[1] = 0xF8u;
    put32(pat + 2, (uint32_t)g_cfg_b80_bcap);
    if (!sp_undo_patch_masked(g_va.gfx.va_b80_bcap, k_exp_bcap, NULL, pat, 6u, "gfx.b80_bcap"))
        goto fail_b80;
    g_b80_active = 1;

    mark_c = g_sp_nundo;
    g_b80_undo_c_start = mark_c;
    g_b80_undo_c_end   = mark_c;

    if (want_c) {
        int c_ok = 1;
        for (i = 0; i < 3 && c_ok; i++) {
            pat[0] = 0xC1u; pat[1] = 0xE0u; pat[2] = (uint8_t)g_c80_shift;
            c_ok = sp_undo_patch_masked(g_va.gfx.va_b80_cshift[i], k_exp_cshift, NULL, pat, 3u, "gfx.c80_shift");
        }
        for (i = 0; i < 4 && c_ok; i++) {
            memcpy(pat, k_c80_imm[i].exp, k_c80_imm[i].n);
            put32(pat + k_c80_imm[i].off, (uint32_t)(k_c80_imm[i].is_total ? g_c80_total : g_cfg_c80_n));
            c_ok = sp_undo_patch_masked(g_va.gfx.va_b80_cimm[i], k_c80_imm[i].exp, NULL, pat, k_c80_imm[i].n, "gfx.c80_imm");
        }
        for (i = 0; i < 2 && c_ok; i++) {
            memcpy(pat, k_c80_stat[i].exp, 10u);
            put32(pat + 6, (uint32_t)(k_c80_stat[i].is_split ? g_c80_stat2 : g_c80_stat1));
            c_ok = sp_undo_patch_masked(g_va.gfx.va_b80_cstat[i], k_c80_stat[i].exp, NULL, pat, 10u, "gfx.c80_stat");
        }
        if (c_ok) {
            g_c80_fade_ret = g_va.gfx.va_b80_cfade + 6u;
            c_ok = sp_undo_patch_jmp(g_va.gfx.va_b80_cfade, k_exp_cfade, NULL, 6u,
                                     (void *)sp_c80_fade_stub, "gfx.c80_cfade");
        }
        if (c_ok) {
            g_b80_undo_c_end = g_sp_nundo;
            g_c80_active = 1;
        } else {
            SM5_LOGE("pools", "C80 write failed -> rolling back C-channel");
            sp_undo_rollback_to(mark_c);
            VirtualFree(g_c80_buf, 0, MEM_RELEASE);
            g_c80_buf = NULL;
        }
    }

    SM5_LOGI("pools", "B80 armed (slots=%d primn=%d bcap=%d c80=%d[%d/bank] arena=%d)",
             g_cfg_b80_slots, g_cfg_b80_primn, g_cfg_b80_bcap, g_c80_active, g_cfg_c80_n, g_b80_owns_arena);
    return 1;

fail_b80:
    SM5_LOGE("pools", "B80 write failed -> rolling back all B80 patches");
    sp_undo_rollback_to(mark_b);
    g_b80_active     = 0;
    g_b80_owns_arena = 0;
    if (g_b80_slot_buf) { VirtualFree(g_b80_slot_buf, 0, MEM_RELEASE); g_b80_slot_buf = NULL; }
    if (g_c80_buf)      { VirtualFree(g_c80_buf, 0, MEM_RELEASE);      g_c80_buf      = NULL; }
    return 0;
}

/* ============================================================================
 * PART 3: B81 (L3 Shadow Point Pool, L2 Ref Table, CAP Group, MDL, ROWCLAMP)
 * ============================================================================ */
static void    *g_b81_ref_obj[2][SP_B81_REF_MAX];
static uint8_t  g_b81_ref_cull[2][SP_B81_REF_MAX];
static uint8_t  g_b81_pool_buf[SP_B81_POOL_MAX] __attribute__((aligned(16)));
static uint32_t g_b81_model_counts[SP_B81_MODEL_BASES][2][SP_B81_MODEL_SLOTS];
static uintptr_t g_b81_model_scene = 0u;

static int      g_b81_ref_active = 0;
static uint32_t g_b81_ref_cap    = SP_B81_REF_DEF;

static volatile void    *g_b81_pool_ptr     __attribute__((used)) = g_b81_pool_buf;
static volatile uint32_t g_b81_pool_cap_pts __attribute__((used)) = SP_B81_POOL_MAX / 16u;
static uintptr_t         g_b81_l3_cap_ret   __attribute__((used)) = 0u;
static uintptr_t         g_b81_l3_ptr_ret   __attribute__((used)) = 0u;
static uintptr_t         g_b81_cap554_ret   __attribute__((used)) = 0u;
static uintptr_t         g_b81_cap550_ret   __attribute__((used)) = 0u;
static uintptr_t         g_b81_mdl_ret[4]   __attribute__((used)) = { 0, 0, 0, 0 };
static uintptr_t         g_b81_rc_ret       __attribute__((used)) = 0u;

extern void sp_b81_l3_cap_stub(void);
extern void sp_b81_l3_ptr_stub(void);
extern void sp_b81_append_stub(void);
extern void sp_b81_cap554_stub(void);
extern void sp_b81_cap550_stub(void);
extern void sp_b81_mdl0_stub(void);
extern void sp_b81_mdl1_stub(void);
extern void sp_b81_mdl2_stub(void);
extern void sp_b81_mdl3_stub(void);
extern void sp_b81_rowclamp_stub(void);

int __cdecl __attribute__((used, noinline, force_align_arg_pointer))
sp_b81_append_c(void *scene, uint32_t view, void *obj, uint32_t culled)
{
    uint32_t n;
    if (view > 1u || g_b81_ref_cap == 0u || !sm5_is_valid_ptr(scene) || !sm5_is_valid_ptr(obj))
        return 0;

    if (g_cfg_b81_validate && g_va.gfx.dat_copl_ptr) {
        const uint8_t *copl = *(const uint8_t * const *)g_va.gfx.dat_copl_ptr;
        if (sm5_is_valid_ptr(copl)) {
            uint32_t cnt = *(const uint32_t *)(copl + 0x2Cu);
            if (cnt != 0u && *(const uint32_t *)((const uint8_t *)obj + 0x150u) > cnt)
                return 0;
        }
    }

    n = *(volatile uint32_t *)((uint8_t *)scene + SM5_OFF_SCENE_REF_COUNT + view * 4u);
    if (n >= g_b81_ref_cap)
        return 0;

    g_b81_ref_obj[view][n]  = obj;
    g_b81_ref_cull[view][n] = (uint8_t)(culled & 0xFFu);
    *(volatile uint32_t *)((uint8_t *)scene + SM5_OFF_SCENE_REF_COUNT + view * 4u) = n + 1u;
    if ((int)(n + 1u) > g_stat_ref_peak)
        g_stat_ref_peak = (int)(n + 1u);
    return 1;
}

void __cdecl __attribute__((used, noinline, force_align_arg_pointer))
sp_b81_model_inc_c(uintptr_t coord, uint32_t index, uint32_t group)
{
    uintptr_t scene = g_va.gfx.dat_scene_ptr
                    ? *(const volatile uintptr_t *)g_va.gfx.dat_scene_ptr : 0u;
    uint32_t delta, k, sidx;

    if (scene != g_b81_model_scene) {
        memset(g_b81_model_counts, 0, sizeof(g_b81_model_counts));
        g_b81_model_scene = scene;
    }
    if (!sm5_is_user_ptr(scene) || coord < scene)
        return;
    delta = (uint32_t)(coord - scene);
    if ((delta % SP_B81_COORD_STRIDE) != 0u)
        return;
    k = delta / SP_B81_COORD_STRIDE;
    if (k >= SP_B81_MODEL_BASES)
        return;
    group &= 1u;
    sidx = index + (group ? 64u : 0u);
    if (sidx < SP_B81_MODEL_SLOTS)
        g_b81_model_counts[k][group][sidx]++;
}

/* Cold-path MDL stub: fast inline path touches 0 XMM; cold overflow branch saves XMM0..7. */
#define SP_B81_MDL_ASM(n, group, off, limit) \
__asm__( \
".text\n" \
".globl _sp_b81_mdl" #n "_stub\n" \
"_sp_b81_mdl" #n "_stub:\n" \
"    cmp  edx, " #limit "\n" \
"    jae  .Lsp_mdl" #n "_slow\n" \
"    add  dword ptr [eax+edx*4+" #off "], 1\n" \
"    jmp  dword ptr [_g_b81_mdl_ret + " #n "*4]\n" \
".Lsp_mdl" #n "_slow:\n" \
"    pushfd\n" \
"    pushad\n" \
    SM5_ASM_SAVE_XMM \
"    push " #group "\n" \
"    push edx\n" \
"    push eax\n" \
"    call _sp_b81_model_inc_c\n" \
"    add  esp, 12\n" \
    SM5_ASM_RESTORE_XMM \
"    popad\n" \
"    popfd\n" \
"    jmp  dword ptr [_g_b81_mdl_ret + " #n "*4]\n" \
);

SP_B81_MDL_ASM(0, 0, 0x14,  128)
SP_B81_MDL_ASM(1, 1, 0x114, 64)
SP_B81_MDL_ASM(2, 0, 0x14,  128)
SP_B81_MDL_ASM(3, 1, 0x114, 64)

__asm__(
".text\n"

".globl _sp_b81_l3_cap_stub\n"
"_sp_b81_l3_cap_stub:\n"
"    push eax\n"
"    mov  eax, dword ptr [_g_b81_pool_cap_pts]\n"
"    mov  dword ptr [ecx+0x5BC], eax\n"
"    pop  eax\n"
"    jmp  dword ptr [_g_b81_l3_cap_ret]\n"

".globl _sp_b81_l3_ptr_stub\n"
"_sp_b81_l3_ptr_stub:\n"
"    push eax\n"
"    mov  eax, dword ptr [_g_b81_pool_ptr]\n"
"    mov  dword ptr [ecx+0x5B4], eax\n"
"    pop  eax\n"
"    jmp  dword ptr [_g_b81_l3_ptr_ret]\n"

/* 0x496230: esi=scene, edi=view, [esp+4]=obj, [esp+8]=culled, ret 8; 0 live XMM */
".globl _sp_b81_append_stub\n"
"_sp_b81_append_stub:\n"
"    push ebx\n"
"    push esi\n"
"    push edi\n"
"    push dword ptr [esp+20]\n"
"    push dword ptr [esp+20]\n"
"    push edi\n"
"    push esi\n"
"    call _sp_b81_append_c\n"
"    add  esp, 16\n"
"    pop  edi\n"
"    pop  esi\n"
"    pop  ebx\n"
"    ret  8\n"

/* 0x490CF3 / 0x490CF9: pure GPR, xmm0/xmm1 live -> 0 XMM touched */
".globl _sp_b81_cap554_stub\n"
"_sp_b81_cap554_stub:\n"
"    pushad\n"
"    mov  eax, dword ptr [edi+0x2B560]\n"
"    cmp  eax, 0x4C0\n"
"    mov  eax, 2560\n"
"    je   1f\n"
"    mov  eax, 1280\n"
"1:\n"
"    mov  dword ptr [edi+0x2B554], eax\n"
"    popad\n"
"    jmp  dword ptr [_g_b81_cap554_ret]\n"

".globl _sp_b81_cap550_stub\n"
"_sp_b81_cap550_stub:\n"
"    pushad\n"
"    mov  eax, dword ptr [edi+0x2B560]\n"
"    cmp  eax, 0x4C0\n"
"    mov  eax, 2560\n"
"    je   1f\n"
"    mov  eax, 1280\n"
"1:\n"
"    mov  dword ptr [edi+0x2B550], eax\n"
"    popad\n"
"    jmp  dword ptr [_g_b81_cap550_ret]\n"

/* 0x48D70F (5B): clamp BindIndexStep11 row index ebp to [0, n_row_count-1] */
".globl _sp_b81_rowclamp_stub\n"
"_sp_b81_rowclamp_stub:\n"
"    push ebp\n"
"    mov  ebp, dword ptr [esp+0x14]\n"
"    cmp  ebp, dword ptr [ebx+0x0C]\n"
"    jb   1f\n"
"    mov  ebp, dword ptr [ebx+0x0C]\n"
"    test ebp, ebp\n"
"    jz   1f\n"
"    sub  ebp, 1\n"
"    add  dword ptr [_g_stat_row_clamped], 1\n"
"1:\n"
"    jmp  dword ptr [_g_b81_rc_ret]\n"
);

static int install_b81(void)
{
    static const struct { uint8_t exp[10]; uint8_t n; } k_l2[13] = {
        { { 0xC1,0xE2,0x08 }, 3 },
        { { 0x8D,0x04,0x95,0x20,0x75,0x02,0x00 }, 7 },
        { { 0x8B,0x04,0x08 }, 3 },
        { { 0x03,0xD1 }, 2 },
        { { 0x80,0xBC,0x32,0x20,0x7D,0x02,0x00,0x00 }, 8 },
        { { 0xC7,0x04,0x0A,0x00,0x00,0x00,0x00 }, 7 },
        { { 0xC1,0xE2,0x0A }, 3 },
        { { 0x8D,0x84,0x2A,0x20,0x75,0x02,0x00 }, 7 },
        { { 0x68,0x00,0x08,0x00,0x00 }, 5 },
        { { 0x8D,0x96,0x20,0x75,0x02,0x00 }, 6 },
        { { 0xC7,0x87,0x5C,0xB5,0x02,0x00,0x80,0x00,0x00,0x00 }, 10 },
        { { 0xC7,0x87,0x5C,0xB5,0x02,0x00,0x00,0x01,0x00,0x00 }, 10 },
        { { 0x53,0x8B,0x9E,0x5C,0xB5,0x02,0x00 }, 7 },
    };
    static const uint8_t k_l3_cap[6]  = { 0x89,0x91,0xBC,0x05,0x00,0x00 };
    static const uint8_t k_l3_ptr[6]  = { 0x89,0xB1,0xB4,0x05,0x00,0x00 };
    static const uint8_t k_c554[6]    = { 0x89,0x87,0x54,0xB5,0x02,0x00 };
    static const uint8_t k_c550[6]    = { 0x89,0x87,0x50,0xB5,0x02,0x00 };
    static const uint8_t k_c558_0[10] = { 0xC7,0x87,0x58,0xB5,0x02,0x00,0x20,0x00,0x00,0x00 };
    static const uint8_t k_c558_1[10] = { 0xC7,0x87,0x58,0xB5,0x02,0x00,0x40,0x00,0x00,0x00 };
    static const uint8_t k_mdl0[9]    = { 0x83,0x44,0x90,0x14,0x01,0x8D,0x54,0x90,0x14 };
    static const uint8_t k_mdl1[15]   = { 0x83,0x84,0x90,0x14,0x01,0x00,0x00,0x01,0x8D,0x94,0x90,0x14,0x01,0x00,0x00 };
    static const uint8_t k_rc_exp[5]  = { 0x55,0x8B,0x6C,0x24,0x14 };
    uint32_t ref_cap, field_cap, pool_bytes, arena_cap, need;
    int cap_ok = 0, mdl_ok = 0, rc_ok = 0, i;

    g_b81_ref_active = 0;
    if (!g_cfg_b81_on)
        return 0;

    ref_cap   = (uint32_t)g_cfg_b81_refcap;
    field_cap = (uint32_t)g_cfg_b81_reffield;
    if (ref_cap < 1024u) ref_cap = 1024u;
    if (ref_cap > SP_B81_REF_MAX) ref_cap = SP_B81_REF_MAX;
    if (field_cap < 1024u) field_cap = 1024u;
    if (field_cap > SP_B81_REF_MAX) field_cap = SP_B81_REF_MAX;
    g_b81_ref_cap = ref_cap;

    arena_cap = (uint32_t)(g_cfg_b80_primn > g_cfg_b80_slots ? g_cfg_b80_primn : g_cfg_b80_slots);
    need = (uint32_t)g_cfg_b80_bcap + 2560u + 2560u + 1280u + field_cap + 10240u;

    /* 1) L3 Shadow Point Pool + L2 Object Reference Table */
    if (g_cfg_b81_ref_on) {
        if (g_cfg_poolswap < 2 || !g_b80_active || arena_cap < need) {
            SM5_LOGW("pools", "B81 L2/L3 skipped: poolswap=%d b80=%d arena=%u need=%u",
                     g_cfg_poolswap, g_b80_active, arena_cap, need);
        } else {
            int l2_ok = 1;
            pool_bytes = (uint32_t)g_cfg_b81_pool_kb * 1024u;
            if (pool_bytes < 24u * 16u * ref_cap) pool_bytes = 24u * 16u * ref_cap;
            if (pool_bytes > SP_B81_POOL_MAX) pool_bytes = SP_B81_POOL_MAX;
            pool_bytes &= ~15u;
            g_b81_pool_cap_pts = pool_bytes / 16u;
            g_b81_pool_ptr     = g_b81_pool_buf;

            if (g_va.gfx.va_b81_l3_cap && g_va.gfx.va_b81_l3_ptr &&
                sm5_hook_verify_masked(g_va.gfx.va_b81_l3_cap, k_l3_cap, NULL, 6u) &&
                sm5_hook_verify_masked(g_va.gfx.va_b81_l3_ptr, k_l3_ptr, NULL, 6u)) {
                for (i = 0; i < 13; i++) {
                    if (!g_va.gfx.va_b81_l2[i] ||
                        !sm5_hook_verify_masked(g_va.gfx.va_b81_l2[i], k_l2[i].exp, NULL, k_l2[i].n)) {
                        l2_ok = 0;
                        break;
                    }
                }
                if (l2_ok) {
                    int mark = g_sp_nundo;
                    uint32_t bo = (uint32_t)(uintptr_t)&g_b81_ref_obj[0][0];
                    uint32_t bc = (uint32_t)(uintptr_t)&g_b81_ref_cull[0][0];
                    uint32_t clear_bytes = 2u * SP_B81_REF_MAX * 4u;
                    uint8_t p[10];
                    int ok = 1;

                    g_b81_l3_cap_ret = g_va.gfx.va_b81_l3_cap + 6u;
                    g_b81_l3_ptr_ret = g_va.gfx.va_b81_l3_ptr + 6u;
                    ok = ok && sp_undo_patch_jmp(g_va.gfx.va_b81_l3_cap, k_l3_cap, NULL, 6u, (void *)sp_b81_l3_cap_stub, "gfx.b81_l3_cap");
                    ok = ok && sp_undo_patch_jmp(g_va.gfx.va_b81_l3_ptr, k_l3_ptr, NULL, 6u, (void *)sp_b81_l3_ptr_stub, "gfx.b81_l3_ptr");

                    for (i = 0; i < 12 && ok; i++) {
                        memcpy(p, k_l2[i].exp, k_l2[i].n);
                        switch (i) {
                        case 0: case 6: p[2] = 0x0Du; break;
                        case 1: case 7: p[0] = 0x8Du; p[1] = 0x04u; p[2] = 0x95u; put32(p + 3, bo); break;
                        case 2:         p[0] = 0x8Bu; p[1] = 0x00u; p[2] = 0x90u; break;
                        case 3:         p[0] = 0x90u; p[1] = 0x90u; break;
                        case 4:         put32(p + 3, bc); break;
                        case 5:         p[0] = 0xC7u; p[1] = 0x02u; memset(p + 2, 0, 4u); p[6] = 0x90u; break;
                        case 8:         p[0] = 0x68u; put32(p + 1, clear_bytes); break;
                        case 9:         p[0] = 0x8Du; p[1] = 0x15u; put32(p + 2, bo); break;
                        case 10: case 11: put32(p + 6, field_cap); break;
                        default: break;
                        }
                        ok = sp_undo_patch_masked(g_va.gfx.va_b81_l2[i], k_l2[i].exp, NULL, p, k_l2[i].n, "gfx.b81_l2");
                    }
                    if (ok && sp_undo_patch_jmp(g_va.gfx.va_b81_l2[12], k_l2[12].exp, NULL, 7u,
                                                (void *)sp_b81_append_stub, "gfx.b81_l2_append")) {
                        g_b81_ref_active = 1;
                    } else {
                        SM5_LOGE("pools", "B81 L2/L3 write failed -> rolling back");
                        sp_undo_rollback_to(mark);
                    }
                }
            }
        }
    }

    /* 2) Per-view CAP Group (2B550/2B554/2B558) */
    if (g_cfg_b81_capgrp && g_cfg_poolswap >= 2 && g_b80_active &&
        g_va.gfx.va_b81_cap554 && g_va.gfx.va_b81_cap550 &&
        g_va.gfx.va_b81_cap558[0] && g_va.gfx.va_b81_cap558[1]) {
        if (sm5_hook_verify_masked(g_va.gfx.va_b81_cap554, k_c554, NULL, 6u) &&
            sm5_hook_verify_masked(g_va.gfx.va_b81_cap550, k_c550, NULL, 6u) &&
            sm5_hook_verify_masked(g_va.gfx.va_b81_cap558[0], k_c558_0, NULL, 10u) &&
            sm5_hook_verify_masked(g_va.gfx.va_b81_cap558[1], k_c558_1, NULL, 10u)) {
            int mark = g_sp_nundo;
            uint8_t p[10];
            int ok = 1;
            g_b81_cap554_ret = g_va.gfx.va_b81_cap554 + 6u;
            g_b81_cap550_ret = g_va.gfx.va_b81_cap550 + 6u;
            ok = ok && sp_undo_patch_jmp(g_va.gfx.va_b81_cap554, k_c554, NULL, 6u, (void *)sp_b81_cap554_stub, "gfx.b81_cap554");
            ok = ok && sp_undo_patch_jmp(g_va.gfx.va_b81_cap550, k_c550, NULL, 6u, (void *)sp_b81_cap550_stub, "gfx.b81_cap550");
            memcpy(p, k_c558_0, 10u); put32(p + 6, 640u);
            ok = ok && sp_undo_patch_masked(g_va.gfx.va_b81_cap558[0], k_c558_0, NULL, p, 10u, "gfx.b81_cap558_s");
            memcpy(p, k_c558_1, 10u); put32(p + 6, 1280u);
            ok = ok && sp_undo_patch_masked(g_va.gfx.va_b81_cap558[1], k_c558_1, NULL, p, 10u, "gfx.b81_cap558_n");
            if (ok) cap_ok = 1;
            else    sp_undo_rollback_to(mark);
        }
    }

    /* 3) Per-model shadow counters (4 sites) */
    if (g_cfg_b81_model) {
        void *stubs[4] = { (void *)sp_b81_mdl0_stub, (void *)sp_b81_mdl1_stub,
                           (void *)sp_b81_mdl2_stub, (void *)sp_b81_mdl3_stub };
        int all_ok = 1;
        for (i = 0; i < 4; i++) {
            size_t len = (i & 1) ? 15u : 9u;
            if (!g_va.gfx.va_b81_mdl[i] ||
                !sm5_hook_verify_masked(g_va.gfx.va_b81_mdl[i], (i & 1) ? k_mdl1 : k_mdl0, NULL, len))
                all_ok = 0;
        }
        if (all_ok) {
            int mark = g_sp_nundo;
            int ok = 1;
            for (i = 0; i < 4 && ok; i++) {
                size_t len = (i & 1) ? 15u : 9u;
                g_b81_mdl_ret[i] = g_va.gfx.va_b81_mdl[i] + len;
                ok = sp_undo_patch_jmp(g_va.gfx.va_b81_mdl[i], (i & 1) ? k_mdl1 : k_mdl0, NULL, len, stubs[i], "gfx.b81_mdl");
            }
            if (ok) mdl_ok = 1;
            else    sp_undo_rollback_to(mark);
        }
    }

    /* 4) BindIndexStep11 row-index clamp */
    if (g_cfg_b81_rowclamp && g_va.gfx.va_b81_rowclamp) {
        g_b81_rc_ret = g_va.gfx.va_b81_rowclamp + 5u;
        rc_ok = sp_undo_patch_jmp(g_va.gfx.va_b81_rowclamp, k_rc_exp, NULL, 5u, (void *)sp_b81_rowclamp_stub, "gfx.b81_rowclamp");
    }

    SM5_LOGI("pools", "B81 armed (ref=%d[cap=%u] capgrp=%d model=%d rowclamp=%d)",
             g_b81_ref_active, g_b81_ref_cap, cap_ok, mdl_ok, rc_ok);
    return (g_b81_ref_active || cap_ok || mdl_ok || rc_ok) ? 1 : 0;
}

/* ============================================================================
 * PART 4: B82 (700/200 Visible-Chain Object Pools -> DLL, 20x)
 * ============================================================================ */
typedef struct sp_b82_rec_s {
    void    *comp;
    uint8_t *pool700;
    uint8_t *pool200;
    int      ready700;
    int      ready200;
    int      dtor700;
    int      dtor200;
} sp_b82_rec_t;

typedef void (__stdcall *sp_vec_ctor_fn)(void *, uint32_t, int, void *, void *);
typedef void (__stdcall *sp_vec_dtor_fn)(void *, uint32_t, int, void *);

static sp_b82_rec_t   g_b82_rec[SP_B82_MAX_REC];
static volatile LONG  g_b82_lock = 0;
static void          *g_b82_ctor700_comp = NULL;
static sp_vec_ctor_fn g_b82_vec_ctor = NULL;
static sp_vec_dtor_fn g_b82_vec_dtor = NULL;

static void b82_lock(void)
{
    while (InterlockedCompareExchange(&g_b82_lock, 1, 0) != 0)
        Sleep(0);
}
static void b82_unlock(void) { InterlockedExchange(&g_b82_lock, 0); }

static size_t b82_pool_bytes(void)
{
    return (size_t)g_cfg_b82_n700 * SM5_STRIDE_POOL700 +
           (size_t)g_cfg_b82_n200 * SM5_STRIDE_POOL200;
}

/* Pure-integer target("no-sse,fpmath=387") lookups: 0 XMM instructions, 0 ns overhead! */
void * __cdecl __attribute__((noinline, used, target("no-sse,fpmath=387"))) sp_b82_flags700_c(void *comp)
{
    int i;
    for (i = 0; i < SP_B82_MAX_REC; i++)
        if (g_b82_rec[i].comp == comp && g_b82_rec[i].ready700)
            return g_b82_rec[i].pool700 + SM5_OFF_POOL700_FLAGS;
    return (uint8_t *)comp + SM5_OFF_COMP_POOL700_FLAGS;
}

void * __cdecl __attribute__((noinline, used, target("no-sse,fpmath=387"))) sp_b82_flags200_c(void *comp)
{
    int i;
    for (i = 0; i < SP_B82_MAX_REC; i++)
        if (g_b82_rec[i].comp == comp && g_b82_rec[i].ready200)
            return g_b82_rec[i].pool200 + SM5_OFF_POOL200_FLAGS;
    return (uint8_t *)comp + SM5_OFF_COMP_POOL200_FLAGS;
}

void * __cdecl __attribute__((noinline, used, target("no-sse,fpmath=387"))) sp_b82_base700_c(void *comp)
{
    int i;
    for (i = 0; i < SP_B82_MAX_REC; i++)
        if (g_b82_rec[i].comp == comp && g_b82_rec[i].ready700)
            return g_b82_rec[i].pool700;
    return (uint8_t *)comp + SM5_OFF_COMP_POOL700;
}

void * __cdecl __attribute__((noinline, used, target("no-sse,fpmath=387"))) sp_b82_base200_c(void *comp)
{
    int i;
    for (i = 0; i < SP_B82_MAX_REC; i++)
        if (g_b82_rec[i].comp == comp && g_b82_rec[i].ready200)
            return g_b82_rec[i].pool200;
    return (uint8_t *)comp + SM5_OFF_COMP_POOL200;
}

void * __cdecl __attribute__((noinline, used, target("no-sse,fpmath=387"))) sp_b82_base200_8c_c(void *comp)
{
    int i;
    for (i = 0; i < SP_B82_MAX_REC; i++)
        if (g_b82_rec[i].comp == comp && g_b82_rec[i].ready200)
            return g_b82_rec[i].pool200 + SM5_OFF_POOL200_RESET;
    return (uint8_t *)comp + SM5_OFF_COMP_POOL200_RESET;
}

int __cdecl __attribute__((noinline, used, target("no-sse,fpmath=387"))) sp_b82_count700_c(void *comp)
{
    int i;
    for (i = 0; i < SP_B82_MAX_REC; i++)
        if (g_b82_rec[i].comp == comp && g_b82_rec[i].ready700)
            return g_cfg_b82_n700;
    return 700;
}

int __cdecl __attribute__((noinline, used, target("no-sse,fpmath=387"))) sp_b82_count200_c(void *comp)
{
    int i;
    for (i = 0; i < SP_B82_MAX_REC; i++)
        if (g_b82_rec[i].comp == comp && g_b82_rec[i].ready200)
            return g_cfg_b82_n200;
    return 200;
}

void * __cdecl __attribute__((noinline, used, target("no-sse,fpmath=387"))) sp_b82_map700_c(uint32_t idx, void *comp)
{
    return (uint8_t *)sp_b82_base700_c(comp) + (size_t)idx * SM5_STRIDE_POOL700;
}

void * __cdecl __attribute__((noinline, used, target("no-sse,fpmath=387"))) sp_b82_map200_c(uint32_t idx, void *comp)
{
    return (uint8_t *)sp_b82_base200_c(comp) + (size_t)idx * SM5_STRIDE_POOL200;
}

extern void sp_b82_flags700_ecx(void);
extern void sp_b82_flags200_ecx(void);
extern void sp_b82_step700(void);
extern void sp_b82_step200(void);
extern void sp_b82_ptr700_eax(void);
extern void sp_b82_ptr700_edi(void);
extern void sp_b82_ptr200_eax(void);
extern void sp_b82_ptr200_edi(void);
extern void sp_b82_rst700_esi_edi_ebp(void);
extern void sp_b82_rst700_edi_esi_ebp(void);
extern void sp_b82_rst700_ebp_esi_edi(void);
extern void sp_b82_rst700_ebx_esi_edi(void);
extern void sp_b82_rst200_esi_edi_ebp(void);
extern void sp_b82_rst200_ebx_esi_ebx(void);
extern void sp_b82_b200_8c_edi(void);
extern void sp_b82_b200_8c_ebp(void);
extern void sp_b82_c200_edi(void);
extern void sp_b82_c200_ebp(void);

__asm__(
".text\n"
".globl _sp_b82_flags700_ecx\n"
"_sp_b82_flags700_ecx:\n"
"    push edx\n push eax\n push edx\n call _sp_b82_flags700_c\n add esp, 4\n mov ecx, eax\n pop eax\n pop edx\n ret\n"

".globl _sp_b82_flags200_ecx\n"
"_sp_b82_flags200_ecx:\n"
"    push edx\n push eax\n push edx\n call _sp_b82_flags200_c\n add esp, 4\n mov ecx, eax\n pop eax\n pop edx\n ret\n"

".globl _sp_b82_step700\n"
"_sp_b82_step700:\n"
"    add ecx, 0x574\n push ebx\n push edx\n push eax\n push ecx\n push edx\n call _sp_b82_count700_c\n add esp, 4\n mov ebx, eax\n pop ecx\n pop eax\n pop edx\n cmp eax, ebx\n pop ebx\n ret\n"

".globl _sp_b82_step200\n"
"_sp_b82_step200:\n"
"    add ecx, 0xC0\n push ebx\n push edx\n push eax\n push ecx\n push edx\n call _sp_b82_count200_c\n add esp, 4\n mov ebx, eax\n pop ecx\n pop eax\n pop edx\n cmp eax, ebx\n pop ebx\n ret\n"

".globl _sp_b82_ptr700_eax\n"
"_sp_b82_ptr700_eax:\n"
"    push edx\n push eax\n push edx\n push eax\n call _sp_b82_map700_c\n add esp, 8\n pop ecx\n pop edx\n ret\n"

".globl _sp_b82_ptr700_edi\n"
"_sp_b82_ptr700_edi:\n"
"    push edx\n push eax\n push edx\n push eax\n call _sp_b82_map700_c\n add esp, 8\n mov edi, eax\n pop ecx\n pop edx\n ret\n"

".globl _sp_b82_ptr200_eax\n"
"_sp_b82_ptr200_eax:\n"
"    push edx\n push eax\n push edx\n push eax\n call _sp_b82_map200_c\n add esp, 8\n pop ecx\n pop edx\n ret\n"

".globl _sp_b82_ptr200_edi\n"
"_sp_b82_ptr200_edi:\n"
"    push edx\n push eax\n push edx\n push eax\n call _sp_b82_map200_c\n add esp, 8\n mov edi, eax\n pop ecx\n pop edx\n ret\n"

".globl _sp_b82_rst700_esi_edi_ebp\n"
"_sp_b82_rst700_esi_edi_ebp:\n"
"    push esi\n call _sp_b82_base700_c\n add esp, 4\n mov edi, eax\n push esi\n call _sp_b82_count700_c\n add esp, 4\n mov ebp, eax\n ret\n"

".globl _sp_b82_rst700_edi_esi_ebp\n"
"_sp_b82_rst700_edi_esi_ebp:\n"
"    push edi\n call _sp_b82_base700_c\n add esp, 4\n mov esi, eax\n push edi\n call _sp_b82_count700_c\n add esp, 4\n mov ebp, eax\n ret\n"

".globl _sp_b82_rst700_ebp_esi_edi\n"
"_sp_b82_rst700_ebp_esi_edi:\n"
"    push ebp\n call _sp_b82_base700_c\n add esp, 4\n mov esi, eax\n push ebp\n call _sp_b82_count700_c\n add esp, 4\n mov edi, eax\n ret\n"

".globl _sp_b82_rst700_ebx_esi_edi\n"
"_sp_b82_rst700_ebx_esi_edi:\n"
"    push ebx\n call _sp_b82_base700_c\n add esp, 4\n mov esi, eax\n push ebx\n call _sp_b82_count700_c\n add esp, 4\n mov edi, eax\n ret\n"

".globl _sp_b82_rst200_esi_edi_ebp\n"
"_sp_b82_rst200_esi_edi_ebp:\n"
"    push esi\n call _sp_b82_base200_c\n add esp, 4\n mov edi, eax\n push esi\n call _sp_b82_count200_c\n add esp, 4\n mov ebp, eax\n ret\n"

".globl _sp_b82_rst200_ebx_esi_ebx\n"
"_sp_b82_rst200_ebx_esi_ebx:\n"
"    push ebx\n call _sp_b82_base200_8c_c\n add esp, 4\n mov esi, eax\n push ebx\n call _sp_b82_count200_c\n add esp, 4\n mov ebx, eax\n ret\n"

".globl _sp_b82_b200_8c_edi\n"
"_sp_b82_b200_8c_edi:\n"
"    push edi\n call _sp_b82_base200_8c_c\n add esp, 4\n mov esi, eax\n ret\n"

".globl _sp_b82_b200_8c_ebp\n"
"_sp_b82_b200_8c_ebp:\n"
"    push ebp\n call _sp_b82_base200_8c_c\n add esp, 4\n mov esi, eax\n ret\n"

".globl _sp_b82_c200_edi\n"
"_sp_b82_c200_edi:\n"
"    push edi\n call _sp_b82_count200_c\n add esp, 4\n mov dword ptr [esp+0x10], eax\n ret\n"

".globl _sp_b82_c200_ebp\n"
"_sp_b82_c200_ebp:\n"
"    push ebp\n call _sp_b82_count200_c\n add esp, 4\n mov dword ptr [esp+0x18], eax\n ret\n"
);

static void *b82_live_comp(int which)
{
    uintptr_t slot = which ? g_va.gfx.dat_iface_act_mgr_ptr : g_va.gfx.dat_action_mgr_ptr;
    uintptr_t mgr;
    if (!slot)
        return NULL;
    mgr = *(const volatile uintptr_t *)slot;
    if (!sm5_is_user_ptr(mgr))
        return NULL;
    return *(void * const *)(mgr + 0x0Cu);
}

static sp_b82_rec_t *b82_rec_get(void *comp)
{
    int i;
    if (!comp) return NULL;
    for (i = 0; i < SP_B82_MAX_REC; i++)
        if (g_b82_rec[i].comp == comp)
            return &g_b82_rec[i];
    return NULL;
}

static sp_b82_rec_t *b82_rec_alloc(void *comp)
{
    sp_b82_rec_t *r;
    int i, victim = -1;
    void *live0, *live1;

    if (!comp) return NULL;
    b82_lock();
    for (i = 0; i < SP_B82_MAX_REC; i++) {
        if (g_b82_rec[i].comp == comp) {
            b82_unlock();
            return &g_b82_rec[i];
        }
    }
    for (i = 0; i < SP_B82_MAX_REC; i++) {
        if (!g_b82_rec[i].comp) { victim = i; break; }
    }
    live0 = b82_live_comp(0);
    live1 = b82_live_comp(1);
    if (victim < 0) {
        for (i = 0; i < SP_B82_MAX_REC; i++) {
            sp_b82_rec_t *c = &g_b82_rec[i];
            if (c->comp && c->comp != live0 && c->comp != live1 &&
                (!c->ready700 || c->dtor700) && (!c->ready200 || c->dtor200)) {
                victim = i;
                break;
            }
        }
    }
    if (victim < 0) { b82_unlock(); return NULL; }

    r = &g_b82_rec[victim];
    if (!r->pool700) {
        void *p = VirtualAlloc(NULL, b82_pool_bytes(), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!p) { b82_unlock(); return NULL; }
        r->pool700 = (uint8_t *)p;
        r->pool200 = r->pool700 + (size_t)g_cfg_b82_n700 * SM5_STRIDE_POOL700;
    }
    r->ready700 = 0; r->ready200 = 0;
    r->dtor700  = 0; r->dtor200  = 0;
    r->comp     = comp;
    b82_unlock();
    return r;
}

static void __stdcall __attribute__((force_align_arg_pointer))
b82_ctor700(void *base, uint32_t stride, int count, void *ctor, void *ctor2)
{
    sp_b82_rec_t *r = NULL;
    poolswap_ensure();
    if (base && stride == SM5_STRIDE_POOL700 && count == 700) {
        r = b82_rec_alloc((uint8_t *)base - SM5_OFF_COMP_POOL700);
        if (r) {
            r->ready700 = 0; r->ready200 = 0;
            r->dtor700  = 0; r->dtor200  = 0;
            g_b82_vec_ctor(r->pool700, SM5_STRIDE_POOL700, g_cfg_b82_n700, ctor, ctor2);
            r->ready700 = 1;
        }
    }
    g_b82_ctor700_comp = r ? ((uint8_t *)base - SM5_OFF_COMP_POOL700) : NULL;
    if (!r)
        g_b82_vec_ctor(base, stride, count, ctor, ctor2);
}

static void __stdcall __attribute__((force_align_arg_pointer))
b82_ctor200(void *base, uint32_t stride, int count, void *ctor, void *ctor2)
{
    sp_b82_rec_t *r = NULL;
    if (base && stride == SM5_STRIDE_POOL200 && count == 200) {
        void *comp = (uint8_t *)base - SM5_OFF_COMP_POOL200;
        void *sig  = g_b82_ctor700_comp;
        g_b82_ctor700_comp = NULL;
        if (sig == comp) {
            r = b82_rec_get(comp);
            if (r && r->ready700 && !r->dtor700) {
                g_b82_vec_ctor(r->pool200, SM5_STRIDE_POOL200, g_cfg_b82_n200, ctor, ctor2);
                r->ready200 = 1;
                r->dtor200  = 0;
            } else {
                r = NULL;
            }
        }
    }
    if (!r)
        g_b82_vec_ctor(base, stride, count, ctor, ctor2);
}

static void __stdcall __attribute__((force_align_arg_pointer))
b82_dtor700(void *base, uint32_t stride, int count, void *dtor)
{
    sp_b82_rec_t *r = NULL;
    if (base && stride == SM5_STRIDE_POOL700 && count == 700) {
        void *comp = (uint8_t *)base - SM5_OFF_COMP_POOL700;
        if (g_b82_ctor700_comp == comp) g_b82_ctor700_comp = NULL;
        r = b82_rec_get(comp);
        if (r && r->ready700) {
            if (!r->dtor700) {
                g_b82_vec_dtor(r->pool700, SM5_STRIDE_POOL700, g_cfg_b82_n700, dtor);
                r->dtor700 = 1;
            }
        } else {
            r = NULL;
        }
    }
    if (!r)
        g_b82_vec_dtor(base, stride, count, dtor);
}

static void __stdcall __attribute__((force_align_arg_pointer))
b82_dtor200(void *base, uint32_t stride, int count, void *dtor)
{
    sp_b82_rec_t *r = NULL;
    if (base && stride == SM5_STRIDE_POOL200 && count == 200) {
        void *comp = (uint8_t *)base - SM5_OFF_COMP_POOL200;
        if (g_b82_ctor700_comp == comp) g_b82_ctor700_comp = NULL;
        r = b82_rec_get(comp);
        if (r && r->ready200) {
            if (!r->dtor200) {
                g_b82_vec_dtor(r->pool200, SM5_STRIDE_POOL200, g_cfg_b82_n200, dtor);
                r->dtor200 = 1;
            }
        } else {
            r = NULL;
        }
    }
    if (!r)
        g_b82_vec_dtor(base, stride, count, dtor);
}

static void b82_try_adopt(void *comp)
{
    uint8_t *c = (uint8_t *)comp;
    sp_b82_rec_t *r;
    uintptr_t caddr;
    int i;

    if (!sm5_is_valid_ptr(comp) || b82_rec_get(comp))
        return;
    if (!g_va.gfx.vft_cloth_model_obj || !g_va.gfx.vft_model_obj ||
        !g_va.gfx.fn_cloth_ctor || !g_va.gfx.fn_cloth_dtor ||
        !g_va.gfx.fn_model_ctor || !g_va.gfx.fn_model_dtor)
        return;
    if (!sm5_is_readable(comp, SM5_SIZE_COMP_STRUCT))
        return;
    if (*(const volatile uintptr_t *)(c + SM5_OFF_COMP_POOL700 + 0x30u) != g_va.gfx.vft_cloth_model_obj ||
        *(const volatile uintptr_t *)(c + SM5_OFF_COMP_POOL200 + 0x80u) != g_va.gfx.vft_model_obj)
        return;

    for (i = 0; i < 700; i++)
        if (c[SM5_OFF_COMP_POOL700_FLAGS + (size_t)i * SM5_STRIDE_POOL700] & 1u)
            return;
    for (i = 0; i < 200; i++)
        if (c[SM5_OFF_COMP_POOL200_FLAGS + (size_t)i * SM5_STRIDE_POOL200] & 1u)
            return;

    caddr = (uintptr_t)comp;
    {
        uintptr_t h0 = *(const volatile uintptr_t *)(c + 0xF7F78u);
        uintptr_t h1 = *(const volatile uintptr_t *)(c + 0xF8CB0u);
        uintptr_t h2 = *(const volatile uintptr_t *)(c + 0xF94B0u);
        if ((h0 >= caddr + 0x48u && h0 < caddr + 0xF7F78u) ||
            (h1 >= caddr + 0x48u && h1 < caddr + 0xF7F78u) ||
            (h2 >= caddr + 0x48u && h2 < caddr + 0xF7F78u))
            return;
    }

    r = b82_rec_alloc(comp);
    if (!r) return;
    memcpy(r->pool700, c + SM5_OFF_COMP_POOL700, 700u * SM5_STRIDE_POOL700);
    memcpy(r->pool200, c + SM5_OFF_COMP_POOL200, 200u * SM5_STRIDE_POOL200);
    if (g_cfg_b82_n700 > 700)
        g_b82_vec_ctor(r->pool700 + 700u * SM5_STRIDE_POOL700, SM5_STRIDE_POOL700,
                       g_cfg_b82_n700 - 700, (void *)g_va.gfx.fn_cloth_ctor, (void *)g_va.gfx.fn_cloth_dtor);
    if (g_cfg_b82_n200 > 200)
        g_b82_vec_ctor(r->pool200 + 200u * SM5_STRIDE_POOL200, SM5_STRIDE_POOL200,
                       g_cfg_b82_n200 - 200, (void *)g_va.gfx.fn_model_ctor, (void *)g_va.gfx.fn_model_dtor);
    r->ready700 = 1; r->ready200 = 1;
    r->dtor700  = 0; r->dtor200  = 0;
}

static void *g_b82_slots[18];

static int install_b82(void)
{
    static const struct { uint8_t exp[16]; uint8_t n; int8_t slot_idx; } k_fix[26] = {
        { { 0x8D,0x8A,0xAC,0x05,0x00,0x00 }, 6, 0 },
        { { 0x81,0xC1,0x74,0x05,0x00,0x00 }, 6, 2 },
        { { 0x3D,0xBC,0x02,0x00,0x00 },       5, -1 },
        { { 0x69,0xC0,0x74,0x05,0x00,0x00,0x8D,0x44,0x10,0x48 }, 10, 4 },
        { { 0x8D,0x8A,0xAC,0x05,0x00,0x00 }, 6, 0 },
        { { 0x81,0xC1,0x74,0x05,0x00,0x00 }, 6, 2 },
        { { 0x3D,0xBC,0x02,0x00,0x00 },       5, -1 },
        { { 0x69,0xC0,0x74,0x05,0x00,0x00,0x8D,0x7C,0x10,0x48 }, 10, 5 },
        { { 0x8D,0x8A,0x2C,0xEA,0x0E,0x00 }, 6, 1 },
        { { 0x81,0xC1,0xC0,0x00,0x00,0x00 }, 6, 3 },
        { { 0x3D,0xC8,0x00,0x00,0x00 },       5, -1 },
        { { 0x8D,0x04,0x40,0xC1,0xE0,0x06,0x8D,0x84,0x10,0x78,0xE9,0x0E,0x00 }, 13, 6 },
        { { 0x8D,0x8A,0x2C,0xEA,0x0E,0x00 }, 6, 1 },
        { { 0x81,0xC1,0xC0,0x00,0x00,0x00 }, 6, 3 },
        { { 0x3D,0xC8,0x00,0x00,0x00 },       5, -1 },
        { { 0x8D,0x0C,0x40,0xC1,0xE1,0x06,0x8D,0xBC,0x11,0x78,0xE9,0x0E,0x00 }, 13, 7 },
        { { 0x8D,0x7E,0x48,0xBD,0xBC,0x02,0x00,0x00 }, 8, 8 },
        { { 0x8D,0x77,0x48,0xBD,0xBC,0x02,0x00,0x00 }, 8, 9 },
        { { 0x8D,0x75,0x48,0xBF,0xBC,0x02,0x00,0x00 }, 8, 10 },
        { { 0x8D,0x73,0x48,0xBF,0xBC,0x02,0x00,0x00 }, 8, 11 },
        { { 0x8D,0xBE,0x78,0xE9,0x0E,0x00,0xBD,0xC8,0x00,0x00,0x00 }, 11, 12 },
        { { 0x8D,0xB7,0x04,0xEA,0x0E,0x00 }, 6, 14 },
        { { 0xC7,0x44,0x24,0x0C,0xC8,0x00,0x00,0x00 }, 8, 16 },
        { { 0x8D,0xB5,0x04,0xEA,0x0E,0x00 }, 6, 15 },
        { { 0xC7,0x44,0x24,0x14,0xC8,0x00,0x00,0x00 }, 8, 17 },
        { { 0x8D,0xB3,0x04,0xEA,0x0E,0x00,0xBB,0xC8,0x00,0x00,0x00 }, 11, 13 },
    };
    static const struct { uint8_t exp[5]; uint8_t kind; } k_imm[6] = {
        { { 0x68,0xBC,0x02,0x00,0x00 }, 0 },
        { { 0xBF,0x78,0x05,0x00,0x00 }, 1 },
        { { 0x68,0xBC,0x02,0x00,0x00 }, 0 },
        { { 0x68,0xBC,0x02,0x00,0x00 }, 0 },
        { { 0x68,0xC8,0x00,0x00,0x00 }, 2 },
        { { 0x68,0xC8,0x00,0x00,0x00 }, 2 },
    };
    void *rel_fns[8] = {
        (void *)b82_ctor700, (void *)b82_ctor200,
        (void *)b82_dtor200, (void *)b82_dtor700,
        (void *)b82_dtor700, (void *)b82_dtor200,
        (void *)b82_dtor700, (void *)b82_dtor200
    };
    int i;

    if (!g_cfg_b82_on || g_cfg_poolswap < 2)
        return 0;
    if (!g_va.gfx.fn_vec_ctor || !g_va.gfx.fn_vec_dtor)
        return 0;

    if (g_cfg_b82_n700 < 700) g_cfg_b82_n700 = 700;
    if (g_cfg_b82_n700 > 14000) g_cfg_b82_n700 = 14000;
    if (g_cfg_b82_n200 < 200) g_cfg_b82_n200 = 200;
    if (g_cfg_b82_n200 > 4000) g_cfg_b82_n200 = 4000;

    /* Precheck all 40 sites */
    for (i = 0; i < 26; i++)
        if (!g_va.gfx.va_b82_fix[i] ||
            !sm5_hook_verify_masked(g_va.gfx.va_b82_fix[i], k_fix[i].exp, NULL, k_fix[i].n))
            return 0;
    for (i = 0; i < 6; i++)
        if (!g_va.gfx.va_b82_imm[i] ||
            !sm5_hook_verify_masked(g_va.gfx.va_b82_imm[i], k_imm[i].exp, NULL, 5u))
            return 0;
    for (i = 0; i < 8; i++) {
        uintptr_t expect_tgt = (i < 2) ? g_va.gfx.fn_vec_ctor : g_va.gfx.fn_vec_dtor;
        if (!g_va.gfx.va_b82_rel[i] ||
            !sm5_hook_verify_rel32_target(g_va.gfx.va_b82_rel[i], 0xE8u, expect_tgt))
            return 0;
    }

    g_b82_vec_ctor = (sp_vec_ctor_fn)g_va.gfx.fn_vec_ctor;
    g_b82_vec_dtor = (sp_vec_dtor_fn)g_va.gfx.fn_vec_dtor;

    g_b82_slots[0]  = (void *)sp_b82_flags700_ecx;
    g_b82_slots[1]  = (void *)sp_b82_flags200_ecx;
    g_b82_slots[2]  = (void *)sp_b82_step700;
    g_b82_slots[3]  = (void *)sp_b82_step200;
    g_b82_slots[4]  = (void *)sp_b82_ptr700_eax;
    g_b82_slots[5]  = (void *)sp_b82_ptr700_edi;
    g_b82_slots[6]  = (void *)sp_b82_ptr200_eax;
    g_b82_slots[7]  = (void *)sp_b82_ptr200_edi;
    g_b82_slots[8]  = (void *)sp_b82_rst700_esi_edi_ebp;
    g_b82_slots[9]  = (void *)sp_b82_rst700_edi_esi_ebp;
    g_b82_slots[10] = (void *)sp_b82_rst700_ebp_esi_edi;
    g_b82_slots[11] = (void *)sp_b82_rst700_ebx_esi_edi;
    g_b82_slots[12] = (void *)sp_b82_rst200_esi_edi_ebp;
    g_b82_slots[13] = (void *)sp_b82_rst200_ebx_esi_ebx;
    g_b82_slots[14] = (void *)sp_b82_b200_8c_edi;
    g_b82_slots[15] = (void *)sp_b82_b200_8c_ebp;
    g_b82_slots[16] = (void *)sp_b82_c200_edi;
    g_b82_slots[17] = (void *)sp_b82_c200_ebp;

    {
        int mark = g_sp_nundo;
        int ok = 1;
        for (i = 0; i < 6 && ok; i++) {
            uint8_t pat[5];
            uint32_t v = (k_imm[i].kind == 0) ? (uint32_t)g_cfg_b82_n700
                       : (k_imm[i].kind == 1) ? ((uint32_t)g_cfg_b82_n700 * 2u)
                                              : (uint32_t)g_cfg_b82_n200;
            memcpy(pat, k_imm[i].exp, 5u);
            put32(pat + 1, v);
            ok = sp_undo_patch_masked(g_va.gfx.va_b82_imm[i], k_imm[i].exp, NULL, pat, 5u, "gfx.b82_imm");
        }
        for (i = 0; i < 26 && ok; i++) {
            uint8_t pat[16];
            if (k_fix[i].slot_idx >= 0) {
                pat[0] = 0xFFu; pat[1] = 0x15u;
                put32(pat + 2, (uint32_t)(uintptr_t)&g_b82_slots[k_fix[i].slot_idx]);
                if (k_fix[i].n > 6u) memset(pat + 6, 0x90, (size_t)(k_fix[i].n - 6u));
            } else {
                memset(pat, 0x90, k_fix[i].n);
            }
            ok = sp_undo_patch_masked(g_va.gfx.va_b82_fix[i], k_fix[i].exp, NULL, pat, k_fix[i].n, "gfx.b82_fix");
        }
        for (i = 0; i < 8 && ok; i++) {
            uintptr_t expect_tgt = (i < 2) ? g_va.gfx.fn_vec_ctor : g_va.gfx.fn_vec_dtor;
            ok = sp_undo_patch_rel_call(g_va.gfx.va_b82_rel[i], rel_fns[i], expect_tgt, "gfx.b82_rel");
        }
        if (!ok) {
            SM5_LOGE("pools", "B82 write failed -> rolling back all 40 sites");
            sp_undo_rollback_to(mark);
            return 0;
        }
    }

    b82_try_adopt(b82_live_comp(0));
    b82_try_adopt(b82_live_comp(1));

    SM5_LOGI("pools", "B82 armed (40/40 sites, pool700=%d pool200=%d)", g_cfg_b82_n700, g_cfg_b82_n200);
    return 1;
}

/* ============================================================================
 * PART 5: B83 (Per-View Effect Table 5->100 + CActWeapon Pool 10->200 + 2P Dedup)
 * ============================================================================ */
static uint8_t  g_b83_pool_battle[SP_B83_WPNMAX][SP_B83_WPOOL_SLOT] __attribute__((used));
static uint8_t  g_b83_pool_iface [SP_B83_WPNMAX][SP_B83_WPOOL_SLOT] __attribute__((used));
static uint8_t  g_b83_used  [2][SP_B83_NMAX] __attribute__((used));
static uint8_t  g_b83_active[2][SP_B83_NMAX] __attribute__((used));
static void    *g_b83_ptr   [2][SP_B83_NMAX] __attribute__((used));
static uint16_t g_b83_motion[2][SP_B83_NMAX];
static uint8_t  g_b83_ref   [2][SP_B83_NMAX];

/* Runtime VAs & parameters read by ASM stubs (0 hardcoded VAs) */
static uintptr_t g_b83_va_act_mgr   __attribute__((used)) = 0u;
static uintptr_t g_b83_va_iface_mgr __attribute__((used)) = 0u;
static uintptr_t g_b83_ret_motbase  __attribute__((used)) = 0u;
static uintptr_t g_b83_ret_motloop  __attribute__((used)) = 0u;
static uintptr_t g_b83_ret_motexit  __attribute__((used)) = 0u;
static uintptr_t g_b83_ret_getloop  __attribute__((used)) = 0u;
static uintptr_t g_b83_ret_getexit  __attribute__((used)) = 0u;
static uintptr_t g_b83_ret_enc      __attribute__((used)) = 0u;
static uintptr_t g_b83_ret_dup      __attribute__((used)) = 0u;
static uintptr_t g_b83_fn_release   __attribute__((used)) = 0u;
static uintptr_t g_b83_fn_ctor      __attribute__((used)) = 0u;
static uint32_t  g_b83_wpn          __attribute__((used)) = 200u;
static uint32_t  g_b83_n            __attribute__((used)) = SP_B83_NMAX;
static uint32_t  g_b83_n4           __attribute__((used)) = SP_B83_NMAX * 4u;
static uint32_t  g_b83_dedup_skip   __attribute__((used)) = 0u;

extern void sp_b83_s1(void);
extern void sp_b83_s2(void);
extern void sp_b83_s3(void);
extern void sp_b83_s5(void);
extern void sp_b83_s7(void);
extern void sp_b83_s8(void);
extern void sp_b83_s18(void);
extern void sp_b83_motbase(void);
extern void sp_b83_motcmp(void);
extern void sp_b83_getbase(void);
extern void sp_b83_getcmp(void);
extern void sp_b83_visbase(void);
extern void sp_b83_poolsel(void);
extern void sp_b83_rel9(void);
extern void __cdecl sp_b83_call_release(uint32_t id);
extern void __cdecl sp_b83_call_ctor(void *slot);

__asm__(
".text\n"

/* 0x492634 (9B): IDA XMM audit proved xmm0 is LIVE across InitArrays ebp=0..1 loop!
 * Save/restore xmm0 with movups around C call (once per battle). */
".globl _sp_b83_s1\n"
"_sp_b83_s1:\n"
"    pushfd\n"
"    pushad\n"
"    sub  esp, 16\n"
"    movups [esp], xmm0\n"
"    push ebp\n"
"    call _sp_b83_s1_c\n"
"    add  esp, 4\n"
"    movups xmm0, [esp]\n"
"    add  esp, 16\n"
"    popad\n"
"    popfd\n"
"    ret\n"

/* 0x494CA5 (12B): sp_b83_s2_c is target("no-sse,fpmath=387") -> 0 XMM touched */
".globl _sp_b83_s2\n"
"_sp_b83_s2:\n"
"    pushfd\n"
"    pushad\n"
"    mov  eax, edx\n"
"    shr  eax, 5\n"
"    push eax\n"
"    call _sp_b83_s2_c\n"
"    add  esp, 4\n"
"    popad\n"
"    popfd\n"
"    ret\n"

".globl _sp_b83_s3\n"
"_sp_b83_s3:\n"
"    push eax\n"
"    mov  eax, ebx\n"
"    shr  eax, 5\n"
"    imul eax, dword ptr [_g_b83_n4]\n"
"    mov  edx, offset _g_b83_ptr\n"
"    add  edx, eax\n"
"    pop  eax\n"
"    ret\n"

".globl _sp_b83_s5\n"
"_sp_b83_s5:\n"
"    push eax\n"
"    mov  eax, ebx\n"
"    shr  eax, 5\n"
"    imul eax, dword ptr [_g_b83_n]\n"
"    mov  ecx, offset _g_b83_used\n"
"    add  ecx, eax\n"
"    pop  eax\n"
"    ret\n"

".globl _sp_b83_s7\n"
"_sp_b83_s7:\n"
"    pushad\n"
"    mov  eax, ebx\n"
"    shr  eax, 5\n"
"    imul eax, dword ptr [_g_b83_n]\n"
"    add  eax, ecx\n"
"    mov  edx, offset _g_b83_active\n"
"    mov  byte ptr [edx+eax], 1\n"
"    popad\n"
"    ret\n"

".globl _sp_b83_s8\n"
"_sp_b83_s8:\n"
"    pushad\n"
"    mov  eax, ebx\n"
"    shr  eax, 5\n"
"    imul eax, dword ptr [_g_b83_n]\n"
"    add  eax, esi\n"
"    mov  edx, offset _g_b83_used\n"
"    mov  byte ptr [edx+eax], 1\n"
"    mov  edx, offset _g_b83_ptr\n"
"    mov  dword ptr [edx+eax*4], edi\n"
"    mov  edx, offset _g_b83_active\n"
"    mov  byte ptr [edx+eax], 1\n"
"    popad\n"
"    ret\n"

/* 0x49742E (6B): stores xmm0 first; sp_b83_s18_c is target("no-sse,fpmath=387") */
".globl _sp_b83_s18\n"
"_sp_b83_s18:\n"
"    movq qword ptr [eax+8], xmm0\n"
"    pushfd\n"
"    pushad\n"
"    mov  eax, ebx\n"
"    shr  eax, 5\n"
"    push edi\n"
"    push esi\n"
"    push eax\n"
"    call _sp_b83_s18_c\n"
"    add  esp, 12\n"
"    popad\n"
"    popfd\n"
"    cmp  dword ptr [_g_b83_dedup_skip], 0\n"
"    jne  1f\n"
"    mov  ecx, ebx\n"
"    shr  ecx, 5\n"
"    imul ecx, dword ptr [_g_b83_n]\n"
"    add  ecx, esi\n"
"    push ecx\n"
"    jmp  dword ptr [_g_b83_ret_enc]\n"
"1:  add  esp, 0x28\n"
"    jmp  dword ptr [_g_b83_ret_dup]\n"

".globl _sp_b83_motbase\n"
"_sp_b83_motbase:\n"
"    mov  edx, dword ptr [_g_b83_va_act_mgr]\n"
"    cmp  eax, dword ptr [edx]\n"
"    jz   1f\n"
"    mov  edx, offset _g_b83_pool_iface\n"
"    jmp  2f\n"
"1:  mov  edx, offset _g_b83_pool_battle\n"
"2:  sub  edx, 0x467E0\n"
"    xor  eax, eax\n"
"    jmp  dword ptr [_g_b83_ret_motbase]\n"

".globl _sp_b83_motcmp\n"
"_sp_b83_motcmp:\n"
"    cmp  eax, dword ptr [_g_b83_wpn]\n"
"    jl   1f\n"
"    jmp  dword ptr [_g_b83_ret_motexit]\n"
"1:  jmp  dword ptr [_g_b83_ret_motloop]\n"

".globl _sp_b83_getbase\n"
"_sp_b83_getbase:\n"
"    mov  edi, dword ptr [_g_b83_va_act_mgr]\n"
"    cmp  eax, dword ptr [edi]\n"
"    jz   1f\n"
"    mov  edi, offset _g_b83_pool_iface\n"
"    jmp  2f\n"
"1:  mov  edi, offset _g_b83_pool_battle\n"
"2:  xor  eax, eax\n"
"    ret\n"

".globl _sp_b83_getcmp\n"
"_sp_b83_getcmp:\n"
"    cmp  eax, dword ptr [_g_b83_wpn]\n"
"    jl   1f\n"
"    jmp  dword ptr [_g_b83_ret_getexit]\n"
"1:  jmp  dword ptr [_g_b83_ret_getloop]\n"

".globl _sp_b83_visbase\n"
"_sp_b83_visbase:\n"
"    push eax\n"
"    mov  eax, dword ptr [_g_b83_va_act_mgr]\n"
"    cmp  ebx, dword ptr [eax]\n"
"    jz   1f\n"
"    mov  esi, offset _g_b83_pool_iface\n"
"    jmp  2f\n"
"1:  mov  esi, offset _g_b83_pool_battle\n"
"2:  pop  eax\n"
"    ret\n"

".globl _sp_b83_poolsel\n"
"_sp_b83_poolsel:\n"
"    push eax\n"
"    mov  eax, dword ptr [_g_b83_va_act_mgr]\n"
"    mov  eax, dword ptr [eax]\n"
"    test eax, eax\n"
"    jz   3f\n"
"    cmp  ebx, dword ptr [eax+8]\n"
"    jz   1f\n"
"3:  mov  eax, dword ptr [_g_b83_va_iface_mgr]\n"
"    mov  eax, dword ptr [eax]\n"
"    test eax, eax\n"
"    jz   4f\n"
"    cmp  ebx, dword ptr [eax+8]\n"
"    jz   5f\n"
"4:  mov  esi, offset _g_b83_pool_battle\n"
"    jmp  2f\n"
"1:  mov  esi, offset _g_b83_pool_battle\n"
"    jmp  2f\n"
"5:  mov  esi, offset _g_b83_pool_iface\n"
"2:  pop  eax\n"
"    ret\n"

".globl _sp_b83_rel9\n"
"_sp_b83_rel9:\n"
"    pushad\n"
"    push ecx\n"
"    push eax\n"
"    call _sp_b83_s9_c\n"
"    add  esp, 8\n"
"    popad\n"
"    ret\n"

".globl _sp_b83_call_release\n"
"_sp_b83_call_release:\n"
"    mov  edx, dword ptr [esp+4]\n"
"    call dword ptr [_g_b83_fn_release]\n"
"    ret\n"

".globl _sp_b83_call_ctor\n"
"_sp_b83_call_ctor:\n"
"    mov  ecx, dword ptr [esp+4]\n"
"    call dword ptr [_g_b83_fn_ctor]\n"
"    ret\n"
);

static int __attribute__((target("no-sse,fpmath=387")))
b83_mid_coords(uint32_t mid, uint32_t *p_view, uint32_t *p_slot)
{
    uint32_t n = g_b83_n;
    if (n == 0u || mid == SP_B83_MOTION_NONE)
        return 0;
    *p_view = mid / n;
    *p_slot = mid % n;
    return (*p_view <= 1u && *p_slot < n) ? 1 : 0;
}

static void b83_retag_motion(uint32_t old_id, uint32_t new_id)
{
    uint32_t i;
    uintptr_t mgr = g_b83_va_act_mgr ? *(const volatile uintptr_t *)g_b83_va_act_mgr : 0u;
    uint8_t (*pool)[SP_B83_WPOOL_SLOT] = mgr ? g_b83_pool_battle : g_b83_pool_iface;

    for (i = 0; i < g_b83_wpn; i++) {
        uint8_t *slot = pool[i];
        if (slot[0x3A] != 0 && *(uint16_t *)(slot + 0x38) == (uint16_t)old_id) {
            *(uint16_t *)(slot + 0x38) = (uint16_t)new_id;
            return;
        }
    }
}

void __cdecl __attribute__((used, noinline, target("no-sse,fpmath=387")))
sp_b83_s18_c(uint32_t view, uint32_t slot, uintptr_t p_object)
{
    uint32_t other, j, mid, ov, os;
    g_b83_dedup_skip = 0u;
    if (view > 1u || g_b83_n == 0u || slot >= g_b83_n)
        return;

    other = 1u - view;
    for (j = 0; j < g_b83_n; j++) {
        if (g_b83_used[other][j] == 0 || g_b83_ptr[other][j] != (void *)p_object)
            continue;
        mid = g_b83_motion[other][j];
        if (!b83_mid_coords(mid, &ov, &os) || g_b83_ref[ov][os] == 0u)
            continue;
        g_b83_motion[view][slot] = (uint16_t)mid;
        if (g_b83_ref[ov][os] < 255u)
            g_b83_ref[ov][os]++;
        g_b83_dedup_skip = 1u;
        g_stat_dedup_hits++;
        return;
    }

    g_b83_motion[view][slot] = (uint16_t)(view * g_b83_n + slot);
    g_b83_ref[view][slot]    = 1u;
}

static void b83_detach_motion(uint32_t view, uint32_t slot)
{
    uint32_t mid = g_b83_motion[view][slot];
    uint32_t ov, os, vv, ss, nv = 2u, ns = 0u, left = 0u;

    if (mid == SP_B83_MOTION_NONE)
        return;
    g_b83_motion[view][slot] = SP_B83_MOTION_NONE;

    if (b83_mid_coords(mid, &ov, &os) && g_b83_ref[ov][os] > 0u)
        left = --g_b83_ref[ov][os];
    if (left == 0u) {
        sp_b83_call_release(mid);
        return;
    }

    for (vv = 0; vv < 2u && nv >= 2u; vv++) {
        for (ss = 0; ss < g_b83_n; ss++) {
            if (vv == view && ss == slot) continue;
            if (g_b83_used[vv][ss] != 0 && g_b83_motion[vv][ss] == (uint16_t)mid) {
                nv = vv; ns = ss;
                break;
            }
        }
    }
    if (nv < 2u) {
        uint32_t new_mid = nv * g_b83_n + ns;
        if (new_mid != mid) {
            b83_retag_motion(mid, new_mid);
            g_b83_motion[nv][ns] = (uint16_t)new_mid;
            g_b83_ref[nv][ns]    = (uint8_t)left;
            if (b83_mid_coords(mid, &ov, &os))
                g_b83_ref[ov][os] = 0u;
        }
    } else {
        sp_b83_call_release(mid);
    }
}

void __cdecl __attribute__((used, noinline, force_align_arg_pointer))
sp_b83_s1_c(uint32_t view)
{
    if (view > 1u || g_b83_n == 0u) return;
    memset(g_b83_used[view],   0,    g_b83_n);
    memset(g_b83_active[view], 0,    g_b83_n);
    memset(g_b83_ptr[view],    0,    (size_t)g_b83_n * sizeof(void *));
    memset(g_b83_motion[view], 0xFF, (size_t)g_b83_n * sizeof(uint16_t));
    memset(g_b83_ref[view],    0,    g_b83_n);
}

void __cdecl __attribute__((used, noinline, target("no-sse,fpmath=387")))
sp_b83_s2_c(uint32_t view)
{
    uint32_t i;
    if (view > 1u || g_b83_n == 0u) return;
    for (i = 0; i < g_b83_n; i++)
        g_b83_active[view][i] = 0u;
}

void __cdecl __attribute__((used, noinline, force_align_arg_pointer))
sp_b83_s9_c(uint32_t view, uintptr_t p_scene)
{
    uint32_t i;
    (void)p_scene;
    if (view > 1u || g_b83_n == 0u) return;
    for (i = 0; i < g_b83_n; i++) {
        void *p = g_b83_ptr[view][i];
        if (p != NULL && g_b83_active[view][i] == 0u) {
            b83_detach_motion(view, i);
            g_b83_used[view][i] = 0u;
            g_b83_ptr[view][i]  = NULL;
        } else if (p == NULL && g_b83_used[view][i] != 0u) {
            b83_detach_motion(view, i);
            g_b83_used[view][i] = 0u;
        }
    }
}

static int install_b83(void)
{
    static const struct { uint8_t exp[32]; uint8_t n; } k_call[10] = {
        { { 0x88,0x5C,0x0A,0xFB, 0x88,0x1C,0x0A, 0x89,0x1F }, 9 },
        { { 0x8D,0x84,0x3A,0x29,0x80,0x02,0x00, 0x89,0x08, 0x88,0x48,0x04 }, 12 },
        { { 0x8D,0x94,0x2B,0x30,0x80,0x02,0x00 }, 7 },
        { { 0x8D,0x8C,0x2B,0x24,0x80,0x02,0x00 }, 7 },
        { { 0x03,0xD9, 0xC6,0x84,0x2B,0x29,0x80,0x02,0x00,0x01 }, 10 },
        { { 0x03,0xDE, 0x8D,0x04,0x2B, 0x8D,0x14,0xCE,
            0xC6,0x80,0x24,0x80,0x02,0x00,0x01,
            0x89,0xBC,0x95,0x30,0x80,0x02,0x00,
            0xC6,0x80,0x29,0x80,0x02,0x00,0x01 }, 29 },
        { { 0x8B,0x78,0x08, 0x81,0xC7,0xE0,0x67,0x04,0x00, 0x33,0xC0 }, 11 },
        { { 0x8B,0x73,0x08, 0x81,0xC6,0xE0,0x67,0x04,0x00 }, 9 },
        { { 0x8D,0xB3,0xE0,0x67,0x04,0x00 }, 6 },
        { { 0x8D,0xB3,0xE0,0x67,0x04,0x00 }, 6 },
    };
    void *call_stubs[10] = {
        (void *)sp_b83_s1, (void *)sp_b83_s2, (void *)sp_b83_s3, (void *)sp_b83_s5,
        (void *)sp_b83_s7, (void *)sp_b83_s8, (void *)sp_b83_getbase,
        (void *)sp_b83_visbase, (void *)sp_b83_poolsel, (void *)sp_b83_poolsel
    };
    static const struct { uint8_t exp[8]; uint8_t n; } k_jmp[5] = {
        { { 0x8B,0x50,0x08, 0x33,0xC0 }, 5 },
        { { 0x83,0xF8,0x0A, 0x7C,0xED }, 5 },
        { { 0x83,0xF8,0x0A, 0x7C,0xE4 }, 5 },
        { { 0x56, 0x66,0x0F,0xD6,0x40,0x08 }, 6 },
        { { 0x55,0x56,0x33,0xF6,0xC1,0xE0,0x05 }, 7 },
    };
    void *jmp_stubs[5] = {
        (void *)sp_b83_motbase, (void *)sp_b83_motcmp, (void *)sp_b83_getcmp,
        (void *)sp_b83_s18, (void *)sp_b83_rel9
    };
    static const struct { uint8_t exp[8]; uint8_t n; uint8_t off; } k_fix[5] = {
        { { 0x83,0xF9,0x05 }, 3, 2 },
        { { 0x83,0xFE,0x05 }, 3, 2 },
        { { 0xC7,0x44,0x24,0x08,0x0A,0x00,0x00,0x00 }, 8, 4 },
        { { 0xBF,0x0A,0x00,0x00,0x00 }, 5, 1 },
        { { 0xBF,0x0A,0x00,0x00,0x00 }, 5, 1 },
    };
    uint32_t i;

    if (!g_cfg_b83_on || !g_va.gfx.fn_actwpn_release_id || !g_va.gfx.fn_actwpn_ctor ||
        !g_va.gfx.dat_action_mgr_ptr || !g_va.gfx.dat_iface_act_mgr_ptr ||
        !g_va.gfx.va_b83_mot_loop || !g_va.gfx.va_b83_get_loop)
        return 0;

    if (g_cfg_b83_n < 5) g_cfg_b83_n = 5;
    if (g_cfg_b83_n > SP_B83_NMAX) g_cfg_b83_n = SP_B83_NMAX;
    if (g_cfg_b83_wpn < 10) g_cfg_b83_wpn = 10;
    if (g_cfg_b83_wpn > SP_B83_WPNMAX) g_cfg_b83_wpn = SP_B83_WPNMAX;

    /* Precheck all 20 sites */
    for (i = 0; i < 10; i++)
        if (!g_va.gfx.va_b83_call[i] ||
            !sm5_hook_verify_masked(g_va.gfx.va_b83_call[i], k_call[i].exp, NULL, k_call[i].n))
            return 0;
    for (i = 0; i < 5; i++)
        if (!g_va.gfx.va_b83_jmp[i] ||
            !sm5_hook_verify_masked(g_va.gfx.va_b83_jmp[i], k_jmp[i].exp, NULL, k_jmp[i].n))
            return 0;
    for (i = 0; i < 5; i++)
        if (!g_va.gfx.va_b83_fix[i] ||
            !sm5_hook_verify_masked(g_va.gfx.va_b83_fix[i], k_fix[i].exp, NULL, k_fix[i].n))
            return 0;

    g_b83_va_act_mgr   = g_va.gfx.dat_action_mgr_ptr;
    g_b83_va_iface_mgr = g_va.gfx.dat_iface_act_mgr_ptr;
    g_b83_fn_release   = g_va.gfx.fn_actwpn_release_id;
    g_b83_fn_ctor      = g_va.gfx.fn_actwpn_ctor;
    g_b83_ret_motbase  = g_va.gfx.va_b83_jmp[0] + 5u;
    g_b83_ret_motloop  = g_va.gfx.va_b83_mot_loop;
    g_b83_ret_motexit  = g_va.gfx.va_b83_jmp[1] + 5u;
    g_b83_ret_getloop  = g_va.gfx.va_b83_get_loop;
    g_b83_ret_getexit  = g_va.gfx.va_b83_jmp[2] + 5u;
    g_b83_ret_enc      = g_va.gfx.va_b83_jmp[3] + 6u;
    g_b83_ret_dup      = g_va.gfx.va_b83_call[5]; /* 0x49743D */
    g_b83_n            = (uint32_t)g_cfg_b83_n;
    g_b83_n4           = g_b83_n * 4u;
    g_b83_wpn          = (uint32_t)g_cfg_b83_wpn;

    memset(g_b83_used,   0,    sizeof(g_b83_used));
    memset(g_b83_active, 0,    sizeof(g_b83_active));
    memset(g_b83_ptr,    0,    sizeof(g_b83_ptr));
    memset(g_b83_motion, 0xFF, sizeof(g_b83_motion));
    memset(g_b83_ref,    0,    sizeof(g_b83_ref));

    for (i = 0; i < g_b83_wpn; i++) {
        memset(g_b83_pool_battle[i], 0, SP_B83_WPOOL_SLOT);
        sp_b83_call_ctor(g_b83_pool_battle[i]);
        memset(g_b83_pool_iface[i],  0, SP_B83_WPOOL_SLOT);
        sp_b83_call_ctor(g_b83_pool_iface[i]);
    }

    {
        int mark = g_sp_nundo;
        int ok = 1;
        for (i = 0; i < 10 && ok; i++)
            ok = sp_undo_inline_call(g_va.gfx.va_b83_call[i], k_call[i].exp,
                                     k_call[i].n, call_stubs[i], "gfx.b83_call");
        for (i = 0; i < 5 && ok; i++)
            ok = sp_undo_patch_jmp(g_va.gfx.va_b83_jmp[i], k_jmp[i].exp, NULL,
                                   k_jmp[i].n, jmp_stubs[i], "gfx.b83_jmp");
        for (i = 0; i < 5 && ok; i++) {
            uint8_t pat[8];
            memcpy(pat, k_fix[i].exp, k_fix[i].n);
            if (k_fix[i].n == 3u)
                pat[k_fix[i].off] = (uint8_t)g_b83_n;
            else
                put32(pat + k_fix[i].off, g_b83_wpn);
            ok = sp_undo_patch_masked(g_va.gfx.va_b83_fix[i], k_fix[i].exp, NULL,
                                      pat, k_fix[i].n, "gfx.b83_fix");
        }
        if (!ok) {
            SM5_LOGE("pools", "B83 write failed -> rolling back all 20 sites");
            sp_undo_rollback_to(mark);
            return 0;
        }
    }

    SM5_LOGI("pools", "B83 armed (20/20 sites, effects=%u/view, motion=%u+%u, 2P-dedupe=1)",
             g_b83_n, g_b83_wpn, g_b83_wpn);
    return 1;
}

/* ============================================================================
 * Public Entry Points
 * ============================================================================ */
int gfx_slot_pools_owns_mat_arena(void)
{
    return g_b80_owns_arena;
}

int gfx_slot_pools_get_ref_tables(uint32_t view, void ***out_obj,
                                  uint8_t **out_cull, uint32_t *out_cap)
{
    if (!g_b81_ref_active || view > 1u || g_b81_ref_cap == 0u)
        return 0;
    if (out_obj)  *out_obj  = &g_b81_ref_obj[view][0];
    if (out_cull) *out_cull = &g_b81_ref_cull[view][0];
    if (out_cap)  *out_cap  = g_b81_ref_cap;
    return 1;
}

int gfx_slot_pools_install(void)
{
    int n = 0;
    poolswap_ensure();
    n += install_b80();
    n += install_b81();
    n += install_b82();
    n += install_b83();
    SM5_LOGI("pools", "SlotPools install complete (%d/4 expansion subsystems active)", n);
    return 1;
}

void gfx_slot_pools_shutdown(int proc_term)
{
    if (g_pool_applied || g_b80_active || g_b81_ref_active) {
        SM5_LOGI("pools", "Shutdown stats: ov_live=%ld ov_freed=%ld ref_peak=%d row_clamped=%d dedup=%d",
                 (long)g_ov_live, (long)g_ov_freed, g_stat_ref_peak,
                 g_stat_row_clamped, g_stat_dedup_hits);
    }
    if (!proc_term) {
        int i;
        if (g_pool_applied && g_va.gfx.dat_pool_alloc_obj && g_va.gfx.vft_mem_allocator) {
            uintptr_t orig_vt = g_va.gfx.vft_mem_allocator;
            sm5_hook_write_bytes(g_va.gfx.dat_pool_alloc_obj, &orig_vt, 4u,
                                 "gfx.poolswap_restore", SM5_HOOK_ALLOW_OVERLAP);
            g_pool_applied = 0;
        }
        for (i = 0; i < SP_B82_MAX_REC; i++) {
            if (g_b82_rec[i].pool700) {
                VirtualFree(g_b82_rec[i].pool700, 0, MEM_RELEASE);
                g_b82_rec[i].pool700 = NULL;
                g_b82_rec[i].pool200 = NULL;
                g_b82_rec[i].comp    = NULL;
            }
        }
        if (g_b80_slot_buf) { VirtualFree(g_b80_slot_buf, 0, MEM_RELEASE); g_b80_slot_buf = NULL; }
        if (g_c80_buf)      { VirtualFree(g_c80_buf, 0, MEM_RELEASE);      g_c80_buf      = NULL; }
        if (g_ov_heap)      { HeapDestroy(g_ov_heap);                      g_ov_heap      = NULL; }
    }
}
