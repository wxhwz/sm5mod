/* ============================================================================
 * shadow_item.c - Supply Item & Attachment Shadow Distance / Pool Expansion
 *
 * Verified Engine Architecture (IDA SM5_clean_fix7.exe):
 *   - Captures raw float f_distance at UpdateActionSlot & AllocModelSlot
 *     entries without altering shared DistanceToFadeByte or unit alpha.
 *   - Replaces fade < threshold gate at gate1 (2P view 1) and gate2 (1P/2P v0)
 *     with `f_distance <= ItemShadowDist` when HQ shadows are active
 *     (scene+0x2B56D != 0), preserving stock fallback when low-shadow.
 *   - Relocates 20-slot visible attachment table (ctx+0xF9EF0) to DLL array
 *     with nearest-distance hysteresis eviction and expands ShadowNormal
 *     InitSlotState from (20, 40) to (ItemShadowLayerCap, ItemShadowColCap).
 * ============================================================================ */
#include "shadow_item.h"
#include "sm5_va.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"

#include <string.h>

#define SHITEM_MAX_CAP 256

/* Parameters */
static int   p_enable    = 1;
static float p_dist      = 15000.0f;
static int   p_cap       = 100;
static int   p_layer_cap = 100;
static int   p_col_cap   = 200;
static float p_hyst      = 50.0f;

/* Relocated visible attachment table: [0]=vtable placeholder, [1..cap]=entries, [cap+1]=NULL */
static void *g_shitem_list[SHITEM_MAX_CAP + 2];
static float g_shitem_dist[SHITEM_MAX_CAP + 2];
static int   g_shitem_cap    = 100;
static int   g_shitem_active = 0;

/* Asm-visible globals */
volatile uint32_t g_shitem_last_dist_bits = 0u;
volatile uint32_t g_shitem_sn_layer       = 100u;
volatile uint32_t g_shitem_sn_col         = 200u;

void *g_shitem_act_cont      = NULL;
void *g_shitem_alloc_cont    = NULL;
void *g_shitem_act_ret_skip  = NULL;
void *g_shitem_act_ret_ins   = NULL;
void *g_shitem_act_ret_eff   = NULL;
void *g_shitem_act_ret_g1eff = NULL;
void *g_shitem_memset        = NULL;
void *g_shitem_sn_cont       = NULL;

extern void shitem_act_entry_stub(void);
extern void shitem_alloc_entry_stub(void);
extern void shitem_gate1_stub(void);
extern void shitem_gate2_stub(void);
extern void shitem_insert_stub(void);
extern void shitem_clear_stub(void);
extern void shitem_sn_alloc_stub(void);

extern int  shitem_gate_check_c(int fade, int threshold);
extern int  shitem_insert_visible_c(void *ctx, void *entry);
extern void shitem_clear_list_c(void);

/* IDA XMM liveness: 0 XMM instructions after call/site at gate1/gate2/insert20;
 * act_entry, alloc_entry, sn_alloc are pure asm; clear_list_c is no-sse. */
