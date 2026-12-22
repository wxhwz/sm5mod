/* ============================================================================
 * fix_engine.c - Vanilla Engine Defect Fixes & BattleHeap 24MB Expansion
 * ============================================================================ */
#include "fix_engine.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_exe_detect.h"
#include <string.h>

#define FIX_MAP_COUNT_EXT         35u
#define FIX_BATTLEHEAP_POOL_BYTES 0x01800000u /* 24.00 MB (vanilla 0xBF6850 = 11.96 MB) */
#define FIX_BATTLEHEAP_ALLOC_SZ   (FIX_BATTLEHEAP_POOL_BYTES + 0x20u)

/* Weather bitmask per map_id: bit0=rain/w0, bit1=w1, bit2=w2, bit3=w3
 * Maps 0..22: verified from TW PC 0x00590C5B..0x00590DD4 disassembly.
 * Maps 23..34: verified from PS3 Empire 0x639088. */
static const uint8_t k_weather_flags_35[FIX_MAP_COUNT_EXT] = {
    0x00, 0x00, 0x00, 0x02, 0x00,
    0x02, 0x04, 0x00, 0x00, 0x01,
    0x04, 0x02, 0x01, 0x02, 0x04,
    0x08, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00,
    0x04, 0x02, 0x01, 0x00, 0x00,
    0x04, 0x00, 0x00, 0x02, 0x00, 0x04, 0x00
};

/* ---- Runtime parameters ---- */
static int g_cfg_enable_bugfixes = 1;
static int g_cfg_fix_4909fb   = 1;
static int g_cfg_fix_weather  = 1;
static int g_cfg_fix_grid     = 1;
static int g_cfg_fix_bases    = 1;
static int g_cfg_fix_variants = 1;
static int g_cfg_fix_water    = 1;
static int g_cfg_bheap_24mb   = 1;
static int g_cfg_fix_slotb    = 1;
static int g_cfg_fix_guard_tower_spawn = 1;

