/* ============================================================================
 * draw_dist.c - Scene Draw Distance, Quality Zone, Tree Fade & AF16x
 *
 * Zero hardcoded VAs — all target addresses come from g_va.gfx.*.
 * Zero background polling threads, zero hot-path logging, zero XMM overhead.
 * ============================================================================ */
#include "draw_dist.h"
#include "slot_pools.h"
#include "sm5_hook.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"
#include <string.h>

/* ---- Configurable Parameters ([Scene]) ---- */
static int   g_aniso             = 16;       /* G2: 0=off, 1..16 */
static float g_grid_dist_a       = 150000.0f;/* B20 A-list (buildings) */
static float g_grid_dist_b       = 40000.0f; /* B20 B-list (sky/clouds - keep 40000!) */
static float g_obj_dist          = 150000.0f;/* B22 stage object activation radius */
static float g_obj_inv           = 1.0f / 150000.0f;
static int   g_grid_all          = 1;        /* B24 clipmap cell-gate bypass (A+B) */
static int   g_grid_all_aux      = 0;        /* B24 aux +176C (caution: behind-cam) */
static int   g_obj_ladder_off    = 1;        /* B61 disable 6-tier object ladder */
static int   g_oq4_dist_zero     = 1;        /* OQ#4 ComputeDistanceZone(0.0f) */
static int   g_b45_zone_fallback = 1;        /* B45 pure-ASM v0-null fallback */
static float g_tree_fade_dist    = 150000.0f;/* B62 user config (0 = vanilla 6000) */
static float g_b62_eff_dist      = 150000.0f;/* B62 effective fade dist written to scene */
static float g_b62_eff_inv       = 1.0f / 150000.0f;
static int   g_mat_arena_kb      = 192;      /* B29 fallback when slot_pools is off */

static void on_obj_dist_changed(const sm5_param_t *p)
{
    (void)p;
    if (g_obj_dist < 1000.0f) g_obj_dist = 1000.0f;
    g_obj_inv = 1.0f / g_obj_dist;
}

static void sync_tree_fade_eff(void)
{
    float d = (g_tree_fade_dist > 0.0f) ? g_tree_fade_dist : 6000.0f;
    g_b62_eff_dist = d;
    g_b62_eff_inv  = 1.0f / d;
}

static void on_tree_fade_changed(const sm5_param_t *p)
{
    (void)p;
    sync_tree_fade_eff();
}

static const char *const k_aniso_names[] = { "Vanilla", "1x", "2x", "4x", "8x", "16x" };
static const int         k_aniso_vals[]  = { 0, 1, 2, 4, 8, 16 };