__asm__(
".globl _shitem_act_entry_stub\n"
"_shitem_act_entry_stub:\n"
"    mov  eax, dword ptr [esp+0x10]\n"
"    mov  dword ptr [_g_shitem_last_dist_bits], eax\n"
"    push ecx\n"
"    push ebx\n"
"    mov  ebx, dword ptr [esp+0x10]\n"
"    jmp  dword ptr [_g_shitem_act_cont]\n"

".globl _shitem_alloc_entry_stub\n"
"_shitem_alloc_entry_stub:\n"
"    mov  eax, dword ptr [esp+0x10]\n"
"    mov  dword ptr [_g_shitem_last_dist_bits], eax\n"
"    mov  edx, dword ptr [esp+8]\n"
"    sub  esp, 0x1C\n"
"    jmp  dword ptr [_g_shitem_alloc_cont]\n"

".globl _shitem_gate1_stub\n"
"_shitem_gate1_stub:\n"
"    push edx\n"
"    push ecx\n"
"    push eax\n"
"    push dword ptr [esp+0x30]\n"
"    call _shitem_gate_check_c\n"
"    add  esp, 8\n"
"    pop  ecx\n"
"    pop  edx\n"
"    cmp  eax, 1\n"
"    je   1f\n"
"    cmp  eax, 2\n"
"    je   2f\n"
"    jmp  dword ptr [_g_shitem_act_ret_skip]\n"
"2:  jmp  dword ptr [_g_shitem_act_ret_g1eff]\n"
"1:  mov  eax, dword ptr [ebx+0x34]\n"
"    test eax, eax\n"
"    jz   3f\n"
"    push eax\n"
"    push dword ptr [esp+0x1C]\n"
"    call _shitem_insert_visible_c\n"
"    add  esp, 8\n"
"3:  jmp  dword ptr [_g_shitem_act_ret_skip]\n"

".globl _shitem_gate2_stub\n"
"_shitem_gate2_stub:\n"
"    push edx\n"
"    push ecx\n"
"    push eax\n"
"    push dword ptr [esp+0x30]\n"
"    call _shitem_gate_check_c\n"
"    add  esp, 8\n"
"    pop  ecx\n"
"    pop  edx\n"
"    cmp  eax, 1\n"
"    je   1f\n"
"    cmp  eax, 2\n"
"    je   2f\n"
"    jmp  dword ptr [_g_shitem_act_ret_skip]\n"
"1:  jmp  dword ptr [_g_shitem_act_ret_ins]\n"
"2:  jmp  dword ptr [_g_shitem_act_ret_eff]\n"

".globl _shitem_insert_stub\n"
"_shitem_insert_stub:\n"
"    push dword ptr [esp+4]\n"
"    push edi\n"
"    call _shitem_insert_visible_c\n"
"    add  esp, 8\n"
"    ret  4\n"

/* Replaces E8 call to R_memset via rel32 call; return address is already on stack. */
".globl _shitem_clear_stub\n"
"_shitem_clear_stub:\n"
"    pushfd\n"
"    pushad\n"
"    call _shitem_clear_list_c\n"
"    popad\n"
"    popfd\n"
"    jmp  dword ptr [_g_shitem_memset]\n"

".globl _shitem_sn_alloc_stub\n"
"_shitem_sn_alloc_stub:\n"
"    push dword ptr [_g_shitem_sn_layer]\n"
"    push dword ptr [_g_shitem_sn_col]\n"
"    push 0x80\n"
"    jmp  dword ptr [_g_shitem_sn_cont]\n"
);

static int shitem_hq_shadow_allowed(void)
{
    const void *land = g_va.gfx.dat_landscape_ptr
                     ? *(const void *const *)(uintptr_t)g_va.gfx.dat_landscape_ptr
                     : NULL;
    const uint8_t *scene = g_va.gfx.dat_scene_ptr
                         ? *(const uint8_t *const *)(uintptr_t)g_va.gfx.dat_scene_ptr
                         : NULL;

    if (!land)
        return 1;
    if (sm5_is_valid_ptr(scene) && *(const volatile uint8_t *)(scene + 0x2B56Du) != 0u)
        return 1;
    return 0;
}

int __attribute__((used, noinline, force_align_arg_pointer))
shitem_gate_check_c(int fade, int threshold)
{
    union { uint32_t u; float f; } cv;
    float d;

    if (shitem_hq_shadow_allowed()) {
        cv.u = g_shitem_last_dist_bits;
        d = cv.f;
        if (d >= 0.0f && d <= p_dist)
            return 1; /* insert into relocated vis table */
        return 0;     /* beyond configured range */
    }
    return (fade < threshold) ? 2 : 0;
}

void __attribute__((used, noinline, force_align_arg_pointer,
                    target("no-sse,fpmath=387"),
                    optimize("no-tree-loop-distribute-patterns")))
shitem_clear_list_c(void)
{
    int i, cap = g_shitem_cap;

    for (i = 1; i <= cap + 1; ++i)
        g_shitem_list[i] = NULL;
    for (i = 1; i <= cap; ++i)
        g_shitem_dist[i] = 0.0f;
}