static const sm5_param_t k_fix_engine_params[] = {
    { "Fixes", "EnableBugFixes",   "SM5PORT_BUGFIX",  "Enable Engine Bug Fixes",
      "Master toggle for all vanilla engine defect fixes and BattleHeap 24 MB expansion",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_enable_bugfixes, 0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Fixes", "FixStageInitOob",  "SM5PORT_FIX4909", "Guard Stage Init OOB",
      "Guard RG_Stage_InitMain_R26 p_scene+0x28018[map_id] OOB write",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_fix_4909fb,   0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Fixes", "FixWeatherTable",  "SM5PORT_FIXWTH",  "35-Map Weather Table",
      "Replace unguarded 23-map stack weather table with bounds-checked 35-map table",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_fix_weather,  0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Fixes", "FixGridClamp",     "SM5PORT_FIXGRID", "SSE2 Clamped Grid Math",
      "Replace 6 x87 world->grid converters with NaN/negative-safe SSE2 clamp",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_fix_grid,     0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Fixes", "FixBaseGuards",    "SM5PORT_FIXBASE", "Guard Undefined Bases & Rows",
      "Prevent OOB base init, empty-base dummy-row clone, and seg4 20->24 truncation",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_fix_bases,    0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Fixes", "FixMusouVariants", "SM5PORT_FIXVAR",  "42-Slot Officer Variant Table",
      "Prevent StageCtx+0x71B68 overflow when >10 musou officers appear on a stage",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_fix_variants, 0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Fixes", "FixWaterRefl",     "SM5PORT_FIXWTR",  "Universal Water Reflection Fix",
      "Replace purple clear color with horizon sky, defer clip plane, clamp refl Y",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_fix_water,    0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Fixes", "BattleHeap24MB",   "SM5PORT_BHEAP24", "Expand BattleHeap to 24 MB",
      "Expand BattleHeap effect pool from 11.96 MB to 24.00 MB (prevents OOM crashes)",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_bheap_24mb,   0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Fixes", "FixSlotBSkipNull", "SM5GFX_SLOTB_SKIPNULL", "Skip Null Renderables in SlotB",
      "Retarget UpdateSlotsB null-renderable jz from abort-epilogue to next-ref so UpdateSlotAnim always runs",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_fix_slotb,    0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Fixes", "FixGuardTowerSpawn", "SM5PORT_FIXTOWER", "Prevent Guard Captain Tower Spawn",
      "Filter elevated watchtower cells from base ground spawn selection and block Guard Captain tower flag",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_fix_guard_tower_spawn, 0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
};

/* ---- Stats & Runtime VA bridges for asm stubs (0 hardcoded VAs) ---- */
volatile LONG g_fix_stat_4909fb       = 0;
volatile LONG g_fix_stat_weather      = 0;
volatile LONG g_fix_stat_grid         = 0;
volatile LONG g_fix_stat_bases        = 0;
volatile LONG g_fix_stat_spawnrow     = 0;
volatile LONG g_fix_stat_variants     = 0;
volatile LONG g_fix_stat_guard_reroll = 0;
volatile LONG g_fix_stat_guard_flag20 = 0;

uintptr_t g_fix_va_spawn_epil         = 0;
uintptr_t g_fix_va_wtr_clear1         = 0;
uintptr_t g_fix_va_wtr_clear2         = 0;
uintptr_t g_fix_va_wtr_clip_en        = 0;
uintptr_t g_fix_va_wtr_drawland       = 0;
uintptr_t g_fix_va_cmd_setup_skip20   = 0;
void     *g_fix_tramp_cmd_setup_flag20 = NULL;
uint32_t  g_fix_off_base_spawn        = 0u;
uint32_t  g_fix_off_base_init_ebp     = 0u;

static uint32_t            g_fix_off_musou_var = 0u;
static fix_wprf_sampler_fn g_wprf_sampler = NULL;
static const void         *g_musou_variant_ctx = NULL;
static uint8_t             g_musou_variant_42[42];
static int                 g_fix_installed = 0;

extern void fix_4909fb_stub(void);
extern void fix_initslots20_stub(void);
extern void fix_spawn_stage_row_stub(void);
extern void fix_detour_init_weather_flags(void);
extern void fix_detour_world_pos_to_cell_xz(void);
extern void fix_detour_unit_div1000_to_int(void);
extern void fix_detour_cell_from_world1000(void);
extern void fix_detour_world_pos_to_cell250_xz(void);
extern void fix_detour_world_pos_to_cell4000(void);
extern void fix_detour_world_pos_to_cell4000p(void);
extern void fix_detour_assign_unit_variants(void);
extern void fix_detour_lookup_unit_variant(void);
extern void fix_build_charlist27_variant_stub(void);
extern void fix_wtr_refl_clear1_stub(void);
extern void fix_wtr_refl_clear2_stub(void);
extern void fix_wtr_refl_water_y_stub(void);
extern void fix_wtr_refl_draw_land_stub(void);
extern void fix_detour_cell_find_spawn_pos(void);
extern void fix_detour_cmd_setup_flag20(void);

void fix_engine_register_params(void)
{
    sm5_param_register_list(k_fix_engine_params, SM5_ARRAY_LEN(k_fix_engine_params));
}

void fix_engine_register_wprf_sampler(fix_wprf_sampler_fn cb)
{
    g_wprf_sampler = cb;
}

uint32_t __cdecl __attribute__((used)) fix_wtr_refl_clear_color_c(void)
{
    float r = 0.45f, g = 0.52f, b = 0.62f;
    const uint8_t *mgr = NULL;

    if (g_va.fixes.dat_shmgr_ptr)
        mgr = *(const uint8_t * const *)g_va.fixes.dat_shmgr_ptr;

    if (sm5_is_valid_ptr(mgr)) {
        int32_t fog_en = *(const int32_t *)(mgr + 0x8Cu + 0x10u);
        float cr = 0.0f, cg = 0.0f, cb = 0.0f;
        if (fog_en == 4) {
            const float *scat = (const float *)(mgr + 0x20C0u);
            cr = scat[0] + 0.5f * scat[4] + scat[12];
            cg = scat[1] + 0.5f * scat[5] + scat[13];
            cb = scat[2] + 0.5f * scat[6] + scat[14];
        } else if (fog_en >= 1 && fog_en <= 3) {
            const float *cfog = (const float *)(mgr + 0x8Cu);
            cr = cfog[0];
            cg = cfog[1];
            cb = cfog[2];
        }
        if (cr >= 0.0f && cr <= 10.0f &&
            cg >= 0.0f && cg <= 10.0f &&
            cb >= 0.0f && cb <= 10.0f &&
            (cr + cg + cb) >= 0.01f) {
            r = cr;
            g = cg;
            b = cb;
        }
    }

    if (r < 0.0f) r = 0.0f; else if (r > 1.0f) r = 1.0f;
    if (g < 0.0f) g = 0.0f; else if (g > 1.0f) g = 1.0f;
    if (b < 0.0f) b = 0.0f; else if (b > 1.0f) b = 1.0f;
    {
        uint32_t r8 = (uint32_t)(r * 255.0f + 0.5f);
        uint32_t g8 = (uint32_t)(g * 255.0f + 0.5f);
        uint32_t b8 = (uint32_t)(b * 255.0f + 0.5f);
        return 0xFF000000u | (b8 << 16) | (g8 << 8) | r8;
    }
}

void __cdecl __attribute__((used)) fix_wtr_refl_get_water_y_c(
    const uint8_t *p_scene, const uint8_t *p_view_ctx, uint32_t view_idx, float *p_out_y)
{
    uint32_t v = (view_idx == 1u) ? 1u : 0u;
    float wy = *(const float *)(p_scene + 0x27FC8u + v * 4u);

    if (sm5_is_valid_ptr(p_view_ctx)) {
        const uint8_t *cam = p_view_ctx + 0x38u + v * 0x280u;
        const float *eye = (const float *)(cam + 0x04u);
        const float *tgt = (const float *)(cam + 0x14u);
        float wprf_y = 0.0f;
        if (g_wprf_sampler && g_wprf_sampler(tgt, &wprf_y))
            wy = wprf_y;
        if (eye[1] == eye[1]) {
            float max_wy = eye[1] - 30.0f;
            if (wy > max_wy) wy = max_wy;
        }
    }
    *p_out_y = wy;
}

uint32_t __cdecl __attribute__((used)) fix_assign_unit_variants_c(uint8_t *p_stage_ctx)
{
    typedef uint32_t (__stdcall *pfn_collect_unique_t)(void *p_owner, uint32_t *p_out_ids);
    uint32_t out_ids[467];
    uint32_t n_unique, i, lcg, written = 0u, overflow = 0u, last_ret = 0u;
    uint32_t *pairs;

    if (!sm5_is_valid_ptr(p_stage_ctx) || !g_fix_off_musou_var ||
        !g_va.fixes.fn_collect_unique_ids || !g_va.fixes.dat_lcg_rand_state)
        return 0u;

    memset(g_musou_variant_42, 0, sizeof(g_musou_variant_42));
    g_musou_variant_ctx = p_stage_ctx;

    pairs = (uint32_t *)(p_stage_ctx + g_fix_off_musou_var);
    for (i = 0u; i < 10u; i++) {
        pairs[i * 2u]      = 467u;
        pairs[i * 2u + 1u] = 0u;
    }

    n_unique = ((pfn_collect_unique_t)g_va.fixes.fn_collect_unique_ids)(p_stage_ctx, out_ids);
    if (n_unique == 0u) return 0u;

    lcg = *(volatile uint32_t *)g_va.fixes.dat_lcg_rand_state;
    for (i = 0u; i < n_unique; i++) {
        uint32_t id = out_ids[i];
        last_ret = id;
        if (id <= 41u) {
            uint32_t var;
            lcg = 1103515245u * lcg + 12345u;
            var = (lcg >> 16) % 3u;
            last_ret = lcg / 0x30000u;
            g_musou_variant_42[id] = (uint8_t)var;
            if (written < 10u) {
                pairs[written * 2u]      = id;
                pairs[written * 2u + 1u] = var;
            } else {
                overflow++;
            }
            written++;
        }
    }
    *(volatile uint32_t *)g_va.fixes.dat_lcg_rand_state = lcg;

    if (overflow > 0u)
        InterlockedExchangeAdd(&g_fix_stat_variants, (LONG)overflow);
    return last_ret;
}

uint32_t __cdecl __attribute__((used)) fix_lookup_unit_variant_c(const uint8_t *p_stage_ctx, uint32_t char_id)
{
    const uint32_t *pairs;
    uint32_t i;

    if (!sm5_is_valid_ptr(p_stage_ctx) || !g_fix_off_musou_var || char_id > 41u)
        return 0u;

    pairs = (const uint32_t *)(p_stage_ctx + g_fix_off_musou_var);
    for (i = 0u; i < 10u; i++) {
        if (pairs[i * 2u] == char_id)
            return pairs[i * 2u + 1u];
    }
    if ((const void *)p_stage_ctx == g_musou_variant_ctx)
        return (uint32_t)g_musou_variant_42[char_id];
    return 0u;
}

uint8_t __cdecl __attribute__((used)) fix_init_weather_flags_c(uint8_t *p_battle_heap)
{
    typedef uint32_t *(__cdecl *pfn_gd_t)(void);
    uint32_t *gd = NULL;
    uint32_t map_id = 0u, mask;

    *(uint32_t *)(p_battle_heap + 0x1454u) = 0u;
    *(uint64_t *)(p_battle_heap + 0x1458u) = 0ULL;
    *(uint64_t *)(p_battle_heap + 0x1460u) = 0ULL;

    if (g_va.vfs.fn_gamedata_get)
        gd = ((pfn_gd_t)g_va.vfs.fn_gamedata_get)();
    if (sm5_is_valid_ptr(gd))
        map_id = gd[427];

    mask = (map_id < FIX_MAP_COUNT_EXT) ? (uint32_t)k_weather_flags_35[map_id] : 0u;
    *(uint32_t *)(p_battle_heap + 0x1454u) = mask;
    InterlockedIncrement(&g_fix_stat_weather);
    return 1u;
}

/* ---- Guard Captain watchtower-spawn fix (RG_Cell_FindSpawnPosition_R317) ----
 * Filters out elevated watchtower cells (PosCheck_B > CalcGroundHeight + 500)
 * during base ground spawn selection, with deterministic full-row scan fallback
 * so any valid ground cell is chosen (falling back to vanilla if the entire
 * area is elevated, e.g. a bridge/rampart). Runs only at battle init and
 * dynamic base respawn (0 per-frame overhead). */
static float fix_call_pos_check_b(const float *p_pos)
{
    float res = 0.0f;
    const float *arg = p_pos;
    uintptr_t fn = g_va.fixes.fn_attack_pos_check_b;
    __asm__ __volatile__(
        "call dword ptr %2\n\t"
        "movss dword ptr %0, xmm0\n\t"
        : "=m"(res), "+S"(arg)
        : "m"(fn)
        : "eax", "ecx", "edx",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
          "cc", "memory"
    );
    return res;
}

static float fix_call_calc_ground_height(const float *p_pos)
{
    float res = 0.0f;
    const float *arg = p_pos;
    uintptr_t fn = g_va.fixes.fn_attack_calc_gnd_height;
    __asm__ __volatile__(
        "call dword ptr %2\n\t"
        "movss dword ptr %0, xmm0\n\t"
        : "=m"(res), "+a"(arg)
        : "m"(fn)
        : "ecx", "edx",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
          "cc", "memory"
    );
    return res;
}

static int fix_is_cell_elevated_c(uint32_t gx, uint32_t gz)
{
    const void *p_scene;
    const void *p_grid;
    float probe[4];
    float pos_y, gnd_y;

    if (!g_va.fixes.dat_scene_ptr || !g_va.fixes.dat_global_grid_ptr ||
        !g_va.fixes.fn_attack_pos_check_b || !g_va.fixes.fn_attack_calc_gnd_height)
        return 0;

    p_scene = *(const void * const *)g_va.fixes.dat_scene_ptr;
    p_grid  = *(const void * const *)g_va.fixes.dat_global_grid_ptr;
    if (!sm5_is_valid_ptr(p_scene) || !sm5_is_valid_ptr(p_grid))
        return 0;

    probe[0] = (float)(1000u * gx + 500u);
    probe[1] = 10000.0f;
    probe[2] = (float)(1000u * gz + 500u);
    probe[3] = 1.0f;
    pos_y = fix_call_pos_check_b(probe);
    gnd_y = fix_call_calc_ground_height(probe);
    return ((double)pos_y > (double)gnd_y + 500.0) ? 1 : 0;
}

static uint32_t fix_lcg_hi16(void)
{
    volatile uint32_t *p_lcg;
    uint32_t st;
    if (!g_va.fixes.dat_lcg_rand_state)
        return 0u;
    p_lcg = (volatile uint32_t *)g_va.fixes.dat_lcg_rand_state;
    st = (*p_lcg) * 1103515245u + 12345u;
    *p_lcg = st;
    return st >> 16;
}

float * __cdecl __attribute__((used)) fix_cell_find_ground_spawn_c(int n_row1100_index, float *p_out_pos4)
{
    const uint8_t *stage_ctx = NULL;
    const uint8_t *p_row;
    const uint32_t *p_row_u32;
    int32_t n_count;
    const uint16_t *p_cells;
    uint16_t first_idx;
    uint32_t fx, fz, u_count, n_max_tries, t, i, start;
    int has_elev_t0 = 0;
    uint32_t elev_gx = 0u, elev_gz = 0u;

    if (g_va.fixes.dat_stage_ctx_ptr)
        stage_ctx = *(const uint8_t * const *)g_va.fixes.dat_stage_ctx_ptr;

    if (!sm5_is_valid_ptr(stage_ctx) || (uint32_t)n_row1100_index >= 128u ||
        !sm5_is_valid_ptr(p_out_pos4)) {
        if (sm5_is_valid_ptr(p_out_pos4)) {
            p_out_pos4[0] = 0.0f;
            p_out_pos4[1] = 0.0f;
            p_out_pos4[2] = 0.0f;
            p_out_pos4[3] = 1.0f;
        }
        return p_out_pos4;
    }

    p_row     = stage_ctx + 0x356D8u + (size_t)(uint32_t)n_row1100_index * 0x44Cu;
    p_row_u32 = (const uint32_t *)p_row;
    n_count   = *(const int32_t *)(p_row + 0x34u);
    p_cells   = *(const uint16_t * const *)(p_row + 0x2Cu);

    first_idx = (n_count > 0 && sm5_is_valid_ptr(p_cells)) ? p_cells[0] : 0u;
    fx = (uint32_t)first_idx % 96u;
    fz = (uint32_t)first_idx / 96u;
    if (n_count <= 0 || !sm5_is_valid_ptr(p_cells) || first_idx >= 9216u ||
        stage_ctx[0x57CDCu + 6u * (96u * fx + fz)] == 5u) {
        uint32_t *dst = (uint32_t *)p_out_pos4;
        dst[0] = p_row_u32[0];
        dst[1] = p_row_u32[1];
        dst[2] = p_row_u32[2];
        dst[3] = p_row_u32[3];
        return p_out_pos4;
    }

    u_count     = (uint32_t)n_count;
    n_max_tries = (u_count > 10u) ? 10u : u_count;

    /* Phase 1: Vanilla LCG random selection, rejecting elevated/tower cells */
    for (t = 0u; t < n_max_tries; t++) {
        uint32_t ridx = (u_count >= 2u) ? (fix_lcg_hi16() % u_count) : 0u;
        uint16_t cidx = p_cells[ridx];
        uint32_t gx, gz;
        if (cidx >= 9216u)
            continue;
        gx = (uint32_t)cidx % 96u;
        gz = (uint32_t)cidx / 96u;
        if (stage_ctx[0x57CDCu + 6u * (96u * gx + gz)] == 0u) {
            if (!fix_is_cell_elevated_c(gx, gz)) {
                p_out_pos4[0] = (float)(1000u * gx + 500u);
                p_out_pos4[1] = 0.0f;
                p_out_pos4[2] = (float)(1000u * gz + 500u);
                p_out_pos4[3] = 1.0f;
                return p_out_pos4;
            }
            InterlockedIncrement(&g_fix_stat_guard_reroll);
            if (!has_elev_t0) {
                has_elev_t0 = 1;
                elev_gx = gx;
                elev_gz = gz;
            }
        }
    }

    /* Phase 2: Deterministic full-row scan from a random start to guarantee a ground cell */
    start = (u_count >= 2u) ? (fix_lcg_hi16() % u_count) : 0u;
    for (i = 0u; i < u_count; i++) {
        uint16_t cidx = p_cells[(start + i) % u_count];
        uint32_t gx, gz;
        if (cidx >= 9216u)
            continue;
        gx = (uint32_t)cidx % 96u;
        gz = (uint32_t)cidx / 96u;
        if (stage_ctx[0x57CDCu + 6u * (96u * gx + gz)] == 0u) {
            if (!fix_is_cell_elevated_c(gx, gz)) {
                p_out_pos4[0] = (float)(1000u * gx + 500u);
                p_out_pos4[1] = 0.0f;
                p_out_pos4[2] = (float)(1000u * gz + 500u);
                p_out_pos4[3] = 1.0f;
                return p_out_pos4;
            }
            if (!has_elev_t0) {
                has_elev_t0 = 1;
                elev_gx = gx;
                elev_gz = gz;
            }
        }
    }

    /* Phase 3: Entire area is elevated (e.g. bridge/rampart) or has no type_4==0 cells */
    if (has_elev_t0) {
        p_out_pos4[0] = (float)(1000u * elev_gx + 500u);
        p_out_pos4[1] = 0.0f;
        p_out_pos4[2] = (float)(1000u * elev_gz + 500u);
        p_out_pos4[3] = 1.0f;
        return p_out_pos4;
    }
    {
        uint32_t *dst = (uint32_t *)p_out_pos4;
        dst[0] = p_row_u32[0];
        dst[1] = p_row_u32[1];
        dst[2] = p_row_u32[2];
        dst[3] = p_row_u32[3];
        return p_out_pos4;
    }
}

/* ---- Inline Intel-syntax x86 stubs (IDA audited: 0 XMM save needed) ---- */
__asm__(
".text\n"

".globl _fix_4909fb_stub\n"
"_fix_4909fb_stub:\n"
"    cmp  esi, 2\n"
"    jae  .L_fix_4909fb_skip\n"
"    mov  byte ptr [esi+edi+0x28018], 1\n"
"    ret\n"
".L_fix_4909fb_skip:\n"
"    lock inc dword ptr [_g_fix_stat_4909fb]\n"
"    ret\n"

".globl _fix_spawn_stage_row_stub\n"
"_fix_spawn_stage_row_stub:\n"
"    mov  eax, dword ptr [ebp + 0xF0]\n"
"    cmp  eax, 1\n"
"    jbe  .L_fix_spawn_row_bail\n"
"    ret\n"
".L_fix_spawn_row_bail:\n"
"    lock inc dword ptr [_g_fix_stat_spawnrow]\n"
"    add  esp, 4\n"
"    jmp  dword ptr [_g_fix_va_spawn_epil]\n"

".globl _fix_initslots20_stub\n"
"_fix_initslots20_stub:\n"
"    mov  eax, dword ptr [ecx]\n"
"    cmp  eax, -1\n"
"    je   .L_fix_is20_ret\n"
"    push edx\n"
"    mov  edx, ebp\n"
"    sub  edx, dword ptr [_g_fix_off_base_init_ebp]\n"
"    cmp  dword ptr [edx + 4], 7\n"
"    jae  .L_fix_is20_disable\n"
"    cmp  dword ptr [edx + 8], 128\n"
"    jae  .L_fix_is20_disable\n"
"    pop  edx\n"
"    cmp  eax, -1\n"
"    ret\n"
".L_fix_is20_disable:\n"
"    pop  edx\n"
"    lock inc dword ptr [_g_fix_stat_bases]\n"
"    or   eax, -1\n"
"    cmp  eax, -1\n"
".L_fix_is20_ret:\n"
"    ret\n"

".globl _fix_detour_init_weather_flags\n"
"_fix_detour_init_weather_flags:\n"
"    push esi\n"
"    call _fix_init_weather_flags_c\n"
"    add  esp, 4\n"
"    ret\n"

".globl _fix_detour_assign_unit_variants\n"
"_fix_detour_assign_unit_variants:\n"
"    push eax\n"
"    call _fix_assign_unit_variants_c\n"
"    add  esp, 4\n"
"    ret\n"

".globl _fix_detour_lookup_unit_variant\n"
"_fix_detour_lookup_unit_variant:\n"
"    push ecx\n"
"    push edx\n"
"    push edx\n"
"    push esi\n"
"    call _fix_lookup_unit_variant_c\n"
"    add  esp, 8\n"
"    pop  edx\n"
"    pop  ecx\n"
"    ret\n"

".globl _fix_build_charlist27_variant_stub\n"
"_fix_build_charlist27_variant_stub:\n"
"    push ecx\n"
"    push edx\n"
"    push esi\n"
"    push ebx\n"
"    call _fix_lookup_unit_variant_c\n"
"    add  esp, 8\n"
"    pop  edx\n"
"    pop  ecx\n"
"    ret\n"

".globl _fix_detour_world_pos_to_cell_xz\n"
"_fix_detour_world_pos_to_cell_xz:\n"
"    cvttss2si eax, dword ptr [ecx]\n"
"    cmp  eax, 95999\n"
"    jbe  .L_fg_a_x_ok\n"
"    lock inc dword ptr [_g_fix_stat_grid]\n"
"    test eax, eax\n"
"    js   .L_fg_a_x_zero\n"
"    mov  eax, 95999\n"
"    jmp  .L_fg_a_x_ok\n"
".L_fg_a_x_zero:\n"
"    xor  eax, eax\n"
".L_fg_a_x_ok:\n"
"    mov  edx, 0x10624DD3\n"
"    mul  edx\n"
"    shr  edx, 6\n"
"    mov  eax, dword ptr [esp + 4]\n"
"    mov  dword ptr [eax], edx\n"
"    cvttss2si eax, dword ptr [ecx + 8]\n"
"    cmp  eax, 95999\n"
"    jbe  .L_fg_a_z_ok\n"
"    lock inc dword ptr [_g_fix_stat_grid]\n"
"    test eax, eax\n"
"    js   .L_fg_a_z_zero\n"
"    mov  eax, 95999\n"
"    jmp  .L_fg_a_z_ok\n"
".L_fg_a_z_zero:\n"
"    xor  eax, eax\n"
".L_fg_a_z_ok:\n"
"    mov  edx, 0x10624DD3\n"
"    mul  edx\n"
"    shr  edx, 6\n"
"    mov  eax, dword ptr [esp + 8]\n"
"    mov  dword ptr [eax], edx\n"
"    ret\n"

".globl _fix_detour_unit_div1000_to_int\n"
"_fix_detour_unit_div1000_to_int:\n"
"    cvttss2si eax, dword ptr [esp + 12]\n"
"    cmp  eax, 95999\n"
"    jbe  .L_fg_b_x_ok\n"
"    lock inc dword ptr [_g_fix_stat_grid]\n"
"    test eax, eax\n"
"    js   .L_fg_b_x_zero\n"
"    mov  eax, 95999\n"
"    jmp  .L_fg_b_x_ok\n"
".L_fg_b_x_zero:\n"
"    xor  eax, eax\n"
".L_fg_b_x_ok:\n"
"    mov  edx, 0x10624DD3\n"
"    mul  edx\n"
"    shr  edx, 6\n"
"    mov  eax, dword ptr [esp + 4]\n"
"    mov  dword ptr [eax], edx\n"
"    cvttss2si eax, dword ptr [esp + 16]\n"
"    cmp  eax, 95999\n"
"    jbe  .L_fg_b_z_ok\n"
"    lock inc dword ptr [_g_fix_stat_grid]\n"
"    test eax, eax\n"
"    js   .L_fg_b_z_zero\n"
"    mov  eax, 95999\n"
"    jmp  .L_fg_b_z_ok\n"
".L_fg_b_z_zero:\n"
"    xor  eax, eax\n"
".L_fg_b_z_ok:\n"
"    mov  edx, 0x10624DD3\n"
"    mul  edx\n"
"    shr  edx, 6\n"
"    mov  eax, dword ptr [esp + 8]\n"
"    mov  dword ptr [eax], edx\n"
"    ret\n"

".globl _fix_detour_cell_from_world1000\n"
"_fix_detour_cell_from_world1000:\n"
"    cvttss2si eax, dword ptr [esi]\n"
"    cmp  eax, 95999\n"
"    jbe  .L_fg_c_x_ok\n"
"    lock inc dword ptr [_g_fix_stat_grid]\n"
"    test eax, eax\n"
"    js   .L_fg_c_x_zero\n"
"    mov  eax, 95999\n"
"    jmp  .L_fg_c_x_ok\n"
".L_fg_c_x_zero:\n"
"    xor  eax, eax\n"
".L_fg_c_x_ok:\n"
"    mov  edx, 0x10624DD3\n"
"    mul  edx\n"
"    shr  edx, 6\n"
"    mov  dword ptr [ecx], edx\n"
"    cvttss2si eax, dword ptr [esi + 8]\n"
"    cmp  eax, 95999\n"
"    jbe  .L_fg_c_z_ok\n"
"    lock inc dword ptr [_g_fix_stat_grid]\n"
"    test eax, eax\n"
"    js   .L_fg_c_z_zero\n"
"    mov  eax, 95999\n"
"    jmp  .L_fg_c_z_ok\n"
".L_fg_c_z_zero:\n"
"    xor  eax, eax\n"
".L_fg_c_z_ok:\n"
"    mov  edx, 0x10624DD3\n"
"    mul  edx\n"
"    shr  edx, 6\n"
"    mov  dword ptr [ecx + 4], edx\n"
"    mov  eax, ecx\n"
"    ret\n"

".globl _fix_detour_world_pos_to_cell250_xz\n"
"_fix_detour_world_pos_to_cell250_xz:\n"
"    cvttss2si eax, dword ptr [ecx]\n"
"    cmp  eax, 95999\n"
"    jbe  .L_fg_d_x_ok\n"
"    lock inc dword ptr [_g_fix_stat_grid]\n"
"    test eax, eax\n"
"    js   .L_fg_d_x_zero\n"
"    mov  eax, 95999\n"
"    jmp  .L_fg_d_x_ok\n"
".L_fg_d_x_zero:\n"
"    xor  eax, eax\n"
".L_fg_d_x_ok:\n"
"    mov  edx, 0x10624DD3\n"
"    mul  edx\n"
"    shr  edx, 4\n"
"    mov  eax, dword ptr [esp + 4]\n"
"    mov  dword ptr [eax], edx\n"
"    cvttss2si eax, dword ptr [ecx + 8]\n"
"    cmp  eax, 95999\n"
"    jbe  .L_fg_d_z_ok\n"
"    lock inc dword ptr [_g_fix_stat_grid]\n"
"    test eax, eax\n"
"    js   .L_fg_d_z_zero\n"
"    mov  eax, 95999\n"
"    jmp  .L_fg_d_z_ok\n"
".L_fg_d_z_zero:\n"
"    xor  eax, eax\n"
".L_fg_d_z_ok:\n"
"    mov  edx, 0x10624DD3\n"
"    mul  edx\n"
"    shr  edx, 4\n"
"    mov  eax, dword ptr [esp + 8]\n"
"    mov  dword ptr [eax], edx\n"
"    ret\n"

".globl _fix_detour_world_pos_to_cell4000\n"
"_fix_detour_world_pos_to_cell4000:\n"
"    cvttss2si eax, dword ptr [ecx]\n"
"    cmp  eax, 95999\n"
"    jbe  .L_fg_e_x_ok\n"
"    lock inc dword ptr [_g_fix_stat_grid]\n"
"    test eax, eax\n"
"    js   .L_fg_e_x_zero\n"
"    mov  eax, 95999\n"
"    jmp  .L_fg_e_x_ok\n"
".L_fg_e_x_zero:\n"
"    xor  eax, eax\n"
".L_fg_e_x_ok:\n"
"    mov  edx, 0x10624DD3\n"
"    mul  edx\n"
"    shr  edx, 8\n"
"    mov  eax, dword ptr [esp + 4]\n"
"    mov  dword ptr [eax], edx\n"
"    cvttss2si eax, dword ptr [ecx + 8]\n"
"    cmp  eax, 95999\n"
"    jbe  .L_fg_e_z_ok\n"
"    lock inc dword ptr [_g_fix_stat_grid]\n"
"    test eax, eax\n"
"    js   .L_fg_e_z_zero\n"
"    mov  eax, 95999\n"
"    jmp  .L_fg_e_z_ok\n"
".L_fg_e_z_zero:\n"
"    xor  eax, eax\n"
".L_fg_e_z_ok:\n"
"    mov  edx, 0x10624DD3\n"
"    mul  edx\n"
"    shr  edx, 8\n"
"    mov  eax, dword ptr [esp + 8]\n"
"    mov  dword ptr [eax], edx\n"
"    ret\n"

".globl _fix_detour_world_pos_to_cell4000p\n"
"_fix_detour_world_pos_to_cell4000p:\n"
"    cvttss2si eax, dword ptr [esi]\n"
"    cmp  eax, 95999\n"
"    jbe  .L_fg_f_x_ok\n"
"    lock inc dword ptr [_g_fix_stat_grid]\n"
"    test eax, eax\n"
"    js   .L_fg_f_x_zero\n"
"    mov  eax, 95999\n"
"    jmp  .L_fg_f_x_ok\n"
".L_fg_f_x_zero:\n"
"    xor  eax, eax\n"
".L_fg_f_x_ok:\n"
"    mov  edx, 0x10624DD3\n"
"    mul  edx\n"
"    shr  edx, 8\n"
"    mov  dword ptr [ecx], edx\n"
"    cvttss2si eax, dword ptr [esi + 8]\n"
"    cmp  eax, 95999\n"
"    jbe  .L_fg_f_z_ok\n"
"    lock inc dword ptr [_g_fix_stat_grid]\n"
"    test eax, eax\n"
"    js   .L_fg_f_z_zero\n"
"    mov  eax, 95999\n"
"    jmp  .L_fg_f_z_ok\n"
".L_fg_f_z_zero:\n"
"    xor  eax, eax\n"
".L_fg_f_z_ok:\n"
"    mov  edx, 0x10624DD3\n"
"    mul  edx\n"
"    shr  edx, 8\n"
"    mov  dword ptr [ecx + 4], edx\n"
"    mov  eax, ecx\n"
"    ret\n"

".globl _fix_wtr_refl_clear1_stub\n"
"_fix_wtr_refl_clear1_stub:\n"
"    push eax\n"
"    push ecx\n"
"    push edx\n"
"    call _fix_wtr_refl_clear_color_c\n"
"    mov  dword ptr [esp + 28], eax\n"
"    pop  edx\n"
"    pop  ecx\n"
"    pop  eax\n"
"    jmp  dword ptr [_g_fix_va_wtr_clear1]\n"

".globl _fix_wtr_refl_clear2_stub\n"
"_fix_wtr_refl_clear2_stub:\n"
"    push eax\n"
"    push ecx\n"
"    push edx\n"
"    call _fix_wtr_refl_clear_color_c\n"
"    mov  dword ptr [esp + 16], eax\n"
"    pop  edx\n"
"    pop  ecx\n"
"    pop  eax\n"
"    jmp  dword ptr [_g_fix_va_wtr_clear2]\n"

".globl _fix_wtr_refl_water_y_stub\n"
"_fix_wtr_refl_water_y_stub:\n"
"    push eax\n"
"    push ecx\n"
"    push edx\n"
"    sub  esp, 4\n"
"    lea  eax, [esp]\n"
"    push eax\n"
"    push edi\n"
"    push ecx\n"
"    push esi\n"
"    call _fix_wtr_refl_get_water_y_c\n"
"    add  esp, 16\n"
"    movss xmm0, dword ptr [esp]\n"
"    add  esp, 4\n"
"    pop  edx\n"
"    pop  ecx\n"
"    pop  eax\n"
"    ret\n"

".globl _fix_wtr_refl_draw_land_stub\n"
"_fix_wtr_refl_draw_land_stub:\n"
"    push eax\n"
"    push ecx\n"
"    push edx\n"
"    push 2\n"
"    mov  edx, ebp\n"
"    call dword ptr [_g_fix_va_wtr_clip_en]\n"
"    pop  edx\n"
"    pop  ecx\n"
"    pop  eax\n"
"    jmp  dword ptr [_g_fix_va_wtr_drawland]\n"

"/* Guard Captain watchtower-spawn fix: RG_Cell_FindSpawnPosition_R317.\n"
" * ABI: eax=n_row1100_index, [esp+4]=p_out_pos4 -> eax=p_out_pos4 (caller cleans stack).\n"
" * IDA verified: caller 0x004261EE keeps xmm1 live across call -> preserve xmm0..xmm7. */\n"
".globl _fix_detour_cell_find_spawn_pos\n"
"_fix_detour_cell_find_spawn_pos:\n"
"    mov  edx, dword ptr [esp + 4]\n"
"    sub  esp, 128\n"
"    movups [esp + 0x00], xmm0\n"
"    movups [esp + 0x10], xmm1\n"
"    movups [esp + 0x20], xmm2\n"
"    movups [esp + 0x30], xmm3\n"
"    movups [esp + 0x40], xmm4\n"
"    movups [esp + 0x50], xmm5\n"
"    movups [esp + 0x60], xmm6\n"
"    movups [esp + 0x70], xmm7\n"
"    push edx\n"
"    push eax\n"
"    call _fix_cell_find_ground_spawn_c\n"
"    add  esp, 8\n"
"    movups xmm0, [esp + 0x00]\n"
"    movups xmm1, [esp + 0x10]\n"
"    movups xmm2, [esp + 0x20]\n"
"    movups xmm3, [esp + 0x30]\n"
"    movups xmm4, [esp + 0x40]\n"
"    movups xmm5, [esp + 0x50]\n"
"    movups xmm6, [esp + 0x60]\n"
"    movups xmm7, [esp + 0x70]\n"
"    add  esp, 128\n"
"    ret\n"

"/* Guard Captain flag20 defense-in-depth in RG_Cmd_UnitSetupFromStageRow_S270.\n"
" * Replaces 7B `lea eax, [esi+ecx*8+base_spawn_pts_off]`. If a_spawn_points[slot].n_kind == 5\n"
" * (Guard Captain), skip the height check so flags_98 |= 0x20 is never set.\n"
" * Pure integer, 0 XMM clobber, 0 stack frames. */\n"
".globl _fix_detour_cmd_setup_flag20\n"
"_fix_detour_cmd_setup_flag20:\n"
"    lea  eax, [esi + ecx*8]\n"
"    add  eax, dword ptr [_g_fix_off_base_spawn]\n"
"    cmp  dword ptr [eax + 0x14], 5\n"
"    je   .L_fix_guard_skip_flag20\n"
"    jmp  dword ptr [_g_fix_tramp_cmd_setup_flag20]\n"
".L_fix_guard_skip_flag20:\n"
"    lock inc dword ptr [_g_fix_stat_guard_flag20]\n"
"    jmp  dword ptr [_g_fix_va_cmd_setup_skip20]\n"
);

int fix_engine_install(void)
{
    const sm5_exe_info_t *exe = sm5_exe_get_info();
    int ok = 1;

    if (!g_cfg_enable_bugfixes) {
        SM5_LOGI("fix", "Engine fixes disabled via [Fixes] EnableBugFixes=0");
        return 1;
    }

    g_fix_off_musou_var     = 0u;
    g_fix_off_base_spawn    = 0u;
    g_fix_off_base_init_ebp = 0u;
    if (exe && exe->profile) {
        g_fix_off_musou_var     = exe->profile->fix_offs.stage_musou_var_off;
        g_fix_off_base_spawn    = exe->profile->fix_offs.base_spawn_pts_off;
        g_fix_off_base_init_ebp = exe->profile->fix_offs.base_init_ebp_off;
    }

    g_fix_va_spawn_epil       = g_va.fixes.va_spawn_stage_row_epil;
    g_fix_va_wtr_clear1       = g_va.fixes.fn_wtr_push_rt_clear;
    g_fix_va_wtr_clear2       = g_va.fixes.fn_wtr_dx9_clear;
    g_fix_va_wtr_clip_en      = g_va.fixes.fn_wtr_set_clip_en;
    g_fix_va_wtr_drawland     = g_va.fixes.fn_wtr_draw_land;
    g_fix_va_cmd_setup_skip20 = g_va.fixes.va_cmd_unit_setup_skip20;

    /* 1) M-T1: Stage_InitMain OOB write guard */
    if (g_cfg_fix_4909fb && g_va.fixes.va_stage_init_oob) {
        static const uint8_t sig[8] = { 0xC6, 0x84, 0x3E, 0x18, 0x80, 0x02, 0x00, 0x01 };
        ok &= sm5_hook_install_inline_call(g_va.fixes.va_stage_init_oob, sig, NULL, 8u,
                                           (void *)fix_4909fb_stub, "fix.stage_init_oob");
    }

    /* 2) M-T4: 35-map static weather table */
    if (g_cfg_fix_weather && g_va.fixes.fn_init_weather_flags) {
        static const uint8_t sig[8]  = { 0x83, 0xEC, 0x60, 0xA1, 0x00, 0x00, 0x00, 0x00 };
        static const uint8_t mask[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
        ok &= sm5_hook_install_replace(g_va.fixes.fn_init_weather_flags, sig, mask, 8u,
                                       (void *)fix_detour_init_weather_flags, "fix.weather_35");
    }

    /* 3) P2-B1: 6 SSE2 clamped world->grid converters */
    if (g_cfg_fix_grid) {
        struct { uintptr_t va; uint8_t sig[5]; void *fn; const char *tag; } tbl[] = {
            { g_va.fixes.fn_grid_world_to_cell_xz, { 0x83, 0xEC, 0x0C, 0xD9, 0x01 }, (void *)fix_detour_world_pos_to_cell_xz, "fix.grid_1000a" },
            { g_va.fixes.fn_grid_div1000_to_cell,  { 0x83, 0xEC, 0x08, 0xD9, 0x44 }, (void *)fix_detour_unit_div1000_to_int,  "fix.grid_1000b" },
            { g_va.fixes.fn_grid_from_world1000,   { 0x83, 0xEC, 0x0C, 0xD9, 0x06 }, (void *)fix_detour_cell_from_world1000,  "fix.grid_1000c" },
            { g_va.fixes.fn_grid_div250_to_cell,   { 0x83, 0xEC, 0x0C, 0xD9, 0x01 }, (void *)fix_detour_world_pos_to_cell250_xz, "fix.grid_250" },
            { g_va.fixes.fn_grid_div4000_to_cell,  { 0x83, 0xEC, 0x0C, 0xD9, 0x01 }, (void *)fix_detour_world_pos_to_cell4000,  "fix.grid_4000a" },
            { g_va.fixes.fn_grid_from_world4000,   { 0x83, 0xEC, 0x0C, 0xD9, 0x06 }, (void *)fix_detour_world_pos_to_cell4000p, "fix.grid_4000b" },
        };
        size_t i;
        for (i = 0; i < SM5_ARRAY_LEN(tbl); i++) {
            if (tbl[i].va)
                ok &= sm5_hook_install_replace(tbl[i].va, tbl[i].sig, NULL, 5u, tbl[i].fn, tbl[i].tag);
        }
    }

    /* 4) M-T17 / M-T18 / M-T24: Base slots, empty-base spawn row, seg4 20->24 */
    if (g_cfg_fix_bases) {
        if (g_va.fixes.va_init_base_slots20 && g_fix_off_base_init_ebp != 0u &&
            (g_fix_off_base_init_ebp & 3u) == 0u) {
            static const uint8_t sig[5] = { 0x8B, 0x01, 0x83, 0xF8, 0xFF };
            ok &= sm5_hook_install_inline_call(g_va.fixes.va_init_base_slots20, sig, NULL, 5u,
                                               (void *)fix_initslots20_stub, "fix.base_slots20");
        }
        if (g_va.fixes.va_spawn_stage_row_cnt && g_va.fixes.va_spawn_stage_row_epil) {
            static const uint8_t sig[6] = { 0x8B, 0x85, 0xF0, 0x00, 0x00, 0x00 };
            ok &= sm5_hook_install_inline_call(g_va.fixes.va_spawn_stage_row_cnt, sig, NULL, 6u,
                                               (void *)fix_spawn_stage_row_stub, "fix.spawn_row");
        }
        if (g_va.fixes.va_area_seg4_limit) {
            static const uint8_t sig[5]   = { 0x83, 0xF8, 0x14, 0x72, 0xF0 };
            static const uint8_t patch[5] = { 0x83, 0xF8, 0x18, 0x72, 0xF0 };
            ok &= sm5_hook_patch_masked(g_va.fixes.va_area_seg4_limit, sig, NULL, patch, 5u, "fix.area_seg4_24");
        }
    }

    /* 5) M-T22: 42-slot musou officer weapon variant table */
    if (g_cfg_fix_variants && g_fix_off_musou_var != 0u && (g_fix_off_musou_var & 3u) == 0u &&
        g_va.fixes.fn_assign_unit_variants &&
        g_va.fixes.fn_lookup_unit_variant && g_va.fixes.va_charlist27_var_lookup) {
        static const uint8_t sig_a[6] = { 0x81, 0xEC, 0x4C, 0x07, 0x00, 0x00 };
        static const uint8_t sig_b[7] = { 0x33, 0xC0, 0x83, 0xFA, 0x28, 0x77, 0x1A };
        uint8_t sig_c[30] = {
            0x8D, 0x8B, 0x00, 0x00, 0x00, 0x00,
            0x8D, 0xA4, 0x24, 0x00, 0x00, 0x00, 0x00,
            0x39, 0x31, 0x74, 0x28,
            0x83, 0xC0, 0x01, 0x83, 0xC1, 0x08,
            0x83, 0xF8, 0x0A, 0x72, 0xF1, 0x33, 0xC0
        };
        memcpy(sig_c + 2u, &g_fix_off_musou_var, 4u);
        ok &= sm5_hook_install_replace(g_va.fixes.fn_assign_unit_variants, sig_a, NULL, 6u,
                                       (void *)fix_detour_assign_unit_variants, "fix.assign_var");
        ok &= sm5_hook_install_replace(g_va.fixes.fn_lookup_unit_variant, sig_b, NULL, 7u,
                                       (void *)fix_detour_lookup_unit_variant, "fix.lookup_var");
        ok &= sm5_hook_install_inline_call(g_va.fixes.va_charlist27_var_lookup, sig_c, NULL, 30u,
                                           (void *)fix_build_charlist27_variant_stub, "fix.charlist27_var");
    }

    /* 6) M-T25: Universal water reflection pass fix */
    if (g_cfg_fix_water && g_va.fixes.va_wtr_refl_clear1 && g_va.fixes.va_wtr_refl_water_y &&
        g_va.fixes.va_wtr_refl_clip_early && g_va.fixes.va_wtr_refl_draw_land &&
        g_va.fixes.va_wtr_refl_clear2) {
        static const uint8_t sig_wy[9]   = { 0xF3, 0x0F, 0x10, 0x84, 0xBE, 0xC8, 0x7F, 0x02, 0x00 };
        static const uint8_t sig_clip[8] = { 0x53, 0x8B, 0xD5, 0xE8, 0x00, 0x00, 0x00, 0x00 };
        static const uint8_t msk_clip[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
        static const uint8_t nop8[8]     = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };

        ok &= sm5_hook_patch_rel_call(g_va.fixes.va_wtr_refl_clear1, (void *)fix_wtr_refl_clear1_stub,
                                      g_va.fixes.fn_wtr_push_rt_clear, NULL, "fix.wtr_clear1");
        ok &= sm5_hook_patch_rel_call(g_va.fixes.va_wtr_refl_clear2, (void *)fix_wtr_refl_clear2_stub,
                                      g_va.fixes.fn_wtr_dx9_clear, NULL, "fix.wtr_clear2");
        ok &= sm5_hook_install_inline_call(g_va.fixes.va_wtr_refl_water_y, sig_wy, NULL, 9u,
                                           (void *)fix_wtr_refl_water_y_stub, "fix.wtr_water_y");
        ok &= sm5_hook_patch_masked(g_va.fixes.va_wtr_refl_clip_early, sig_clip, msk_clip, nop8, 8u,
                                    "fix.wtr_clip_defer");
        ok &= sm5_hook_patch_rel_call(g_va.fixes.va_wtr_refl_draw_land, (void *)fix_wtr_refl_draw_land_stub,
                                      g_va.fixes.fn_wtr_draw_land, NULL, "fix.wtr_draw_land");
    }

    /* 7) W-H10: BattleHeap 11.96 MB -> 24.00 MB effect pool expansion */
    if (g_cfg_bheap_24mb && g_va.fixes.va_bheap_pool_alloc && g_va.fixes.va_bheap_pool_init) {
        static const uint8_t sig_alloc[5] = { 0xBE, 0x70, 0x68, 0xBF, 0x00 };
        static const uint8_t sig_init[5]  = { 0x68, 0x50, 0x68, 0xBF, 0x00 };
        uint8_t pat_alloc[5] = { 0xBE, 0, 0, 0, 0 };
        uint8_t pat_init[5]  = { 0x68, 0, 0, 0, 0 };
        uint32_t sz_alloc = FIX_BATTLEHEAP_ALLOC_SZ;
        uint32_t sz_init  = FIX_BATTLEHEAP_POOL_BYTES;
        memcpy(pat_alloc + 1, &sz_alloc, 4);
        memcpy(pat_init  + 1, &sz_init,  4);
        ok &= sm5_hook_patch_masked(g_va.fixes.va_bheap_pool_alloc, sig_alloc, NULL, pat_alloc, 5u, "fix.bheap_alloc24m");
        ok &= sm5_hook_patch_masked(g_va.fixes.va_bheap_pool_init,  sig_init,  NULL, pat_init,  5u, "fix.bheap_init24m");
    }

    /* 8) Guard Captain watchtower-spawn fix (ground-only spawn cells + kind=5 flag20 guard) */
    if (g_cfg_fix_guard_tower_spawn) {
        if (g_va.fixes.fn_cell_find_spawn_pos && g_va.fixes.dat_stage_ctx_ptr &&
            g_va.fixes.dat_lcg_rand_state && g_va.fixes.dat_scene_ptr &&
            g_va.fixes.dat_global_grid_ptr && g_va.fixes.fn_attack_pos_check_b &&
            g_va.fixes.fn_attack_calc_gnd_height) {
            static const uint8_t sig_spawn[9] = { 0x83, 0xEC, 0x20, 0x69, 0xC0, 0x4C, 0x04, 0x00, 0x00 };
            ok &= sm5_hook_install_replace(g_va.fixes.fn_cell_find_spawn_pos, sig_spawn, NULL, 9u,
                                           (void *)fix_detour_cell_find_spawn_pos, "fix.guard_spawn_pos");
        }
        if (g_va.fixes.va_cmd_unit_setup_flag20 && g_va.fixes.va_cmd_unit_setup_skip20 &&
            g_fix_off_base_spawn != 0u && (g_fix_off_base_spawn & 3u) == 0u) {
            uint8_t sig_flag20[7] = { 0x8D, 0x84, 0xCE, 0x00, 0x00, 0x00, 0x00 };
            memcpy(sig_flag20 + 3u, &g_fix_off_base_spawn, 4u);
            ok &= sm5_hook_install_detour(g_va.fixes.va_cmd_unit_setup_flag20, sig_flag20, NULL, 7u,
                                          (void *)fix_detour_cmd_setup_flag20,
                                          &g_fix_tramp_cmd_setup_flag20, "fix.guard_flag20");
        }
    }

    g_fix_installed = 1;
    SM5_LOGI("fix", "Engine fixes installed (ok=%d, BattleHeap24MB=%d, GuardTowerSpawn=%d)",
             ok, g_cfg_bheap_24mb, g_cfg_fix_guard_tower_spawn);
    return ok;
}

int fix_engine_install_slotb_fix(void)
{
    uintptr_t va = g_va.fixes.va_slotb_skipnull_jz;
    uintptr_t orig_tgt = g_va.fixes.va_slotb_skipnull_orig;
    uintptr_t next_tgt = g_va.fixes.va_slotb_skipnull_next;
    static const uint8_t k_exp[6]  = { 0x0F, 0x84, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t k_mask[6] = { 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
    uint8_t patch[6];
    int32_t cur_rel = 0, new_rel;

    if (!g_cfg_enable_bugfixes || !g_cfg_fix_slotb)
        return 1;
    if (!va || !orig_tgt || !next_tgt)
        return 0;

    if (!sm5_hook_verify_masked(va, k_exp, k_mask, 6u)) {
        SM5_LOGW("fix", "B88 SlotB skip-null: opcode mismatch @ 0x%08X", (unsigned)va);
        return 0;
    }
    memcpy(&cur_rel, (const void *)(va + 2u), 4u);
    if ((uintptr_t)(va + 6u + (uintptr_t)cur_rel) != orig_tgt) {
        SM5_LOGW("fix", "B88 SlotB skip-null: target 0x%08X != expected 0x%08X",
                 (unsigned)(va + 6u + (uintptr_t)cur_rel), (unsigned)orig_tgt);
        return 0;
    }

    new_rel = (int32_t)(next_tgt - (va + 6u));
    patch[0] = 0x0Fu;
    patch[1] = 0x84u;
    memcpy(patch + 2, &new_rel, 4u);

    if (!sm5_hook_patch_masked(va, k_exp, k_mask, patch, 6u, "fix.b88_slotb_skipnull"))
        return 0;

    SM5_LOGI("fix", "B88 SlotB skip-null armed (0x%08X: jz 0x%08X -> 0x%08X)",
             (unsigned)va, (unsigned)orig_tgt, (unsigned)next_tgt);
    return 1;
}

void fix_engine_shutdown(void)
{
    if (!g_fix_installed) return;
    SM5_LOGI("fix", "Engine fix stats: 4909fb=%ld weather=%ld grid=%ld bases=%ld spawnrow=%ld variants=%ld guard_reroll=%ld guard_flag20=%ld",
             (long)g_fix_stat_4909fb, (long)g_fix_stat_weather, (long)g_fix_stat_grid,
             (long)g_fix_stat_bases, (long)g_fix_stat_spawnrow, (long)g_fix_stat_variants,
             (long)g_fix_stat_guard_reroll, (long)g_fix_stat_guard_flag20);
}
