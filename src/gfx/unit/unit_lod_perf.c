/* ============================================================================
 * unit_lod_perf.c - Unit LOD (B1 + Smart LOD + Shadow LOD) & Animation Perf
 * ============================================================================ */
#include "unit_lod_perf.h"
#include "unit_cap.h"
#include "sm5_hook.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_va.h"

#include <stdint.h>

#define ULOD_P1_STATES_STOCK_OFF 0x00032200u
#define ULOD_SZ_P1_STATE         0x2Cu

/* ---- Configuration & live state ------------------------------------- */
static int   g_cfg_force_high_lod = 1;
static int   g_cfg_smart_lod      = -1;      /* -1=auto (ON when UnitCap>150), 0=Off, 1=On */
static float g_cfg_lod1_dist      = 3200.0f;
static float g_cfg_lod2_dist      = 6500.0f;
static float g_cfg_shlod_dist     = 2000.0f;
static int   g_cfg_sse_cubic      = 1;
static int   g_cfg_wkbal          = 1;

int   __attribute__((used)) g_ulod_b1_active      = 1;
int   __attribute__((used)) g_ulod_smart_active   = 0;
void *__attribute__((used)) g_ulod_tramp_b1       = NULL;
void *__attribute__((used)) g_ulod_tramp_shlod    = NULL;
void *__attribute__((used)) g_ulod_tramp_buildcmd = NULL;

static gfx_unit_dist_fn_t g_dist_fallback = NULL;
static uint32_t           g_wkbal_calls   = 0;

static void ulod_clamp_thresholds(void)
{
    if (g_cfg_lod1_dist < 500.0f)
        g_cfg_lod1_dist = 500.0f;
    if (g_cfg_lod2_dist < g_cfg_lod1_dist + 400.0f)
        g_cfg_lod2_dist = g_cfg_lod1_dist + 400.0f;
    if (g_cfg_shlod_dist < 500.0f)
        g_cfg_shlod_dist = 500.0f;
}

static void ulod_on_param_change(const sm5_param_t *p)
{
    (void)p;
    ulod_clamp_thresholds();
    g_ulod_b1_active = (g_cfg_force_high_lod != 0) ? 1 : 0;
    if (g_cfg_smart_lod < 0)
        g_ulod_smart_active = (gfx_unitcap_get_cap() > 150u) ? 1 : 0;
    else
        g_ulod_smart_active = (g_cfg_smart_lod != 0) ? 1 : 0;
}

static const char *const k_smart_lod_names[] = { "Auto", "Off", "Force On" };
static const int         k_smart_lod_vals[]  = { -1, 0, 1 };

static const sm5_param_t k_unit_lod_params[] = {
    {
        .section = "Unit", .key = "ForceHighUnitLod", .env_alias = "SM5GFX_ULOD",
        .label = "Force High Unit LOD (B1)",
        .tooltip = "Keep nearby units at highest detail tier (LOD 0); pairs with SmartUnitLod",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_force_high_lod, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1,
        .on_change = ulod_on_param_change
    },
    {
        .section = "Unit", .key = "SmartUnitLod", .env_alias = "SM5GFX_UC_LOD",
        .label = "Smart Distance Unit LOD",
        .tooltip = "-1=Auto (ON when UnitCap>150), 0=Off (all LOD 0), 1=On (officers LOD 0, distant soldiers stepped)",
        .type = SM5_PARAM_ENUM, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_smart_lod, .def_val = -1, .min_val = -1, .max_val = 1, .step = 1,
        .enum_names = k_smart_lod_names, .enum_count = 3, .enum_values = k_smart_lod_vals,
        .on_change = ulod_on_param_change
    },
    {
        .section = "Unit", .key = "UnitLod1Dist", .env_alias = "SM5GFX_UC_LOD1_DIST",
        .label = "Soldier LOD 1 Distance",
        .tooltip = "Distance (game units) where generic soldiers step from LOD 0 to LOD 1",
        .type = SM5_PARAM_FLOAT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_lod1_dist, .def_val = 3200.0, .min_val = 500.0, .max_val = 20000.0, .step = 200.0,
        .on_change = ulod_on_param_change
    },
    {
        .section = "Unit", .key = "UnitLod2Dist", .env_alias = "SM5GFX_UC_LOD2_DIST",
        .label = "Soldier LOD 2 Distance",
        .tooltip = "Distance (game units) where generic soldiers step from LOD 1 to LOD 2",
        .type = SM5_PARAM_FLOAT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_lod2_dist, .def_val = 6500.0, .min_val = 900.0, .max_val = 30000.0, .step = 200.0,
        .on_change = ulod_on_param_change
    },
    {
        .section = "Unit", .key = "ShadowLodDist", .env_alias = "SM5GFX_UC_SHLOD_DIST",
        .label = "Unit Shadow LOD Distance",
        .tooltip = "Distance (game units) where non-player unit shadows step down to lower LOD",
        .type = SM5_PARAM_FLOAT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_shlod_dist, .def_val = 2000.0, .min_val = 500.0, .max_val = 15000.0, .step = 200.0,
        .on_change = ulod_on_param_change
    },
    {
        .section = "Unit", .key = "SseCubicAnim", .env_alias = "SM5GFX_UC_SSE_CUBIC",
        .label = "SSE2 Cubic Anim Sampler",
        .tooltip = "Replace x87 cubic channel sampler with SSE2 binary search + Horner evaluation",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_sse_cubic, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Unit", .key = "WorkerLoadBalance", .env_alias = "SM5GFX_UC_WKBAL",
        .label = "4-Thread Anim Load Balancer",
        .tooltip = "Balance skeletal/cloth workloads across 4 worker threads and remove Sleep(0) spin stall",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_wkbal, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    }
};