int __attribute__((used, noinline, force_align_arg_pointer))
shitem_insert_visible_c(void *ctx, void *entry)
{
    union { uint32_t u; float f; } cv;
    float d, maxd;
    int i, cap = g_shitem_cap, worst;

    (void)ctx;
    if (!entry)
        return cap;

    cv.u = g_shitem_last_dist_bits;
    d = cv.f;
    if (!(d >= 0.0f) || d > 1.0e9f)
        d = 1.0e9f;

    /* Shared across 2P views: deduplicate and keep nearer distance */
    for (i = 0; i < cap; ++i) {
        if (g_shitem_list[1 + i] == entry) {
            if (d < g_shitem_dist[1 + i])
                g_shitem_dist[1 + i] = d;
            return i;
        }
    }

    for (i = 0; i < cap; ++i) {
        if (!g_shitem_list[1 + i]) {
            g_shitem_list[1 + i] = entry;
            g_shitem_dist[1 + i] = d;
            g_shitem_list[2 + i] = NULL;
            return i;
        }
    }

    /* Full: replace farthest entry when nearer by hysteresis margin */
    worst = -1;
    maxd  = -1.0f;
    for (i = 0; i < cap; ++i) {
        if (g_shitem_dist[1 + i] > maxd) {
            maxd  = g_shitem_dist[1 + i];
            worst = i;
        }
    }
    if (worst >= 0 && d + p_hyst < maxd) {
        g_shitem_list[1 + worst] = entry;
        g_shitem_dist[1 + worst] = d;
        return worst;
    }
    return cap;
}

int gfx_shadow_item_is_active(void)
{
    return g_shitem_active;
}

/* ---- Parameters ---- */
static const sm5_param_t k_shitem_params[] = {
    { "Shadow", "ItemShadowEnable", "SM5GFX_ITEM_SHADOW",
      "Expand Item Shadows", "Extend supply item & attachment shadow range and pool size",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE,
      &p_enable, 0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Shadow", "ItemShadowDist", "SM5GFX_ITEM_SHADOW_DIST",
      "Item Shadow Distance", "Max camera distance for HQ supply item shadows",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE,
      &p_dist, 0, 15000.0, 0.0, 150000.0, 1000.0, NULL, NULL, 0,
      "Shadow.ItemShadowEnable", NULL, NULL },
    { "Shadow", "ItemShadowCap", "SM5GFX_ITEM_SHADOW_CAP",
      "Item Shadow Table Cap", "Visible attachment shadow table size (20..256)",
      SM5_PARAM_INT, SM5_APPLY_RESTART, SM5_PF_ADVANCED,
      &p_cap, 0, 100, 20, SHITEM_MAX_CAP, 10, NULL, NULL, 0,
      "Shadow.ItemShadowEnable", NULL, NULL },
    { "Shadow", "ItemShadowLayerCap", "SM5GFX_ITEM_SHADOW_SNLAYER",
      "ShadowNormal Layer Cap", "ShadowNormal coordinator layer count (20..512)",
      SM5_PARAM_INT, SM5_APPLY_RESTART, SM5_PF_ADVANCED,
      &p_layer_cap, 0, 100, 20, 512, 20, NULL, NULL, 0,
      "Shadow.ItemShadowEnable", NULL, NULL },
    { "Shadow", "ItemShadowColCap", "SM5GFX_ITEM_SHADOW_SNCOL",
      "ShadowNormal Column Cap", "ShadowNormal coordinator column count (40..1024)",
      SM5_PARAM_INT, SM5_APPLY_RESTART, SM5_PF_ADVANCED,
      &p_col_cap, 0, 200, 40, 1024, 20, NULL, NULL, 0,
      "Shadow.ItemShadowEnable", NULL, NULL },
    { "Shadow", "ItemShadowHyst", "SM5GFX_ITEM_SHADOW_HYST",
      "Item Eviction Hysteresis", "Distance margin required to evict farthest item shadow",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &p_hyst, 0, 50.0, 0.0, 5000.0, 10.0, NULL, NULL, 0,
      "Shadow.ItemShadowEnable", NULL, NULL },
};

void gfx_shadow_item_register_params(void)
{
    sm5_param_register_list(k_shitem_params, SM5_ARRAY_LEN(k_shitem_params));
}