static const sm5_param_t k_draw_dist_params[] = {
    {
        .section = "Scene", .key = "Anisotropy", .env_alias = "SM5GFX_ANISO",
        .label = "Anisotropic Filtering",
        .tooltip = "Force D3DSAMP_MAXANISOTROPY (0=vanilla, 1..16; floors LUT so Alt-Tab preserves AF)",
        .type = SM5_PARAM_ENUM, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_aniso, .def_val = 16, .min_val = 0, .max_val = 16, .step = 1,
        .enum_names = k_aniso_names, .enum_count = 6, .enum_values = k_aniso_vals
    },
    {
        .section = "Scene", .key = "GridScanDistA", .env_alias = "SM5GFX_GRIDDIST",
        .label = "Building Scan Distance",
        .tooltip = "Model grid A-list scan cut-off for distant buildings (vanilla 40000, recommended 150000)",
        .type = SM5_PARAM_FLOAT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_NONE,
        .value_ptr = &g_grid_dist_a, .def_val = 150000.0, .min_val = 40000.0, .max_val = 300000.0, .step = 5000.0
    },
    {
        .section = "Scene", .key = "GridScanDistB", .env_alias = "SM5GFX_GRIDDISTB",
        .label = "Sky/Cloud Scan Distance",
        .tooltip = "Model grid B-list (sky/clouds); MUST stay 40000 or clouds squash into vertical streaks",
        .type = SM5_PARAM_FLOAT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_grid_dist_b, .def_val = 40000.0, .min_val = 40000.0, .max_val = 150000.0, .step = 5000.0
    },
    {
        .section = "Scene", .key = "ObjectDrawDist", .env_alias = "SM5GFX_OBJDIST",
        .label = "Stage Object Activation Distance",
        .tooltip = "Stage object hard activation cap (scene+0x2B53C, vanilla 40000, recommended 150000)",
        .type = SM5_PARAM_FLOAT, .apply = SM5_APPLY_STAGE_RELOAD, .flags = SM5_PF_NONE,
        .value_ptr = &g_obj_dist, .def_val = 150000.0, .min_val = 40000.0, .max_val = 300000.0, .step = 5000.0,
        .on_change = on_obj_dist_changed
    },
    {
        .section = "Scene", .key = "GridAllCells", .env_alias = "SM5GFX_GRIDALL",
        .label = "Unlock Clipmap Cell Masks",
        .tooltip = "Mark all A/B clipmap cells so distant buildings are not culled by coarse grid masks",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_grid_all, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Scene", .key = "GridAllAux", .env_alias = "SM5GFX_GRIDALL2",
        .label = "Unlock Aux Grid Mask (+176C)",
        .tooltip = "Diagnostic only: admits behind-camera objects; keep 0 for normal play",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_grid_all_aux, .def_val = 0, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Scene", .key = "DisableObjectLadder", .env_alias = "SM5GFX_OBJDRAW",
        .label = "Disable 6-Tier Object Distance Ladder",
        .tooltip = "Bypass per-tier object distance ladder so activation is limited only by ObjectDrawDist",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_obj_ladder_off, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Scene", .key = "ObjectMaxQualityZone", .env_alias = "SM5GFX_OLDQUAL",
        .label = "Force Distance Zone 0 (OQ#4)",
        .tooltip = "Pass distance=0 to ComputeDistanceZone so props keep full detail at all distances",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_oq4_dist_zero, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Scene", .key = "ObjectZoneFallback", .env_alias = "SM5GFX_ZONEFALLBACK",
        .label = "Null-Variant Zone Fallback (B45)",
        .tooltip = "Pure-ASM fallback: select zone 0 when variant-0 exists, else keep computed zone",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_b45_zone_fallback, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Scene", .key = "TreeFadeDist", .env_alias = "SM5GFX_TREEDIST",
        .label = "Tree/Grass Fade Distance",
        .tooltip = "C-slot tree/grass fade radius (vanilla 6000; 150000 removes pop-in without sort-bucket collapse; 0=vanilla)",
        .type = SM5_PARAM_FLOAT, .apply = SM5_APPLY_STAGE_RELOAD, .flags = SM5_PF_NONE,
        .value_ptr = &g_tree_fade_dist, .def_val = 150000.0, .min_val = 0.0, .max_val = 300000.0, .step = 5000.0,
        .on_change = on_tree_fade_changed
    },
    {
        .section = "Scene", .key = "MatrixArenaKB", .env_alias = "SM5GFX_MATARENA",
        .label = "Fallback Matrix Arena (KiB)",
        .tooltip = "Single-view matrix arena size when SlotPools is disabled (vanilla 64, recommended 192; 0=vanilla)",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_mat_arena_kb, .def_val = 192, .min_val = 0, .max_val = 384, .step = 16
    }
};

void gfx_draw_dist_register_params(void)
{
    sm5_param_register_list(k_draw_dist_params, SM5_ARRAY_LEN(k_draw_dist_params));
}

/* ---- Runtime targets for pure-ASM stubs (0 hardcoded VAs, 0 XMM touched) ---- */
static uintptr_t g_oq4_fn_va   __attribute__((used)) = 0u;
static uintptr_t g_b62_ret_va  __attribute__((used)) = 0u;
static float    *g_b62_dist_p  __attribute__((used)) = &g_b62_eff_dist;
static float    *g_b62_inv_p   __attribute__((used)) = &g_b62_eff_inv;

