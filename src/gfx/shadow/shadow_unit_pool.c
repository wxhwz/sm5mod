/* ============================================================================
 * shadow_unit_pool.c - Unit Shadow Caster List Expansion & Shared Bind Pool
 *
 * Verified Engine Architecture (IDA SM5_clean_fix7.exe):
 *   - 50-slot visible list at ctx+0xF9E20/0xF9E24 is cleared per frame at
 *     va_shunit_clear_call (R_memset) and filled by RG_Unit_AppendVisibleList50.
 *   - The 0x800 validity pass scans from va_shunit_list_read / va_shunit_list_base
 *     until a NULL terminator (order-independent -> 1-based max-heap).
 *   - Shared bind-element bump pool at ctx+0x1C is sized at va_shunit_pool_alloc
 *     (45,124 B) and va_shunit_pool_cap (11,281 dwords); decoupled so UnitCap > 150
 *     always gets an expanded pool even if UnitShadowEnable == 0.
 *   - Shadow coordinator n_slot/n_effect (250/125) is patched at va_shunit_allocrows
 *     and va_shunit_allocrows_edi.
 * ============================================================================ */
#include "shadow_unit_pool.h"
#include "unit_cap.h"
#include "sm5_va.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"

#include <string.h>

#define SHUNIT_MAX_CAP 1024

/* Parameters */
static int   p_enable        = 1;
static int   p_cap           = 1024;
static int   p_uc_cap_limit  = 200;
static int   p_pool_bytes    = 262144;
static int   p_effect_cap    = 1024;
static int   p_slot_cap      = 2048;
static int   p_dist_override = 1;
static float p_hyst          = 50.0f;

/* Runtime state & heap arrays ([0] = vtable placeholder, [1..cap] = heap, [cap+1] = NULL) */
static void *g_shunit_list[SHUNIT_MAX_CAP + 2];
static float g_shunit_dist[SHUNIT_MAX_CAP + 2];
static int   g_shunit_cap     = 1024;
static int   g_shunit_eff_cap = 1024;
static int   g_shunit_count   = 0;
static int   g_shunit_active  = 0;

/* Asm-visible globals (non-static for inline asm symbol linkage) */
volatile uint32_t g_shunit_last_dist_bits = 0u;
volatile void    *g_shunit_last_act       = NULL;
volatile uint8_t  g_shunit_dist_override  = 1u;
volatile int32_t  g_shunit_n_effect       = 1024;
void             *g_shunit_memset         = NULL;
void             *g_shunit_allocrows_cont = NULL;
void             *g_shunit_vis_cont       = NULL;

extern void shunit_append_stub(void);
extern void shunit_clear_stub(void);
extern void shunit_allocrows_stub(void);
extern void shunit_vis_stub(void);
extern int  shunit_append_visible(void *ctx, void *unit);
extern void shunit_clear_lists(void);

/* IDA XMM liveness: 0 XMM instructions after call at va_shunit_append caller (0x5087F6). */
__asm__(
".globl _shunit_append_stub\n"
"_shunit_append_stub:\n"
"    push dword ptr [esp+4]\n"
"    push eax\n"
"    call _shunit_append_visible\n"
"    add  esp, 8\n"
"    ret  4\n"
);

/* Replaces E8 call to R_memset via rel32 call; return address is already on stack.
 * shunit_clear_lists is compiled with target("no-sse,fpmath=387") -> 0 XMM clobber. */
__asm__(
".globl _shunit_clear_stub\n"
"_shunit_clear_stub:\n"
"    pushfd\n"
"    pushad\n"
"    call _shunit_clear_lists\n"
"    popad\n"
"    popfd\n"
"    jmp  dword ptr [_g_shunit_memset]\n"
);

/* Pure-asm stub replacing 9B at va_shunit_allocrows (push 7Dh; push eax; add esi, -970h) */
__asm__(
".globl _shunit_allocrows_stub\n"
"_shunit_allocrows_stub:\n"
"    push dword ptr [_g_shunit_n_effect]\n"
"    push eax\n"
"    add  esi, 0xFFFFF690\n"
"    jmp  dword ptr [_g_shunit_allocrows_cont]\n"
);

