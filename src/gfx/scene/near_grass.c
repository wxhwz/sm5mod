/* ============================================================================
 * near_grass.c - B73: Remove <2000 Near-Hide for COpl Tier-0 Objects
 * ============================================================================ */
#include "near_grass.h"
#include "sm5_hook.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include <string.h>

static int g_near_grass_enable = 1;
static int g_near_grass_active = 0;

static const sm5_param_t k_near_grass_params[] = {
    {
        .section = "Scene", .key = "KeepNearGrass", .env_alias = "SM5GFX_CLOSERANGE",
        .label = "Keep Near Grass/Props (<2000u)",
        .tooltip = "Disable vanilla <2000u hide for COpl tier-0 ground foliage under camera/player feet",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_near_grass_enable, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    }
};

void gfx_near_grass_register_params(void)
{
    sm5_param_register_list(k_near_grass_params, SM5_ARRAY_LEN(k_near_grass_params));
}

int gfx_near_grass_is_active(void)
{
    return g_near_grass_active;
}

int gfx_near_grass_install(void)
{
    static const uint8_t k_exp[6]  = { 0x0F, 0x86, 0, 0, 0, 0 };
    static const uint8_t k_mask[6] = { 0xFF, 0xFF, 0, 0, 0, 0 };
    uintptr_t va  = g_va.gfx.va_b73_near_jbe;
    uintptr_t tgt = g_va.gfx.va_b73_near_target;
    uint8_t pat[6];
    int32_t cur_rel = 0, new_rel;

    g_near_grass_active = 0;
    if (!g_near_grass_enable)
        return 1;
    if (!va || !tgt)
        return 0;

    if (!sm5_hook_verify_masked(va, k_exp, k_mask, 6u))
        return 0;
    memcpy(&cur_rel, (const void *)(va + 2u), 4u);
    if ((uintptr_t)(va + 6u + (uintptr_t)cur_rel) != tgt) {
        SM5_LOGW("scene", "B73 near-grass target mismatch @ 0x%08X (got 0x%08X, want 0x%08X)",
                 (unsigned)va, (unsigned)(va + 6u + (uintptr_t)cur_rel), (unsigned)tgt);
        return 0;
    }

    new_rel = (int32_t)(tgt - (va + 5u));
    pat[0] = 0xE9u;
    memcpy(pat + 1, &new_rel, 4u);
    pat[5] = 0x90u;

    if (!sm5_hook_patch_masked(va, k_exp, k_mask, pat, 6u, "gfx.b73_near_grass"))
        return 0;

    g_near_grass_active = 1;
    SM5_LOGI("scene", "B73 near-grass armed @ 0x%08X -> 0x%08X", (unsigned)va, (unsigned)tgt);
    return 1;
}