/* OQ#4 (0x494E23): E8 rel32 replacement.
 * Entered via E8 call from 0x494E23: [esp]=ret_addr (0x494E28), [esp+4]=float dist,
 * [esp+8]=arg2. Callee RG_SceneObj_ComputeDistanceZone_R2 is __stdcall (ret 8).
 * Zero [esp+4] and tail-jump directly to fn_compute_dist_zone (0 XMM touched!). */
static void __attribute__((naked)) stub_oq4_dist_zero(void)
{
    __asm__ __volatile__(
        "mov  dword ptr [esp+4], 0\n\t"
        "jmp  dword ptr [%P[fn]]\n\t"
        : : [fn]"i"(&g_oq4_fn_va)
    );
}

/* B62 (0x490CFF): replaces 8B `movss [edi+2B51Ch], xmm0` in RG_Stage_InitMain_R26.
 * Pure GPR stub: writes g_tree_fade_dist to [edi+2B518h] and g_tree_fade_inv to
 * [edi+2B51Ch], preserving all regs/flags and touching ZERO XMM registers. */
static void __attribute__((naked)) stub_b62_tree_fade(void)
{
    __asm__ __volatile__(
        "push eax\n\t"
        "mov  eax, dword ptr [%P[dp]]\n\t"
        "mov  eax, dword ptr [eax]\n\t"
        "mov  dword ptr [edi+0x2B518], eax\n\t"
        "mov  eax, dword ptr [%P[ip]]\n\t"
        "mov  eax, dword ptr [eax]\n\t"
        "mov  dword ptr [edi+0x2B51C], eax\n\t"
        "pop  eax\n\t"
        "jmp  dword ptr [%P[ret]]\n\t"
        : : [dp]"i"(&g_b62_dist_p),
            [ip]"i"(&g_b62_inv_p),
            [ret]"i"(&g_b62_ret_va)
    );
}

/* ---- Sub-patch installers ---- */

static int install_g2_aniso(void)
{
    static const uint8_t  k_exp_push1[2] = { 0x6A, 0x01 };
    static const uint32_t k_exp_lut[8]   = { 1u, 2u, 4u, 6u, 8u, 10u, 12u, 16u };
    uint8_t pat[2];
    int imm_ok = 0, lut_ok = 0, i;

    if (g_aniso <= 0)
        return 0;
    if (g_aniso > 16)
        g_aniso = 16;

    pat[0] = 0x6Au;
    pat[1] = (uint8_t)g_aniso;
    if (g_va.gfx.va_g2_opt57 &&
        sm5_hook_patch_masked(g_va.gfx.va_g2_opt57, k_exp_push1, NULL, pat, 2u, "gfx.g2_opt57"))
        imm_ok++;
    if (g_va.gfx.va_g2_apply_vid &&
        sm5_hook_patch_masked(g_va.gfx.va_g2_apply_vid, k_exp_push1, NULL, pat, 2u, "gfx.g2_apply_vid"))
        imm_ok++;

    if (g_va.gfx.dat_g2_aniso_lut) {
        for (i = 0; i < 8; i++) {
            uintptr_t va = g_va.gfx.dat_g2_aniso_lut + (uintptr_t)i * 4u;
            uint32_t cur = *(const uint32_t *)va;
            if (cur != k_exp_lut[i]) {
                SM5_LOGW("scene", "G2 LUT[%d] @ 0x%08X = %u (expected %u), skipped",
                         i, (unsigned)va, cur, k_exp_lut[i]);
                continue;
            }
            if (cur >= (uint32_t)g_aniso) {
                lut_ok++;
                continue;
            }
            {
                uint32_t want = (uint32_t)g_aniso;
                if (sm5_hook_write_bytes(va, &want, 4u, "gfx.g2_aniso_lut", SM5_HOOK_FLAG_NONE))
                    lut_ok++;
            }
        }
    }

    SM5_LOGI("scene", "G2 AF%dx armed (imm=%d/2, LUT=%d/8 floored)", g_aniso, imm_ok, lut_ok);
    return (imm_ok > 0 || lut_ok > 0) ? 1 : 0;
}