/* Pure-asm stub replacing 6B prologue at va_shunit_vis */
__asm__(
".globl _shunit_vis_stub\n"
"_shunit_vis_stub:\n"
"    mov  eax, dword ptr [esp+0x08]\n"
"    mov  dword ptr [_g_shunit_last_act], eax\n"
"    mov  eax, dword ptr [esp+0x10]\n"
"    mov  dword ptr [_g_shunit_last_dist_bits], eax\n"
"    cmp  byte ptr [_g_shunit_dist_override], 0\n"
"    je   1f\n"
"    mov  dword ptr [esp+0x10], 0\n"
"1:\n"
"    push ebp\n"
"    mov  ebp, esp\n"
"    and  esp, 0xFFFFFFF8\n"
"    jmp  dword ptr [_g_shunit_vis_cont]\n"
);

static void shunit_on_live_param_change(const sm5_param_t *p)
{
    (void)p;
    g_shunit_dist_override = (uint8_t)(p_dist_override ? 1u : 0u);
}

void __attribute__((used, noinline, force_align_arg_pointer, target("no-sse,fpmath=387")))
shunit_clear_lists(void)
{
    int eff = g_shunit_cap;
    int uc_lim = p_uc_cap_limit;

    if (uc_lim > 0 && gfx_unitcap_get_cap() > 150u && uc_lim < eff)
        eff = uc_lim;
    g_shunit_eff_cap = eff;
    g_shunit_count   = 0;
    g_shunit_list[1] = NULL;
    g_shunit_list[eff + 1] = NULL;
}

int gfx_shadow_unit_get_last_dist_for_act(const void *p_act, float *out_dist)
{
    union { uint32_t u; float f; } cv;
    float d;

    if (!p_act || p_act != (const void *)g_shunit_last_act)
        return 0;
    cv.u = g_shunit_last_dist_bits;
    d = cv.f;
    if (!(d >= 0.0f) || d > 1.0e9f)
        return 0;
    if (out_dist)
        *out_dist = d;
    return 1;
}

static float shunit_priority_dist(float raw_d)
{
    const uint8_t *act = (const uint8_t *)g_shunit_last_act;
    if (sm5_is_valid_ptr(act)) {
        /* Player 1P/2P (state_flags & 3): never evicted from shadows */
        if ((*(const uint32_t *)(act + 0xE8u) & 3u) != 0u)
            return raw_d - 100000.0f;
        /* Squad leaders / named officers (n_bit_slot == 0): -5000u priority bonus */
        {
            int eid = (int)*(const int16_t *)(act + 0x38u);
            uint32_t cap_n = gfx_unitcap_get_cap();
            if (eid >= 0 && (uint32_t)eid < cap_n) {
                const uint8_t *p1 = (const uint8_t *)gfx_unitcap_get_p1_states();
                if (!p1 && g_va.unit.dat_stage_ctx_ptr) {
                    const uint8_t *sc = *(const uint8_t *const *)(uintptr_t)g_va.unit.dat_stage_ctx_ptr;
                    if (sm5_is_valid_ptr(sc))
                        p1 = sc + 0x32200u;
                }
                if (sm5_is_valid_ptr(p1) &&
                    *(const uint32_t *)(p1 + (uint32_t)eid * 0x2Cu + 0x18u) == 0u)
                    return raw_d - 5000.0f;
            }
        }
    }
    return raw_d;
}

static inline void shunit_heap_sift_up(int idx, void *unit, float d)
{
    while (idx > 1) {
        int par = idx >> 1;
        if (d <= g_shunit_dist[par])
            break;
        g_shunit_list[idx] = g_shunit_list[par];
        g_shunit_dist[idx] = g_shunit_dist[par];
        idx = par;
    }
    g_shunit_list[idx] = unit;
    g_shunit_dist[idx] = d;
}

static inline void shunit_heap_sift_down(int idx, int cnt, void *unit, float d)
{
    for (;;) {
        int ch = idx << 1;
        if (ch > cnt)
            break;
        if (ch < cnt && g_shunit_dist[ch + 1] > g_shunit_dist[ch])
            ch++;
        if (d >= g_shunit_dist[ch])
            break;
        g_shunit_list[idx] = g_shunit_list[ch];
        g_shunit_dist[idx] = g_shunit_dist[ch];
        idx = ch;
    }
    g_shunit_list[idx] = unit;
    g_shunit_dist[idx] = d;
}