static int shitem_patch_jmp(uintptr_t va, const uint8_t *exp, const uint8_t *mask,
                            size_t n, void *stub, const char *tag)
{
    uint8_t pat[16];
    int32_t rel;

    if (n < 5 || n > sizeof(pat))
        return 0;
    rel = (int32_t)((uintptr_t)stub - (va + 5u));
    pat[0] = 0xE9u;
    memcpy(pat + 1, &rel, 4);
    if (n > 5)
        memset(pat + 5, 0x90, n - 5);
    return sm5_hook_patch_masked(va, exp, mask, pat, n, tag);
}

int gfx_shadow_item_install(void)
{
    static const uint8_t exp_act[6]   = { 0x51, 0x53, 0x8B, 0x5C, 0x24, 0x10 };
    static const uint8_t exp_alloc[7] = { 0x8B, 0x54, 0x24, 0x08, 0x83, 0xEC, 0x1C };
    static const uint8_t exp_g1[10]   = { 0x39, 0x44, 0x24, 0x24, 0x0F, 0x8D, 0xB6, 0x01, 0x00, 0x00 };
    static const uint8_t msk_g1[10]   = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t exp_g2[6]    = { 0x39, 0x44, 0x24, 0x24, 0x7D, 0x29 };
    static const uint8_t msk_g2[6]    = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    static const uint8_t exp_ins[6]   = { 0x53, 0x8B, 0x5C, 0x24, 0x08, 0x56 };
    static const uint8_t exp_rd[6]    = { 0x8B, 0x81, 0xF4, 0x9E, 0x0F, 0x00 };
    static const uint8_t exp_bs[6]    = { 0x81, 0xC1, 0xF4, 0x9E, 0x0F, 0x00 };
    static const uint8_t exp_sn[9]    = { 0x6A, 0x14, 0x6A, 0x28, 0x68, 0x80, 0x00, 0x00, 0x00 };

    uint8_t pat_rd[6], pat_bs[6];
    uint32_t list1, mark;

    if (!p_enable) {
        SM5_LOGI("shitem", "disabled");
        return 0;
    }

    if (!g_va.gfx.fn_crt_memset || !g_va.gfx.vft_vis_list20 ||
        !g_va.gfx.va_shitem_act_entry || !g_va.gfx.va_shitem_gate1 ||
        !g_va.gfx.va_shitem_gate1_eff || !g_va.gfx.va_shitem_gate2 ||
        !g_va.gfx.va_shitem_gate2_ins || !g_va.gfx.va_shitem_gate2_eff ||
        !g_va.gfx.va_shitem_act_skip || !g_va.gfx.va_shitem_alloc_entry ||
        !g_va.gfx.va_shitem_insert20 || !g_va.gfx.va_shitem_clear20 ||
        !g_va.gfx.va_shitem_list_read || !g_va.gfx.va_shitem_list_base ||
        !g_va.gfx.va_shitem_sn_alloc) {
        SM5_LOGW("shitem", "required VAs unavailable; skipped");
        return 0;
    }

    /* Pre-flight verification of all 9 sites */
    if (!sm5_hook_verify_masked(g_va.gfx.va_shitem_act_entry, exp_act, NULL, 6) ||
        !sm5_hook_verify_masked(g_va.gfx.va_shitem_alloc_entry, exp_alloc, NULL, 7) ||
        !sm5_hook_verify_masked(g_va.gfx.va_shitem_gate1, exp_g1, msk_g1, 10) ||
        !sm5_hook_verify_masked(g_va.gfx.va_shitem_gate2, exp_g2, msk_g2, 6) ||
        !sm5_hook_verify_masked(g_va.gfx.va_shitem_insert20, exp_ins, NULL, 6) ||
        !sm5_hook_verify_rel32_target(g_va.gfx.va_shitem_clear20, 0xE8u, g_va.gfx.fn_crt_memset) ||
        !sm5_hook_verify_masked(g_va.gfx.va_shitem_list_read, exp_rd, NULL, 6) ||
        !sm5_hook_verify_masked(g_va.gfx.va_shitem_list_base, exp_bs, NULL, 6) ||
        !sm5_hook_verify_masked(g_va.gfx.va_shitem_sn_alloc, exp_sn, NULL, 9)) {
        SM5_LOGW("shitem", "pre-flight signature mismatch; skipped");
        return 0;
    }

    g_shitem_cap           = p_cap;
    g_shitem_sn_layer      = (uint32_t)p_layer_cap;
    g_shitem_sn_col        = (uint32_t)p_col_cap;
    g_shitem_act_cont      = (void *)(uintptr_t)(g_va.gfx.va_shitem_act_entry + 6u);
    g_shitem_alloc_cont    = (void *)(uintptr_t)(g_va.gfx.va_shitem_alloc_entry + 7u);
    g_shitem_act_ret_skip  = (void *)(uintptr_t)g_va.gfx.va_shitem_act_skip;
    g_shitem_act_ret_ins   = (void *)(uintptr_t)g_va.gfx.va_shitem_gate2_ins;
    g_shitem_act_ret_eff   = (void *)(uintptr_t)g_va.gfx.va_shitem_gate2_eff;
    g_shitem_act_ret_g1eff = (void *)(uintptr_t)g_va.gfx.va_shitem_gate1_eff;
    g_shitem_memset        = (void *)(uintptr_t)g_va.gfx.fn_crt_memset;
    g_shitem_sn_cont       = (void *)(uintptr_t)(g_va.gfx.va_shitem_sn_alloc + 9u);

    g_shitem_list[0] = (void *)(uintptr_t)g_va.gfx.vft_vis_list20;
    shitem_clear_list_c();

    list1 = (uint32_t)(uintptr_t)&g_shitem_list[1];
    pat_rd[0] = 0xA1u;
    memcpy(pat_rd + 1, &list1, 4);
    pat_rd[5] = 0x90u;

    pat_bs[0] = 0xB9u;
    memcpy(pat_bs + 1, &list1, 4);
    pat_bs[5] = 0x90u;

    mark = sm5_hook_region_mark();
    if (!shitem_patch_jmp(g_va.gfx.va_shitem_act_entry, exp_act, NULL, 6, (void *)shitem_act_entry_stub, "shitem_act_entry") ||
        !shitem_patch_jmp(g_va.gfx.va_shitem_alloc_entry, exp_alloc, NULL, 7, (void *)shitem_alloc_entry_stub, "shitem_alloc_entry") ||
        !shitem_patch_jmp(g_va.gfx.va_shitem_gate1, exp_g1, msk_g1, 10, (void *)shitem_gate1_stub, "shitem_gate1") ||
        !shitem_patch_jmp(g_va.gfx.va_shitem_gate2, exp_g2, msk_g2, 6, (void *)shitem_gate2_stub, "shitem_gate2") ||
        !shitem_patch_jmp(g_va.gfx.va_shitem_insert20, exp_ins, NULL, 6, (void *)shitem_insert_stub, "shitem_insert20") ||
        !sm5_hook_patch_rel_call(g_va.gfx.va_shitem_clear20, (void *)shitem_clear_stub,
                                 g_va.gfx.fn_crt_memset, NULL, "shitem_clear20") ||
        !sm5_hook_patch_masked(g_va.gfx.va_shitem_list_read, exp_rd, NULL, pat_rd, 6, "shitem_list_read") ||
        !sm5_hook_patch_masked(g_va.gfx.va_shitem_list_base, exp_bs, NULL, pat_bs, 6, "shitem_list_base") ||
        !shitem_patch_jmp(g_va.gfx.va_shitem_sn_alloc, exp_sn, NULL, 9, (void *)shitem_sn_alloc_stub, "shitem_sn_alloc")) {
        sm5_hook_rollback_regions(mark);
        SM5_LOGW("shitem", "install failed; rolled back");
        return 0;
    }

    g_shitem_active = 1;
    SM5_LOGI("shitem", "active (9/9 hooks; dist=%.0f cap=%d sn_layer=%d sn_col=%d hyst=%.1f)",
             (double)p_dist, g_shitem_cap, p_layer_cap, p_col_cap, (double)p_hyst);
    return 1;
}

void gfx_shadow_item_shutdown(void)
{
    g_shitem_active = 0;
}