/* ---- Forward declarations of asm stubs & C callbacks ---------------- */
extern void ulod_b1_stub(void);
extern void ulod_shlod_stub(void);
extern void ulod_sample_cubic_stub(void);
extern void ulod_hook_wkbal_buildcmd(void);

int   __attribute__((used, noinline, force_align_arg_pointer))
ulod_calc_unit_lod(const void *p_slot_ptr, float f_dist);
int   __attribute__((used, noinline, force_align_arg_pointer))
ulod_calc_shadow_lod(const void *p_slot_ptr, float f_dist);
float __attribute__((used, noinline, force_align_arg_pointer))
ulod_sample_cubic_sse2(const uint32_t *self, int ch, float value);
void  __attribute__((used, noinline, target("no-sse,fpmath=387")))
ulod_on_build_cmd_pre(void *p_comp);

/* ---- Assembly stubs (GCC -masm=intel -m32) -------------------------- */
__asm__(
".text\n"

/* B1 + Smart Unit LOD (0x508A60: __userpurge(edi=comp, esi=p_slot, [esp+4]=f_dist, [esp+8]=f_bias); ret 8) */
".globl _ulod_b1_stub\n"
"_ulod_b1_stub:\n"
"    cmp  dword ptr [_g_ulod_smart_active], 0\n"
"    jne  1f\n"
"    cmp  dword ptr [_g_ulod_b1_active], 0\n"
"    je   2f\n"
"    xor  eax, eax\n"
"    ret  8\n"
"1:\n"
"    push dword ptr [esp+4]\n"
"    push esi\n"
"    call _ulod_calc_unit_lod\n"
"    add  esp, 8\n"
"    ret  8\n"
"2:\n"
"    jmp  dword ptr [_g_ulod_tramp_b1]\n"

/* Smart Shadow LOD (0x508B70: __userpurge(edi=comp, esi=p_slot, [esp+4]=f_dist, [esp+8]=f_bias); ret 8) */
".globl _ulod_shlod_stub\n"
"_ulod_shlod_stub:\n"
"    cmp  dword ptr [_g_ulod_smart_active], 0\n"
"    je   1f\n"
"    push dword ptr [esp+4]\n"
"    push esi\n"
"    call _ulod_calc_shadow_lod\n"
"    add  esp, 8\n"
"    ret  8\n"
"1:\n"
"    jmp  dword ptr [_g_ulod_tramp_shlod]\n"

/* SSE2 Cubic Channel Sampler (0x66B280: __thiscall ecx=this, [esp+4]=ch, [esp+8]=val; returns st(0), ret 8) */
".globl _ulod_sample_cubic_stub\n"
"_ulod_sample_cubic_stub:\n"
"    push dword ptr [esp+8]\n"
"    push dword ptr [esp+8]\n"
"    push ecx\n"
"    call _ulod_sample_cubic_sse2\n"
"    add  esp, 12\n"
"    ret  8\n"

/* 4-Thread Worker Load Balancer pre-hook (0x505A90: __stdcall [esp+4]=p_comp; callee is no-sse) */
".globl _ulod_hook_wkbal_buildcmd\n"
"_ulod_hook_wkbal_buildcmd:\n"
"    pushad\n"
"    push dword ptr [esp+36]\n"
"    call _ulod_on_build_cmd_pre\n"
"    add  esp, 4\n"
"    popad\n"
"    jmp  dword ptr [_g_ulod_tramp_buildcmd]\n"
);