int __attribute__((used, noinline, force_align_arg_pointer))
shunit_append_visible(void *ctx, void *unit)
{
    union { uint32_t u; float f; } cv;
    float d;
    int cnt = g_shunit_count;
    int cap = g_shunit_eff_cap;
    const uint8_t *srun;

    (void)ctx;
    cv.u = g_shunit_last_dist_bits;
    d = cv.f;
    if (!(d >= 0.0f) || d > 1.0e9f)
        d = 1.0e9f;
    d = shunit_priority_dist(d);

    /* Duplicate check only needed in 2P split-screen (both views append) */
    srun = g_va.unit.dat_stage_rt_ptr
         ? *(const uint8_t *const *)(uintptr_t)g_va.unit.dat_stage_rt_ptr
         : NULL;
    if (sm5_is_valid_ptr(srun) && (srun[0] & 1u) != 0u) {
        int i;
        for (i = 1; i <= cnt; ++i) {
            if (g_shunit_list[i] == unit) {
                if (d < g_shunit_dist[i])
                    shunit_heap_sift_down(i, cnt, unit, d);
                return i - 1;
            }
        }
    }

    if (cnt < cap) {
        cnt++;
        g_shunit_count = cnt;
        g_shunit_list[cnt + 1] = NULL;
        shunit_heap_sift_up(cnt, unit, d);
        return cnt - 1;
    }

    if (cnt > 0 && d + p_hyst < g_shunit_dist[1]) {
        shunit_heap_sift_down(1, cnt, unit, d);
        return 0;
    }
    return cap;
}

int gfx_shadow_unit_is_active(void)
{
    return g_shunit_active;
}

/* ---- Parameters ---- */
static const sm5_param_t k_shunit_params[] = {
    { "Shadow", "UnitShadowEnable", "SM5GFX_B74",
      "Expand Unit Shadow Pool", "Expand 50-slot unit shadow caster list with priority eviction",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE,
      &p_enable, 0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Shadow", "UnitShadowCap", "SM5GFX_B74CAP",
      "Unit Shadow Max Casters", "Maximum unit shadow casters (32..1024)",
      SM5_PARAM_INT, SM5_APPLY_RESTART, SM5_PF_NONE,
      &p_cap, 0, 1024, 32, SHUNIT_MAX_CAP, 32, NULL, NULL, 0,
      "Shadow.UnitShadowEnable", NULL, NULL },
    { "Shadow", "UnitShadowUnitCapLimit", "SM5GFX_B74_UNITCAP_CAP",
      "UnitCap Shadow Budget", "Effective shadow caster cap when UnitCap > 150 (0=unlimited)",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_NONE,
      &p_uc_cap_limit, 0, 200, 0, SHUNIT_MAX_CAP, 10, NULL, NULL, 0,
      "Shadow.UnitShadowEnable", NULL, NULL },
    { "Shadow", "UnitShadowPoolBytes", "SM5GFX_B74POOL",
      "Bind-Element Pool Bytes", "Shared bind-element bump pool size in bytes (64K..1M)",
      SM5_PARAM_INT, SM5_APPLY_RESTART, SM5_PF_ADVANCED,
      &p_pool_bytes, 0, 262144, 65536, 1048576, 65536, NULL, NULL, 0,
      NULL, NULL, NULL },
    { "Shadow", "UnitShadowEffectCap", "SM5GFX_B74NEFF",
      "Coordinator Effect Cap", "Shadow coordinator effect rows (16..1024)",
      SM5_PARAM_INT, SM5_APPLY_RESTART, SM5_PF_ADVANCED,
      &p_effect_cap, 0, 1024, 16, 1024, 64, NULL, NULL, 0,
      "Shadow.UnitShadowEnable", NULL, NULL },
    { "Shadow", "UnitShadowSlotCap", "SM5GFX_B74NSLOT",
      "Coordinator Slot Cap", "Shadow coordinator slot rows (32..4096)",
      SM5_PARAM_INT, SM5_APPLY_RESTART, SM5_PF_ADVANCED,
      &p_slot_cap, 0, 2048, 32, 4096, 128, NULL, NULL, 0,
      "Shadow.UnitShadowEnable", NULL, NULL },
    { "Shadow", "UnitShadowDistOverride", "SM5GFX_B74DIST",
      "Zero Shadow Fade Distance", "Eliminate distance-based unit shadow fade-out",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE,
      &p_dist_override, 0, 1, 0, 1, 1, NULL, NULL, 0,
      "Shadow.UnitShadowEnable", NULL, shunit_on_live_param_change },
    { "Shadow", "UnitShadowHyst", "SM5GFX_B74HYST",
      "Eviction Hysteresis", "Distance margin required to evict farthest shadow caster",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED,
      &p_hyst, 0, 50.0, 0.0, 5000.0, 10.0, NULL, NULL, 0,
      "Shadow.UnitShadowEnable", NULL, NULL },
};