static int install_b20_grid_dist(void)
{
    static const uint8_t k_exp[8]  = { 0xF3, 0x0F, 0x10, 0x2D, 0, 0, 0, 0 };
    static const uint8_t k_mask[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0 };
    uint8_t pat[8];
    uint32_t addr;
    int ok = 0;

    /* Always retarget A-list operand so SM5_APPLY_LIVE works from 40000->150000 (0 ns overhead). */
    if (g_va.gfx.va_b20_grid_a) {
        if (!g_va.gfx.dat_f40000 ||
            sm5_hook_verify_abs32_operand(g_va.gfx.va_b20_grid_a, 4u, g_va.gfx.dat_f40000)) {
            memcpy(pat, k_exp, 4u);
            addr = (uint32_t)(uintptr_t)&g_grid_dist_a;
            memcpy(pat + 4, &addr, 4u);
            if (sm5_hook_patch_masked(g_va.gfx.va_b20_grid_a, k_exp, k_mask, pat, 8u, "gfx.b20_grid_a"))
                ok++;
        }
    }
    if (g_grid_dist_b != 40000.0f && g_va.gfx.va_b20_grid_b) {
        if (!g_va.gfx.dat_f40000 ||
            sm5_hook_verify_abs32_operand(g_va.gfx.va_b20_grid_b, 4u, g_va.gfx.dat_f40000)) {
            memcpy(pat, k_exp, 4u);
            addr = (uint32_t)(uintptr_t)&g_grid_dist_b;
            memcpy(pat + 4, &addr, 4u);
            if (sm5_hook_patch_masked(g_va.gfx.va_b20_grid_b, k_exp, k_mask, pat, 8u, "gfx.b20_grid_b"))
                ok++;
        }
    }
    return ok;
}

static int install_b22_obj_dist(void)
{
    static const uint8_t k_exp[8]  = { 0xF3, 0x0F, 0x10, 0x05, 0, 0, 0, 0 };
    static const uint8_t k_mask[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0 };
    uint8_t orig_dist[8];
    uint8_t pat[8];
    uint32_t addr;

    if (g_obj_dist < 1000.0f)
        g_obj_dist = 1000.0f;
    g_obj_inv = 1.0f / g_obj_dist;

    if (!g_va.gfx.va_b22_obj_dist || !g_va.gfx.va_b22_obj_inv)
        return 0;

    /* Pre-verify BOTH sites atomically before writing either (keeps dist & 1/dist paired). */
    if (!sm5_hook_verify_masked(g_va.gfx.va_b22_obj_dist, k_exp, k_mask, 8u) ||
        !sm5_hook_verify_masked(g_va.gfx.va_b22_obj_inv,  k_exp, k_mask, 8u))
        return 0;
    if (g_va.gfx.dat_f40000 &&
        !sm5_hook_verify_abs32_operand(g_va.gfx.va_b22_obj_dist, 4u, g_va.gfx.dat_f40000))
        return 0;
    if (g_va.gfx.dat_finv40000 &&
        !sm5_hook_verify_abs32_operand(g_va.gfx.va_b22_obj_inv, 4u, g_va.gfx.dat_finv40000))
        return 0;

    memcpy(orig_dist, (const void *)g_va.gfx.va_b22_obj_dist, 8u);
    memcpy(pat, k_exp, 4u);
    addr = (uint32_t)(uintptr_t)&g_obj_dist;
    memcpy(pat + 4, &addr, 4u);
    if (!sm5_hook_patch_masked(g_va.gfx.va_b22_obj_dist, k_exp, k_mask, pat, 8u, "gfx.b22_obj_dist"))
        return 0;

    addr = (uint32_t)(uintptr_t)&g_obj_inv;
    memcpy(pat + 4, &addr, 4u);
    if (!sm5_hook_patch_masked(g_va.gfx.va_b22_obj_inv, k_exp, k_mask, pat, 8u, "gfx.b22_obj_inv")) {
        sm5_hook_write_bytes(g_va.gfx.va_b22_obj_dist, orig_dist, 8u, "gfx.b22_rb", SM5_HOOK_ALLOW_OVERLAP);
        return 0;
    }
    return 1;
}