/* ---- C Implementations ---------------------------------------------- */
static inline int ulod_is_player_or_officer_act(const uint8_t *act)
{
    uint32_t cap;
    int eid;
    const uint8_t *p1;

    if (!sm5_is_valid_ptr(act))
        return 0;

    /* Player 1P/2P (state_flags & 3): always LOD 0 */
    if ((*(const uint32_t *)(act + 0xE8u) & 3u) != 0u)
        return 1;

    /* Squad leaders / named officers (subofficer_states[id].n_bit_slot == 0): always LOD 0 */
    eid = (int)*(const int16_t *)(act + 0x38u);
    cap = gfx_unitcap_get_cap();
    if (eid >= 0 && (uint32_t)eid < cap) {
        p1 = (const uint8_t *)gfx_unitcap_get_p1_states();
        if (!p1 && g_va.unit.dat_stage_ctx_ptr) {
            const uint8_t *sc = *(const uint8_t *const *)g_va.unit.dat_stage_ctx_ptr;
            if (sm5_is_valid_ptr(sc))
                p1 = sc + ULOD_P1_STATES_STOCK_OFF;
        }
        if (sm5_is_valid_ptr(p1) &&
            *(const uint32_t *)(p1 + (uint32_t)eid * ULOD_SZ_P1_STATE + 0x18u) == 0u)
            return 1;
    }
    return 0;
}

int __attribute__((used, noinline, force_align_arg_pointer))
ulod_calc_unit_lod(const void *p_slot_ptr, float f_dist)
{
    const uint8_t *slot = (const uint8_t *)p_slot_ptr;
    uint32_t max_lvl;
    const uint8_t *act;
    float d, thr1, thr2;
    int prev_lvl;

    if (!g_ulod_smart_active || !sm5_is_valid_ptr(slot))
        return 0;
    max_lvl = slot[0x56Fu];
    if (max_lvl == 0u)
        return 0;
    act = *(const uint8_t *const *)(slot + 0x70u);
    if (ulod_is_player_or_officer_act(act))
        return 0;

    d = f_dist;
    if (d <= 0.0f && sm5_is_valid_ptr(act) && g_dist_fallback) {
        float bd = 0.0f;
        if (g_dist_fallback(act, &bd))
            d = bd;
    }
    if (!(d >= 0.0f))
        return 0;

    prev_lvl = (int)(int8_t)slot[0x569u];
    thr1 = (prev_lvl >= 1) ? (g_cfg_lod1_dist - 150.0f) : g_cfg_lod1_dist;
    thr2 = (prev_lvl >= 2) ? (g_cfg_lod2_dist - 150.0f) : g_cfg_lod2_dist;

    if (max_lvl >= 2u && d >= thr2)
        return 2;
    if (d >= thr1)
        return 1;
    return 0;
}

int __attribute__((used, noinline, force_align_arg_pointer))
ulod_calc_shadow_lod(const void *p_slot_ptr, float f_dist)
{
    const uint8_t *slot = (const uint8_t *)p_slot_ptr;
    const uint8_t *act;
    float d;

    if (!g_ulod_smart_active || !sm5_is_valid_ptr(slot) || slot[0x56Fu] == 0u)
        return 0;
    act = *(const uint8_t *const *)(slot + 0x70u);
    if (sm5_is_valid_ptr(act) && (*(const uint32_t *)(act + 0xE8u) & 3u) != 0u)
        return 0;

    d = f_dist;
    if (d <= 0.0f && sm5_is_valid_ptr(act) && g_dist_fallback) {
        float bd = 0.0f;
        if (g_dist_fallback(act, &bd))
            d = bd;
    }
    if (d >= g_cfg_shlod_dist)
        return 1;
    return 0;
}

/* Pure SSE2 drop-in replacement for Cubic Channel Sampler (0x66B280).
 * Preserves exact binary-search bounds and cubic Horner evaluation. */