void gfx_shadow_unit_register_params(void)
{
    sm5_param_register_list(k_shunit_params, SM5_ARRAY_LEN(k_shunit_params));
}

/* Decoupled shared bind-element pool expansion (runs if UnitShadowEnable OR UnitCap > 150) */
static int shunit_patch_shared_pool(uint32_t pool_bytes)
{
    static const uint8_t exp_pool[5] = { 0x68, 0x44, 0xB0, 0x00, 0x00 };
    static const uint8_t exp_cap[7]  = { 0xC7, 0x46, 0x24, 0x11, 0x2C, 0x00, 0x00 };
    uint8_t pat_pool[5], pat_cap[7];
    uint32_t pool_dwords, mark;

    if (!g_va.gfx.va_shunit_pool_alloc || !g_va.gfx.va_shunit_pool_cap)
        return 0;

    if (pool_bytes < 65536u)   pool_bytes = 65536u;
    if (pool_bytes > 1048576u) pool_bytes = 1048576u;
    pool_bytes &= ~3u;
    pool_dwords = pool_bytes / 4u;

    pat_pool[0] = 0x68u;
    memcpy(pat_pool + 1, &pool_bytes, 4);
    pat_cap[0] = 0xC7u; pat_cap[1] = 0x46u; pat_cap[2] = 0x24u;
    memcpy(pat_cap + 3, &pool_dwords, 4);

    mark = sm5_hook_region_mark();
    if (!sm5_hook_patch_masked(g_va.gfx.va_shunit_pool_alloc, exp_pool, NULL,
                               pat_pool, 5, "shunit_pool_alloc") ||
        !sm5_hook_patch_masked(g_va.gfx.va_shunit_pool_cap, exp_cap, NULL,
                               pat_cap, 7, "shunit_pool_cap")) {
        sm5_hook_rollback_regions(mark);
        SM5_LOGW("shunit", "shared bind-element pool patch failed; rolled back");
        return 0;
    }

    SM5_LOGI("shunit", "shared bind-element pool expanded -> %u B (%u dwords)",
             pool_bytes, pool_dwords);
    return 1;
}