static int install_b24_grid_all(void)
{
    static const uint8_t k_exp[2] = { 0x6A, 0x00 };
    static const uint8_t k_pat[2] = { 0x6A, 0xFF };
    int ok = 0;

    if (!g_grid_all)
        return 0;
    if (g_va.gfx.va_b24_grid_a)
        ok += sm5_hook_patch_masked(g_va.gfx.va_b24_grid_a, k_exp, NULL, k_pat, 2u, "gfx.b24_grid_a");
    if (g_va.gfx.va_b24_grid_b)
        ok += sm5_hook_patch_masked(g_va.gfx.va_b24_grid_b, k_exp, NULL, k_pat, 2u, "gfx.b24_grid_b");
    if (g_grid_all_aux && g_va.gfx.va_b24_grid_a2)
        ok += sm5_hook_patch_masked(g_va.gfx.va_b24_grid_a2, k_exp, NULL, k_pat, 2u, "gfx.b24_grid_a2");
    return ok;
}

static int install_b45_pure_asm(void)
{
    /* Replaces 6B `mov edi, [dat_dist_zone]` @ 0x494E5E with a jump to a 21B
     * pure-assembly arena stub:
     *   xor   edi, edi
     *   cmp   dword ptr [esi+0x140], 0
     *   cmove edi, dword ptr [relocated_dat_dist_zone]
     *   jmp   va_b45_zone_load + 6
     * IDA verified: 0x494E64 immediately runs `test edi, edi` (overwrites EFLAGS).
     * Zero C calls, zero XMM touched, multi-EXE relocated VA! */
    static const uint8_t k_exp[6]  = { 0x8B, 0x3D, 0, 0, 0, 0 };
    static const uint8_t k_mask[6] = { 0xFF, 0xFF, 0, 0, 0, 0 };
    uintptr_t va = g_va.gfx.va_b45_zone_load;
    uintptr_t zone_va = g_va.gfx.dat_dist_zone;
    uint8_t *stub;
    uint8_t jmp6[6];
    int32_t rel;

    if (!g_b45_zone_fallback || !va || !zone_va)
        return 0;
    if (!sm5_hook_verify_masked(va, k_exp, k_mask, 6u) ||
        !sm5_hook_verify_abs32_operand(va, 2u, zone_va))
        return 0;

    stub = sm5_hook_arena_alloc(24u);
    if (!stub)
        return 0;

    /* xor edi, edi (2B) */
    stub[0] = 0x31u; stub[1] = 0xFFu;
    /* cmp dword ptr [esi+0x140], 0 (7B) */
    stub[2] = 0x83u; stub[3] = 0xBEu;
    stub[4] = 0x40u; stub[5] = 0x01u; stub[6] = 0x00u; stub[7] = 0x00u;
    stub[8] = 0x00u;
    /* cmove edi, dword ptr [zone_va] (7B) */
    stub[9] = 0x0Fu; stub[10] = 0x44u; stub[11] = 0x3Du;
    {
        uint32_t z32 = (uint32_t)zone_va;
        memcpy(stub + 12, &z32, 4u);
    }
    /* jmp va + 6 (5B) */
    stub[16] = 0xE9u;
    rel = (int32_t)((va + 6u) - ((uintptr_t)stub + 21u));
    memcpy(stub + 17, &rel, 4u);
    FlushInstructionCache(GetCurrentProcess(), stub, 21u);

    jmp6[0] = 0xE9u;
    rel = (int32_t)((uintptr_t)stub - (va + 5u));
    memcpy(jmp6 + 1, &rel, 4u);
    jmp6[5] = 0x90u;

    return sm5_hook_patch_masked(va, k_exp, k_mask, jmp6, 6u, "gfx.b45_zone_fallback");
}