float __attribute__((used, noinline, force_align_arg_pointer))
ulod_sample_cubic_sse2(const uint32_t *self, int ch, float value)
{
    int count = (int)self[2 * ch + 1];
    uint32_t off = self[2 * ch + 2];
    const float *base = (const float *)(self + 4u * ((uint32_t)count + off));
    int n = count;
    const float *p = base + ((n - 1) >> 1);
    float t;
    const float *c;

    while (n > 2) {
        if (*p <= value) {
            n >>= 1;
            p += (n + 1) >> 1;
        } else {
            n = (n - 1) >> 1;
            p -= 1 + (n >> 1);
        }
    }
    if (n == 2 && *p <= value)
        p++;
    if (*p <= value)
        p++;

    if (p <= base) {
        t = value / *p;
    } else {
        float prev = p[-1];
        t = (value - prev) / (*p - prev);
    }
    c = (const float *)(self + 4u * (off + (uint32_t)(p - base)));
    return ((c[0] * t + c[1]) * t + c[2]) * t + c[3];
}

/* Pure integer (no-sse) 4-thread worker channel load balancer.
 * Keeps parent-child attachment chains (horse -> rider -> weapon) on the same
 * FIFO worker thread to prevent cross-thread bone-matrix races. */
void __attribute__((used, noinline, target("no-sse,fpmath=387")))
ulod_on_build_cmd_pre(void *p_comp)
{
    uint8_t *comp = (uint8_t *)p_comp;
    uint8_t *head;
    uint8_t *node;
    uint32_t load[4] = { 0u, 0u, 0u, 0u };
    uint32_t idx = 0u;
    int has_attached = 0;

    if (!sm5_is_valid_ptr(comp))
        return;
    head = *(uint8_t *const *)(comp + 0xF7F78u);

    for (node = head; sm5_is_valid_ptr(node) && idx < 4096u; idx++) {
        uintptr_t u44 = *(const uintptr_t *)(node + 0x44u);
        if (u44 == 0u) {
            uint32_t best = 0u;
            uint32_t w;
            uint8_t lod = node[0x568u];
            if (load[1] < load[best]) best = 1u;
            if (load[2] < load[best]) best = 2u;
            if (load[3] < load[best]) best = 3u;

            node[0x56Du] = (uint8_t)best;

            w = (lod == 0u) ? 3u : ((lod == 1u) ? 2u : 1u);
            if (*(const uintptr_t *)(node + 0x64u) != 0u)
                w += 4u; /* cloth simulation */
            if (*(const uintptr_t *)(node + 0x558u) != 0u)
                w += 1u; /* attached weapon slot 0 */
            if (*(const uintptr_t *)(node + 0x55Cu) != 0u)
                w += 1u; /* attached weapon slot 1 */
            load[best] += w;
        } else {
            has_attached = 1;
        }
        node = *(uint8_t *const *)(node + 0x6Cu);
    }

    if (has_attached) {
        idx = 0u;
        for (node = head; sm5_is_valid_ptr(node) && idx < 4096u; idx++) {
            uintptr_t u44 = *(const uintptr_t *)(node + 0x44u);
            if (u44 != 0u) {
                const uint8_t *root = node;
                uint32_t hop;
                for (hop = 0u; hop < 4u; hop++) {
                    uintptr_t p44 = *(const uintptr_t *)(root + 0x44u);
                    if (p44 < 0x10034u || !sm5_is_user_ptr(p44))
                        break;
                    root = (const uint8_t *)(p44 - 0x34u);
                }
                node[0x56Du] = (uint8_t)(root[0x56Du] & 3u);
            }
            node = *(uint8_t *const *)(node + 0x6Cu);
        }
    }

    g_wkbal_calls++;
}

/* ---- Public API ----------------------------------------------------- */
void gfx_unit_lod_register_params(void)
{
    sm5_param_register_list(k_unit_lod_params, SM5_ARRAY_LEN(k_unit_lod_params));
}

int gfx_unit_lod_is_smart_active(void)
{
    return g_ulod_smart_active;
}

void gfx_unit_lod_set_dist_fallback(gfx_unit_dist_fn_t fn)
{
    g_dist_fallback = fn;
}