int gfx_shadow_unit_install(void)
{
    static const uint8_t exp_ar[9]  = { 0x6A, 0x7D, 0x50, 0x81, 0xC6, 0x90, 0xF6, 0xFF, 0xFF };
    static const uint8_t exp_edi[5] = { 0xBF, 0xFA, 0x00, 0x00, 0x00 };
    static const uint8_t exp_r[6]   = { 0x8B, 0x85, 0x24, 0x9E, 0x0F, 0x00 };
    static const uint8_t exp_b[6]   = { 0x81, 0xC5, 0x24, 0x9E, 0x0F, 0x00 };
    static const uint8_t exp_app[9] = { 0x56, 0x8B, 0xF0, 0x81, 0xC6, 0x20, 0x9E, 0x0F, 0x00 };
    static const uint8_t exp_vis[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8 };

    uint32_t uc_cap = gfx_unitcap_get_cap();
    uint32_t eff_pool = (uint32_t)p_pool_bytes;
    uint8_t pat_edi[5], pat_r[6], pat_b[6], pat_ar[9], pat_vis[6];
    uint32_t list1, mark;
    int32_t rel_ar, rel_vis;

    /* 1) Decoupled shared bind-element pool expansion */
    if (p_enable || uc_cap > 150u) {
        uint32_t min_pool = (p_enable && p_cap > 512) ? 524288u : 262144u;
        if (eff_pool < min_pool)
            eff_pool = min_pool;
        shunit_patch_shared_pool(eff_pool);
    }

    if (!p_enable) {
        SM5_LOGI("shunit", "unit shadow list disabled (UnitCap=%u)", uc_cap);
        return 0;
    }

    if (!g_va.gfx.fn_crt_memset || !g_va.gfx.vft_vis_list50 ||
        !g_va.gfx.va_shunit_allocrows || !g_va.gfx.va_shunit_allocrows_edi ||
        !g_va.gfx.va_shunit_list_read || !g_va.gfx.va_shunit_list_base ||
        !g_va.gfx.va_shunit_clear_call || !g_va.gfx.va_shunit_append ||
        !g_va.gfx.va_shunit_vis) {
        SM5_LOGW("shunit", "required VAs unavailable; skipped");
        return 0;
    }

    /* Pre-flight verification of all 7 unit-shadow patch sites */
    if (!sm5_hook_verify_masked(g_va.gfx.va_shunit_allocrows, exp_ar, NULL, 9) ||
        !sm5_hook_verify_masked(g_va.gfx.va_shunit_allocrows_edi, exp_edi, NULL, 5) ||
        !sm5_hook_verify_masked(g_va.gfx.va_shunit_list_read, exp_r, NULL, 6) ||
        !sm5_hook_verify_masked(g_va.gfx.va_shunit_list_base, exp_b, NULL, 6) ||
        !sm5_hook_verify_rel32_target(g_va.gfx.va_shunit_clear_call, 0xE8u, g_va.gfx.fn_crt_memset) ||
        !sm5_hook_verify_masked(g_va.gfx.va_shunit_append, exp_app, NULL, 9) ||
        !sm5_hook_verify_masked(g_va.gfx.va_shunit_vis, exp_vis, NULL, 6)) {
        SM5_LOGW("shunit", "pre-flight signature mismatch; skipped");
        return 0;
    }

    g_shunit_cap           = p_cap;
    g_shunit_eff_cap       = p_cap;
    g_shunit_n_effect      = p_effect_cap;
    g_shunit_dist_override = (uint8_t)(p_dist_override ? 1u : 0u);
    g_shunit_memset        = (void *)(uintptr_t)g_va.gfx.fn_crt_memset;
    g_shunit_allocrows_cont = (void *)(uintptr_t)g_va.gfx.va_shunit_allocrows_edi;
    g_shunit_vis_cont      = (void *)(uintptr_t)(g_va.gfx.va_shunit_vis + 6u);
    g_shunit_list[0]       = (void *)(uintptr_t)g_va.gfx.vft_vis_list50;
    shunit_clear_lists();

    list1 = (uint32_t)(uintptr_t)&g_shunit_list[1];

    pat_edi[0] = 0xBFu;
    memcpy(pat_edi + 1, &p_slot_cap, 4);

    pat_r[0] = 0xA1u;
    memcpy(pat_r + 1, &list1, 4);
    pat_r[5] = 0x90u;

    pat_b[0] = 0xBDu;
    memcpy(pat_b + 1, &list1, 4);
    pat_b[5] = 0x90u;

    rel_ar = (int32_t)((uintptr_t)shunit_allocrows_stub - (g_va.gfx.va_shunit_allocrows + 5u));
    pat_ar[0] = 0xE9u;
    memcpy(pat_ar + 1, &rel_ar, 4);
    memset(pat_ar + 5, 0x90, 4);

    rel_vis = (int32_t)((uintptr_t)shunit_vis_stub - (g_va.gfx.va_shunit_vis + 5u));
    pat_vis[0] = 0xE9u;
    memcpy(pat_vis + 1, &rel_vis, 4);
    pat_vis[5] = 0x90u;

    mark = sm5_hook_region_mark();
    if (!sm5_hook_patch_masked(g_va.gfx.va_shunit_allocrows_edi, exp_edi, NULL,
                               pat_edi, 5, "shunit_allocrows_edi") ||
        !sm5_hook_patch_masked(g_va.gfx.va_shunit_allocrows, exp_ar, NULL,
                               pat_ar, 9, "shunit_allocrows") ||
        !sm5_hook_patch_masked(g_va.gfx.va_shunit_list_read, exp_r, NULL,
                               pat_r, 6, "shunit_list_read") ||
        !sm5_hook_patch_masked(g_va.gfx.va_shunit_list_base, exp_b, NULL,
                               pat_b, 6, "shunit_list_base") ||
        !sm5_hook_patch_rel_call(g_va.gfx.va_shunit_clear_call, (void *)shunit_clear_stub,
                                 g_va.gfx.fn_crt_memset, NULL, "shunit_clear_call") ||
        !sm5_hook_install_replace(g_va.gfx.va_shunit_append, exp_app, NULL,
                                  9, (void *)shunit_append_stub, "shunit_append") ||
        !sm5_hook_patch_masked(g_va.gfx.va_shunit_vis, exp_vis, NULL,
                               pat_vis, 6, "shunit_vis")) {
        sm5_hook_rollback_regions(mark);
        SM5_LOGW("shunit", "install failed; rolled back");
        return 0;
    }

    g_shunit_active = 1;
    SM5_LOGI("shunit", "active (cap=%d uc_lim=%d eff=%d slot=%d dist_ov=%d hyst=%.1f)",
             g_shunit_cap, p_uc_cap_limit, p_effect_cap, p_slot_cap,
             p_dist_override, (double)p_hyst);
    return 1;
}

void gfx_shadow_unit_shutdown(void)
{
    g_shunit_active = 0;
}