static int install_b62_tree_fade(void)
{
    static const uint8_t k_exp[8] = { 0xF3, 0x0F, 0x11, 0x87, 0x1C, 0xB5, 0x02, 0x00 };
    uintptr_t va = g_va.gfx.va_b62_tree_store;
    uint8_t jmp8[8];
    int32_t rel;

    if (!va)
        return 0;
    /* Always install pure-GPR hook (runs once per stage load; 0 = vanilla 6000.0f)
     * so TreeFadeDist (SM5_APPLY_STAGE_RELOAD) works reliably in both directions. */
    sync_tree_fade_eff();
    g_b62_ret_va = va + 8u;

    jmp8[0] = 0xE9u;
    rel = (int32_t)((uintptr_t)stub_b62_tree_fade - (va + 5u));
    memcpy(jmp8 + 1, &rel, 4u);
    jmp8[5] = 0x90u; jmp8[6] = 0x90u; jmp8[7] = 0x90u;

    return sm5_hook_patch_masked(va, k_exp, NULL, jmp8, 8u, "gfx.b62_tree_fade");
}

static int install_b29_mat_arena_fallback(void)
{
    static const uint8_t k_exp_push[5] = { 0x68, 0x00, 0x00, 0x01, 0x00 };
    static const uint8_t k_exp_and[5]  = { 0x25, 0x00, 0x00, 0x01, 0x00 };
    uint32_t size;
    uint8_t pat[5];
    int i, ok = 0;

    if (g_mat_arena_kb <= 0 || gfx_slot_pools_owns_mat_arena())
        return 0;

    size = (uint32_t)g_mat_arena_kb * 1024u;
    for (i = 0; i < 4; i++) {
        uintptr_t va = g_va.gfx.va_b80_arena[i];
        const uint8_t *exp = (i & 1) ? k_exp_and : k_exp_push;
        if (!va) continue;
        memcpy(pat, exp, 5u);
        memcpy(pat + 1, &size, 4u);
        ok += sm5_hook_patch_masked(va, exp, NULL, pat, 5u, "gfx.b29_mat_arena");
    }
    return ok == 4;
}

int gfx_draw_dist_install(void)
{
    int g2_ok = 0, b20_ok = 0, b22_ok = 0, b24_ok = 0;
    int b61_ok = 0, oq4_ok = 0, b45_ok = 0, b62_ok = 0, b29_ok = 0;

    g2_ok  = install_g2_aniso();
    b20_ok = install_b20_grid_dist();
    b22_ok = install_b22_obj_dist();
    b24_ok = install_b24_grid_all();

    /* B61: disable 6-tier object distance ladder */
    if (g_obj_ladder_off && g_va.gfx.va_b61_ladder) {
        static const uint8_t k_exp[5] = { 0xBB, 0x06, 0x00, 0x00, 0x00 };
        static const uint8_t k_pat[5] = { 0xBB, 0x00, 0x00, 0x00, 0x00 };
        b61_ok = sm5_hook_patch_masked(g_va.gfx.va_b61_ladder, k_exp, NULL, k_pat, 5u, "gfx.b61_obj_ladder");
    }

    /* OQ#4: ComputeDistanceZone(0.0f) */
    if (g_oq4_dist_zero && g_va.gfx.va_oq4_call && g_va.gfx.fn_compute_dist_zone) {
        g_oq4_fn_va = g_va.gfx.fn_compute_dist_zone;
        oq4_ok = sm5_hook_patch_rel_call(g_va.gfx.va_oq4_call, (void *)stub_oq4_dist_zero,
                                         g_va.gfx.fn_compute_dist_zone, NULL, "gfx.oq4_dist_zero");
    }

    b45_ok = install_b45_pure_asm();
    b62_ok = install_b62_tree_fade();
    b29_ok = install_b29_mat_arena_fallback();

    SM5_LOGI("scene", "DrawDist armed (AF=%d B20=%d B22=%d B24=%d B61=%d OQ4=%d B45=%d B62=%.0f B29=%d)",
             g2_ok ? g_aniso : 0, b20_ok, b22_ok, b24_ok, b61_ok, oq4_ok, b45_ok,
             b62_ok ? (double)g_tree_fade_dist : 0.0, b29_ok);
    return 1;
}

void gfx_draw_dist_shutdown(void)
{
    /* Pure boot-time patches / arena stubs; no dynamic resources to free. */
}