int gfx_unit_lod_install(void)
{
    static const uint8_t k_lod_exp[10]   = { 0x83, 0xEC, 0x08, 0x80, 0x3D, 0, 0, 0, 0, 0x00 };
    static const uint8_t k_lod_msk[10]   = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0, 0xFF };
    static const uint8_t k_cubic_exp[5]  = { 0x51, 0x8B, 0x44, 0x24, 0x08 };
    static const uint8_t k_wk_exp[6]     = { 0x51, 0x53, 0x8B, 0x5C, 0x24, 0x0C };
    static const uint8_t k_nosleep_exp[6]= { 0x6A, 0x00, 0x8B, 0xF8, 0xFF, 0xD5 };
    static const uint8_t k_nosleep_pat[6]= { 0x8B, 0xF8, 0x90, 0x90, 0x90, 0x90 };
    int b1_ok = 0, shlod_ok = 0, cubic_ok = 0, wkbal_ok = 0;

    ulod_clamp_thresholds();
    g_ulod_b1_active = (g_cfg_force_high_lod != 0) ? 1 : 0;
    if (g_cfg_smart_lod < 0)
        g_ulod_smart_active = (gfx_unitcap_get_cap() > 150u) ? 1 : 0;
    else
        g_ulod_smart_active = (g_cfg_smart_lod != 0) ? 1 : 0;

    /* 1. B1 / Smart Unit LOD (0x508A60) — always detour so live toggle works symmetrically */
    if (g_va.unit.fn_unit_calc_vis_lvl) {
        if (sm5_hook_install_detour(g_va.unit.fn_unit_calc_vis_lvl, k_lod_exp, k_lod_msk,
                                    10u, (void *)ulod_b1_stub,
                                    &g_ulod_tramp_b1, "unit.b1_ulod")) {
            b1_ok = 1;
        }
    }

    /* 2. Smart Shadow LOD (0x508B70) — always detour so live toggle works symmetrically */
    if (g_va.unit.fn_unit_calc_sh_lod) {
        if (sm5_hook_install_detour(g_va.unit.fn_unit_calc_sh_lod, k_lod_exp, k_lod_msk,
                                    10u, (void *)ulod_shlod_stub,
                                    &g_ulod_tramp_shlod, "unit.shlod")) {
            shlod_ok = 1;
        }
    }

    /* 3. SSE2 Cubic Channel Sampler (0x66B280) */
    if (g_cfg_sse_cubic && g_va.unit.fn_sample_cubic_ch) {
        if (sm5_hook_install_replace(g_va.unit.fn_sample_cubic_ch, k_cubic_exp, NULL,
                                     5u, (void *)ulod_sample_cubic_stub, "unit.sse_cubic")) {
            cubic_ok = 1;
        }
    }

    /* 4. 4-Thread Worker Load Balancer (0x505A90) + Worker NoSleep (0x688DE9) — atomic pre-flight */
    if (g_cfg_wkbal && g_va.unit.fn_comp_build_cmd && g_va.unit.va_wk_nosleep) {
        if (sm5_hook_verify_masked(g_va.unit.fn_comp_build_cmd, k_wk_exp, NULL, 6u) &&
            sm5_hook_verify_masked(g_va.unit.va_wk_nosleep, k_nosleep_exp, NULL, 6u)) {
            if (sm5_hook_install_detour(g_va.unit.fn_comp_build_cmd, k_wk_exp, NULL, 6u,
                                        (void *)ulod_hook_wkbal_buildcmd,
                                        &g_ulod_tramp_buildcmd, "unit.wkbal_cmd")) {
                if (sm5_hook_patch_masked(g_va.unit.va_wk_nosleep, k_nosleep_exp, NULL,
                                          k_nosleep_pat, 6u, "unit.wk_nosleep")) {
                    wkbal_ok = 1;
                }
            }
        } else {
            SM5_LOGW("unit_lod", "WorkerLoadBalance pre-flight mismatch (skipped atomically)");
        }
    }

    SM5_LOGI("unit_lod", "B1=%d(on=%d) smart=%d(%.0f/%.0f/sh=%.0f sh_hook=%d) sse_cubic=%d wkbal=%d",
             b1_ok, g_ulod_b1_active, g_ulod_smart_active,
             (double)g_cfg_lod1_dist, (double)g_cfg_lod2_dist, (double)g_cfg_shlod_dist,
             shlod_ok, cubic_ok, wkbal_ok);
    return 1;
}
