/* ============================================================================
 * perf_engine.c - General Vanilla CPU / D3D9 Performance Optimizations
 *
 * Migrated & refactored from _gfxmod/b94_fps.c (R132/R133/R133b/R136).
 * Zero hardcoded VAs — all target addresses come from g_va.fixes.
 * ============================================================================ */
#include "perf_engine.h"
#include "frame_loop.h"
#include "sm5_hook.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"

#include <string.h>
#include <math.h>
#include <xmmintrin.h>
#include <emmintrin.h>

/* ---- Configurable Parameters ([Perf]) ---- */

static int g_perf_affinity_unlock = 1;  /* 1 = bypass 1-core affinity pin */
static int __attribute__((used)) g_perf_dynlock_fix = 1; /* 0=off, 1=NOOVERWRITE+DISCARD, 2=always DISCARD */
static int g_perf_vsync_override  = 0;  /* 0=vanilla, 1=force off, 2=force on */
static int g_perf_d3d_mt_unlock   = 1;  /* 1 = battle-scoped D3D9 lockless DrawByMode */
static int g_perf_sse2_math       = 1;  /* 1 = SSE2 Mat4 & ShadowBox/ProjBounds kernels */
static int g_perf_d3dx_fast       = 1;  /* 1 = direct ID3DXConstantTable -> SetVSCF/SetPSCF */
static int g_perf_b72_mode        = 1;  /* 0=off, 1=hoist+per-Present memo, 2=hoist only */

/* Telemetry counters (read-only) */
static int g_stat_dynlock_noow    = 0;
static int g_stat_d3d_mt_frames   = 0;
static int g_stat_shadow_box_tot  = 0;
static int g_stat_shadow_box_rej  = 0;
static int g_stat_shadow_box_acc  = 0;
static int g_stat_d3dx_hits       = 0;
static int g_stat_d3dx_fallbacks  = 0;
static int g_stat_b72_calls       = 0;
static int g_stat_b72_skips       = 0;

static const char *const k_dynlock_names[] = { "Vanilla (Off)", "NOOVERWRITE + DISCARD", "Always DISCARD" };
static const char *const k_vsync_names[]   = { "Vanilla", "Force Off", "Force On" };
static const char *const k_b72_names[]     = { "Off (Vanilla)", "Hoist + Per-Present Memo", "Hoist Only" };

static const sm5_param_t k_perf_params[] = {
    {
        .section = "Perf", .key = "AffinityUnlock", .env_alias = "SM5FPS_AFFINITY",
        .label = "CPU Affinity Unlock",
        .tooltip = "Bypass vanilla 1-core SetThreadAffinityMask pin in FrameTick_Update",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_perf_affinity_unlock, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Perf", .key = "DynLockFix", .env_alias = "SM5FPS_DYNLOCK",
        .label = "Dynamic VB/IB Lock Fix",
        .tooltip = "Use D3DLOCK_NOOVERWRITE on dynamic batch buffers and DISCARD on effect VBs",
        .type = SM5_PARAM_ENUM, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_NONE,
        .value_ptr = &g_perf_dynlock_fix, .def_val = 1, .min_val = 0, .max_val = 2, .step = 1,
        .enum_names = k_dynlock_names, .enum_count = 3
    },
    {
        .section = "Perf", .key = "VSyncOverride", .env_alias = "SM5FPS_VSYNC",
        .label = "VSync Override",
        .tooltip = "Override vanilla D3D9 PresentInterval (requires restart)",
        .type = SM5_PARAM_ENUM, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_perf_vsync_override, .def_val = 0, .min_val = 0, .max_val = 2, .step = 1,
        .enum_names = k_vsync_names, .enum_count = 3
    },
    {
        .section = "Perf", .key = "D3DMTUnlock", .env_alias = "SM5FPS_D3DMT",
        .label = "D3D9 Lockless Draw",
        .tooltip = "Temporarily clear D3D9 CBaseDevice::m_bMultithreaded during single-threaded battle DrawByMode",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_NONE,
        .value_ptr = &g_perf_d3d_mt_unlock, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Perf", .key = "SSE2Math", .env_alias = "SM5FPS_SSE2",
        .label = "SSE2 Math & Shadow Kernels",
        .tooltip = "Replace scalar Matrix4_Multiply/Transpose and CLSPShadowMapper bounds kernels with SSE2",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_perf_sse2_math, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Perf", .key = "D3DXFastBypass", .env_alias = "SM5FPS_D3DXFAST",
        .label = "D3DX Constant Fast Bypass",
        .tooltip = "Cache ID3DXConstantTable descriptors and call IDirect3DDevice9 SetVSCF/SetPSCF directly",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_NONE,
        .value_ptr = &g_perf_d3dx_fast, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Perf", .key = "FilterDedupMode", .env_alias = "SM5GFX_B72MODE",
        .label = "RenderFlags Filter Dedup (B72)",
        .tooltip = "Hoist invariants and deduplicate ApplyFilterMode per Present counter (54% render-thread hotspot)",
        .type = SM5_PARAM_ENUM, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_NONE,
        .value_ptr = &g_perf_b72_mode, .def_val = 1, .min_val = 0, .max_val = 2, .step = 1,
        .enum_names = k_b72_names, .enum_count = 3
    },
    /* Read-only telemetry for Overlay / CE */
    {
        .section = "Perf", .key = "StatFilterCalls",
        .label = "Filter Dedup Calls", .tooltip = "Total ApplyFilterMode invocations",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_READONLY | SM5_PF_NO_SAVE,
        .value_ptr = &g_stat_b72_calls, .def_val = 0, .min_val = 0, .max_val = 2147483647, .step = 1
    },
    {
        .section = "Perf", .key = "StatFilterSkips",
        .label = "Filter Dedup Skips", .tooltip = "Redundant ApplyFilterMode walks skipped via per-Present memo",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_READONLY | SM5_PF_NO_SAVE,
        .value_ptr = &g_stat_b72_skips, .def_val = 0, .min_val = 0, .max_val = 2147483647, .step = 1
    },
    {
        .section = "Perf", .key = "StatDynLockNoOW",
        .label = "NOOVERWRITE Locks", .tooltip = "Dynamic VB/IB locks served with D3DLOCK_NOOVERWRITE",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_READONLY | SM5_PF_NO_SAVE,
        .value_ptr = &g_stat_dynlock_noow, .def_val = 0, .min_val = 0, .max_val = 2147483647, .step = 1
    },
    {
        .section = "Perf", .key = "StatD3DMTFrames",
        .label = "D3D Lockless Frames", .tooltip = "Battle frames executed with D3D9 lockless DrawByMode",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_READONLY | SM5_PF_NO_SAVE,
        .value_ptr = &g_stat_d3d_mt_frames, .def_val = 0, .min_val = 0, .max_val = 2147483647, .step = 1
    },
    {
        .section = "Perf", .key = "StatD3DXHits",
        .label = "D3DX Bypass Hits", .tooltip = "Shader constant uploads bypassing ID3DXConstantTable",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_READONLY | SM5_PF_NO_SAVE,
        .value_ptr = &g_stat_d3dx_hits, .def_val = 0, .min_val = 0, .max_val = 2147483647, .step = 1
    },
    {
        .section = "Perf", .key = "StatD3DXFallbacks",
        .label = "D3DX Bypass Fallbacks", .tooltip = "Shader constant uploads routed to original ID3DXConstantTable",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_READONLY | SM5_PF_NO_SAVE,
        .value_ptr = &g_stat_d3dx_fallbacks, .def_val = 0, .min_val = 0, .max_val = 2147483647, .step = 1
    }
};

void perf_engine_register_params(void)
{
    sm5_param_register_list(k_perf_params, SM5_ARRAY_LEN(k_perf_params));
}

/* ============================================================================
 * 1) Dynamic VB/IB Lock D3DLOCK_NOOVERWRITE + Effect VB D3DLOCK_DISCARD
 * ============================================================================ */

typedef long (__stdcall *pfn_d3d_buf_lock_t)(void *buf, UINT off, UINT size, void **pp, DWORD flags);
typedef long (__stdcall *pfn_d3d_buf_unlock_t)(void *buf);

static uint32_t __cdecl __attribute__((used, noinline, force_align_arg_pointer))
perf_lock_batch_buffers_c(uint8_t *dev)
{
    void **p_vb_ptr = (void **)(dev + 0xC0u);
    void **p_ib_ptr = (void **)(dev + 0xC4u);
    void *vb, *ib;
    int32_t v_off, i_off;
    int32_t mode;
    long hr_v, hr_i;

    if (*p_vb_ptr != NULL)
        return 1u;

    vb = *(void **)(dev + 0x18u);
    ib = *(void **)(dev + 0x14u);
    v_off = *(int32_t *)(dev + 0xA0u);
    i_off = *(int32_t *)(dev + 0xA8u);
    mode = g_perf_dynlock_fix;

    if (mode != 2 && v_off > 0 && v_off < 960 && i_off > 0 && i_off < 1440) {
        DWORD flags = (mode == 1) ? 0x1000u : 0u; /* D3DLOCK_NOOVERWRITE vs stock 0 */
        hr_v = ((pfn_d3d_buf_lock_t)(*(void ***)vb)[11])(
            vb, (UINT)(v_off * 28), (UINT)((1024 - v_off) * 28), p_vb_ptr, flags);
        hr_i = ((pfn_d3d_buf_lock_t)(*(void ***)ib)[11])(
            ib, (UINT)(i_off * 2), (UINT)((1536 - i_off) * 2), p_ib_ptr, flags);
        if (mode == 1)
            g_stat_dynlock_noow++;
    } else {
        *(int32_t *)(dev + 0xA0u) = 0;
        *(int32_t *)(dev + 0xA8u) = 0;
        hr_v = ((pfn_d3d_buf_lock_t)(*(void ***)vb)[11])(vb, 0u, 0u, p_vb_ptr, 0x2000u);
        hr_i = ((pfn_d3d_buf_lock_t)(*(void ***)ib)[11])(ib, 0u, 0u, p_ib_ptr, 0x2000u);
    }

    if (hr_v == 0 && hr_i == 0)
        return 1u;
    if (hr_v == 0) {
        ((pfn_d3d_buf_unlock_t)(*(void ***)vb)[12])(vb);
        *p_vb_ptr = NULL;
    }
    if (hr_i == 0) {
        ((pfn_d3d_buf_unlock_t)(*(void ***)ib)[12])(ib);
        *p_ib_ptr = NULL;
    }
    return 0u;
}

/* GG_KsgDX9Device_LockBatchBuffers_R134 is __usercall(eax=ksg_dev) */
static void __attribute__((naked)) perf_stub_lock_batch_buffers(void)
{
    __asm__ __volatile__ (
        "push eax\n"
        "call _perf_lock_batch_buffers_c\n"
        "add  esp, 4\n"
        "ret\n"
    );
}

/* RG_BattleHeap_SubmitEffectJob_R124+0x397: 10B dynamic VB Lock Flags=0 -> D3DLOCK_DISCARD */
static uint32_t __attribute__((used)) g_perf_eff_vb_resume_va = 0;

static void __attribute__((naked)) perf_stub_effect_vb_lock(void)
{
    __asm__ __volatile__ (
        "cmp  dword ptr [_g_perf_dynlock_fix], 0\n"
        "jz   1f\n"
        "push 0x2000\n"
        "jmp  2f\n"
        "1:\n"
        "push ebx\n"
        "2:\n"
        "push esi\n"
        "push ebx\n"
        "push ebx\n"
        "push eax\n"
        "mov  eax, [edx + 0x2C]\n"
        "call eax\n"
        "jmp  dword ptr [_g_perf_eff_vb_resume_va]\n"
    );
}

/* ============================================================================
 * 2) Battle-Scoped D3D9 Lockless Fast-Path (CBaseDevice::m_bMultithreaded)
 * ============================================================================ */

typedef struct {
    UINT  AdapterOrdinal;
    UINT  DeviceType;
    HWND  hFocusWindow;
    DWORD BehaviorFlags;
} perf_d3d_cp_t;

typedef long (__stdcall *pfn_d3d_get_cp_t)(void *rawdev, perf_d3d_cp_t *p);

static void    *g_d3d_mt_probed_dev = NULL;
static uint32_t g_d3d_mt_cs_off     = 0;
static uint32_t g_d3d_mt_flag_off   = 0;
static void    *g_d3d_mt_active_dev = NULL;

static int perf_scan_d3d9_mt_pattern(const uint8_t *code, uint32_t *out_cs_off, uint32_t *out_mt_off)
{
    MEMORY_BASIC_INFORMATION mbi;
    int i, j;

    if (!code || VirtualQuery(code, &mbi, sizeof(mbi)) != sizeof(mbi) ||
        mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
        ((uintptr_t)code + 114u > (uintptr_t)mbi.BaseAddress + mbi.RegionSize))
        return 0;

    for (i = 0; i < 96; i++) {
        if (code[i] == 0x8Du && code[i + 2] == 0x04u) {
            uint8_t modrm = code[i + 1];
            uint8_t base_reg = modrm & 7u;
            uint8_t dst_reg  = (modrm >> 3) & 7u;
            if ((modrm & 0xC0u) == 0x40u && (base_reg == 6u || base_reg == 7u || base_reg == 3u)) {
                for (j = i + 3; j < i + 20 && j < 110; j++) {
                    if (code[j] == 0x83u && code[j + 1] == (uint8_t)(0x78u | dst_reg) &&
                        code[j + 2] == 0x18u && code[j + 3] == 0x00u) {
                        *out_cs_off = 0x04u;
                        *out_mt_off = 0x1Cu;
                        return 1;
                    }
                }
            }
        }
    }
    return 0;
}

static void perf_d3d_mt_probe_if_needed(void *rawdev)
{
    static const int k_probe_slots[5] = { 44, 69, 43, 47, 82 };
    void **vt;
    perf_d3d_cp_t cp;
    uint32_t cs_off = 0, mt_off = 0;
    int s;

    if (!rawdev || rawdev == g_d3d_mt_probed_dev)
        return;

    g_d3d_mt_probed_dev = rawdev;
    g_d3d_mt_flag_off   = 0u;
    g_d3d_mt_cs_off     = 0u;

    vt = *(void ***)rawdev;
    if (!vt || !vt[9])
        return;

    memset(&cp, 0, sizeof(cp));
    if (((pfn_d3d_get_cp_t)vt[9])(rawdev, &cp) != 0)
        return;
    if ((cp.BehaviorFlags & 0x04u) == 0u) /* already not multithreaded */
        return;

    for (s = 0; s < 5; s++) {
        if (perf_scan_d3d9_mt_pattern((const uint8_t *)vt[k_probe_slots[s]], &cs_off, &mt_off)) {
            const RTL_CRITICAL_SECTION *cs = (const RTL_CRITICAL_SECTION *)((const uint8_t *)rawdev + cs_off);
            uint32_t cur_mt = *(const uint32_t *)((const uint8_t *)rawdev + mt_off);
            if (cur_mt == 1u && cs->DebugInfo != NULL) {
                g_d3d_mt_cs_off   = cs_off;
                g_d3d_mt_flag_off = mt_off;
                SM5_LOGI("perf", "D3D9 lockless DrawByMode ready (rawdev=%p slot=%d cs=+0x%X mt=+0x%X flags=0x%08lX)",
                         rawdev, k_probe_slots[s], cs_off, mt_off, (unsigned long)cp.BehaviorFlags);
                return;
            }
        }
    }
    SM5_LOGI("perf", "D3D9 lockless probe pattern not matched on rawdev=%p (disabled safely)", rawdev);
}

static void perf_d3d_mt_restore(void)
{
    if (g_d3d_mt_active_dev && g_d3d_mt_flag_off != 0u) {
        *(volatile uint32_t *)((uint8_t *)g_d3d_mt_active_dev + g_d3d_mt_flag_off) = 1u;
        g_d3d_mt_active_dev = NULL;
        g_stat_d3d_mt_frames++;
    }
}

static void perf_on_before_draw(void *main_routine)
{
    uint8_t *ksg_dev, *rawdev, *async_obj;
    const RTL_CRITICAL_SECTION *cs;
    volatile uint32_t *p_mt;

    g_d3d_mt_active_dev = NULL;
    if (!g_perf_d3d_mt_unlock || !main_routine)
        return;
    /* Only unlock during active battle (mode == 0), outside FMV and pause/loading */
    if (*(const int32_t *)((const uint8_t *)main_routine + 0x10) != 0)
        return;
    if (g_va.fps.dat_movie_ctx_ptr &&
        *(void * const *)(uintptr_t)g_va.fps.dat_movie_ctx_ptr != NULL)
        return;
    if (g_va.fps.dat_stage_rt_ptr) {
        const uint8_t *sr = *(const uint8_t * const *)(uintptr_t)g_va.fps.dat_stage_rt_ptr;
        if (!sm5_is_valid_ptr(sr) || (*(const uint32_t *)(sr + 0x160u) & 0x3E0u) != 0u)
            return;
    }
    if (!g_va.fixes.dat_ksg_dx9_dev_ptr)
        return;

    ksg_dev = *(uint8_t * const *)(uintptr_t)g_va.fixes.dat_ksg_dx9_dev_ptr;
    if (!ksg_dev)
        return;
    rawdev = *(uint8_t * const *)(ksg_dev + 0xF8u);
    if (!rawdev)
        return;

    if (rawdev != g_d3d_mt_probed_dev)
        perf_d3d_mt_probe_if_needed(rawdev);
    if (g_d3d_mt_flag_off == 0u)
        return;

    /* Never unlock if background AsyncIOStaticObj worker is active */
    if (g_va.fixes.dat_async_io_ptr) {
        async_obj = *(uint8_t * const *)(uintptr_t)g_va.fixes.dat_async_io_ptr;
        if (async_obj && *(const uint32_t *)(async_obj + 0x18u) != 0u)
            return;
    }

    cs = (const RTL_CRITICAL_SECTION *)(rawdev + g_d3d_mt_cs_off);
    if (cs->RecursionCount != 0 || cs->OwningThread != NULL)
        return;

    p_mt = (volatile uint32_t *)(rawdev + g_d3d_mt_flag_off);
    if (*p_mt != 1u)
        return;

    *p_mt = 0u;
    g_d3d_mt_active_dev = rawdev;
}

static void perf_on_after_draw(void *main_routine)
{
    (void)main_routine;
    perf_d3d_mt_restore();
}

static void perf_on_before_present(void *dx9_dev)
{
    (void)dx9_dev;
    perf_d3d_mt_restore();
}

static void perf_on_after_present(void *dx9_dev, int video_rebuilt, int present_ret)
{
    (void)dx9_dev;
    (void)present_ret;
    if (video_rebuilt) {
        perf_d3dx_cache_clear();
        g_d3d_mt_active_dev = NULL;
        g_d3d_mt_probed_dev = NULL;
        g_d3d_mt_flag_off   = 0u;
        g_d3d_mt_cs_off     = 0u;
    }
}

static void perf_on_after_submode(void *main_routine, int old_mode, int req_mode)
{
    (void)main_routine;
    (void)old_mode;
    (void)req_mode;
    perf_d3d_mt_restore();
    perf_d3dx_cache_clear();
}

/* ============================================================================
 * 3) SSE2 Math & CLSPShadowMapper Kernels
 * ============================================================================ */

static int __cdecl __attribute__((noinline, force_align_arg_pointer))
perf_mat4_mul_sse2(float *out, const float *a, const float *b)
{
    __m128 a0 = _mm_loadu_ps(a + 0);
    __m128 a1 = _mm_loadu_ps(a + 4);
    __m128 a2 = _mm_loadu_ps(a + 8);
    __m128 a3 = _mm_loadu_ps(a + 12);

    __m128 b0 = _mm_loadu_ps(b + 0);
    __m128 b1 = _mm_loadu_ps(b + 4);
    __m128 b2 = _mm_loadu_ps(b + 8);
    __m128 b3 = _mm_loadu_ps(b + 12);

    __m128 r0 = _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(b0, b0, 0x00), a0),
                   _mm_mul_ps(_mm_shuffle_ps(b0, b0, 0x55), a1)),
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(b0, b0, 0xAA), a2),
                   _mm_mul_ps(_mm_shuffle_ps(b0, b0, 0xFF), a3)));
    __m128 r1 = _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(b1, b1, 0x00), a0),
                   _mm_mul_ps(_mm_shuffle_ps(b1, b1, 0x55), a1)),
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(b1, b1, 0xAA), a2),
                   _mm_mul_ps(_mm_shuffle_ps(b1, b1, 0xFF), a3)));
    __m128 r2 = _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(b2, b2, 0x00), a0),
                   _mm_mul_ps(_mm_shuffle_ps(b2, b2, 0x55), a1)),
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(b2, b2, 0xAA), a2),
                   _mm_mul_ps(_mm_shuffle_ps(b2, b2, 0xFF), a3)));
    __m128 r3 = _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(b3, b3, 0x00), a0),
                   _mm_mul_ps(_mm_shuffle_ps(b3, b3, 0x55), a1)),
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(b3, b3, 0xAA), a2),
                   _mm_mul_ps(_mm_shuffle_ps(b3, b3, 0xFF), a3)));

    _mm_storeu_ps(out + 0,  r0);
    _mm_storeu_ps(out + 4,  r1);
    _mm_storeu_ps(out + 8,  r2);
    _mm_storeu_ps(out + 12, r3);
    return (int)(uintptr_t)out;
}

static float * __cdecl __attribute__((noinline, force_align_arg_pointer))
perf_mat4_transpose_sse2(float *out, const float *in)
{
    __m128 r0 = _mm_loadu_ps(in + 0);
    __m128 r1 = _mm_loadu_ps(in + 4);
    __m128 r2 = _mm_loadu_ps(in + 8);
    __m128 r3 = _mm_loadu_ps(in + 12);
    _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
    _mm_storeu_ps(out + 0,  r0);
    _mm_storeu_ps(out + 4,  r1);
    _mm_storeu_ps(out + 8,  r2);
    _mm_storeu_ps(out + 12, r3);
    return out;
}

static inline __m128 perf_mat4_mul_vec4_sse2(const float *m, __m128 v)
{
    __m128 r0 = _mm_loadu_ps(m + 0);
    __m128 r1 = _mm_loadu_ps(m + 4);
    __m128 r2 = _mm_loadu_ps(m + 8);
    __m128 r3 = _mm_loadu_ps(m + 12);
    return _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(r0, _mm_shuffle_ps(v, v, 0x00)),
                   _mm_mul_ps(r1, _mm_shuffle_ps(v, v, 0x55))),
        _mm_add_ps(_mm_mul_ps(r2, _mm_shuffle_ps(v, v, 0xAA)),
                   _mm_mul_ps(r3, _mm_shuffle_ps(v, v, 0xFF))));
}

static inline float perf_dot4_sse2(__m128 a, __m128 b)
{
    __m128 prod = _mm_mul_ps(a, b);
    __m128 shuf = _mm_shuffle_ps(prod, prod, 0xB1);
    __m128 sums = _mm_add_ps(prod, shuf);
    __m128 s    = _mm_add_ss(sums, _mm_movehl_ps(sums, sums));
    return _mm_cvtss_f32(s);
}

static int __fastcall __attribute__((noinline, force_align_arg_pointer))
perf_shadow_append_caster_sse2(uint8_t *mapper, void *edx_unused, const float *p_box)
{
    static const uint8_t k_edges[12][2] = {
        {0,1}, {2,3}, {0,2}, {1,3},
        {4,5}, {6,7}, {4,6}, {5,7},
        {0,4}, {1,5}, {2,6}, {3,7}
    };
    const float *m_opt = *(const float * const *)(p_box + 8);
    float m_buf[16];
    const float *M;
    __m128 src_c[8], clip_c[8], clip_p[6], src_p[6];
    float d_sc[6][8], d_cs[6][8];
    uint32_t src_in[8], clip_in[8];
    uint32_t clip_plane_mask, clip_pair_mask;
    __m128 out_pts[24];
    int n_out = 0;
    int all_src_in = 1, all_clip_in = 1;
    int p, c, e;
    (void)edx_unused;

    g_stat_shadow_box_tot++;

    if (m_opt != NULL) {
        perf_mat4_mul_sse2(m_buf, (const float *)(mapper + 0x2B8u), m_opt);
        M = m_buf;
    } else {
        M = (const float *)(mapper + 0x2B8u);
    }

    /* 1) Build 8 oriented box corners in light-view space */
    {
        __m128 v_orig = _mm_loadu_ps(p_box + 0);
        __m128 v_targ = _mm_loadu_ps(p_box + 4);
        __m128 v_diff = _mm_sub_ps(v_targ, v_orig);
        __m128 c0     = perf_mat4_mul_vec4_sse2(M, v_orig);
        __m128 dm     = perf_mat4_mul_vec4_sse2(M, v_diff);
        float dmf[4];
        __m128 ex, ey, ez;
        _mm_storeu_ps(dmf, dm);
        {
            float s0 = M[0] * dmf[0] + M[1] * dmf[1] + M[2]  * dmf[2];
            float s1 = M[4] * dmf[0] + M[5] * dmf[1] + M[6]  * dmf[2];
            float s2 = M[8] * dmf[0] + M[9] * dmf[1] + M[10] * dmf[2];
            ex = _mm_mul_ps(_mm_loadu_ps(M + 0), _mm_set1_ps(s0));
            ey = _mm_mul_ps(_mm_loadu_ps(M + 4), _mm_set1_ps(s1));
            ez = _mm_mul_ps(_mm_loadu_ps(M + 8), _mm_set1_ps(s2));
        }
        src_c[0] = c0;
        src_c[1] = _mm_add_ps(c0, ez);
        src_c[2] = _mm_add_ps(c0, ey);
        src_c[3] = _mm_add_ps(src_c[2], ez);
        src_c[4] = _mm_add_ps(c0, ex);
        src_c[5] = _mm_add_ps(src_c[4], ez);
        src_c[6] = _mm_add_ps(src_c[4], ey);
        src_c[7] = _mm_add_ps(src_c[6], ez);
    }

    /* 2) Test all 8 source corners against clip frustum 6 planes */
    clip_plane_mask = *(const uint32_t *)(mapper + 0x5A8u);
    clip_pair_mask  = *(const uint32_t *)(mapper + 0x5ACu);
    for (c = 0; c < 8; c++) src_in[c] = 0u;

    for (p = 0; p < 6; p++) {
        uint32_t bit = 1u << p;
        int active = (clip_plane_mask & bit) ? 1 : 0;
        int any_inside = 0;
        clip_p[p] = _mm_loadu_ps((const float *)(mapper + 0x548u + (uint32_t)p * 16u));
        for (c = 0; c < 8; c++) {
            float d = perf_dot4_sse2(clip_p[p], src_c[c]);
            d_sc[p][c] = d;
            if (!active || d >= 0.0f) {
                src_in[c] |= bit;
                any_inside = 1;
            }
        }
        if (active && !any_inside) {
            g_stat_shadow_box_rej++;
            return 0;
        }
    }

    /* Fast-Accept: all 8 oriented box corners inside clip frustum */
    if ((src_in[0] & src_in[1] & src_in[2] & src_in[3] &
         src_in[4] & src_in[5] & src_in[6] & src_in[7]) == 63u) {
        for (c = 0; c < 8; c++) out_pts[c] = src_c[c];
        n_out = 8;
        g_stat_shadow_box_acc++;
        goto done_clip;
    }

    /* 3) Build 6 box face planes */
    {
        float c0f[4], c7f[4];
        int ax;
        _mm_storeu_ps(c0f, src_c[0]);
        _mm_storeu_ps(c7f, src_c[7]);
        for (ax = 0; ax < 3; ax++) {
            float rx = M[ax * 4 + 0];
            float ry = M[ax * 4 + 1];
            float rz = M[ax * 4 + 2];
            float len2 = rx * rx + ry * ry + rz * rz;
            float inv_l = (len2 > 1e-20f) ? (1.0f / sqrtf(len2)) : 0.0f;
            float nx = rx * inv_l, ny = ry * inv_l, nz = rz * inv_l;
            float w_pos = -(nx * c0f[0] + ny * c0f[1] + nz * c0f[2]);
            float w_neg =  (nx * c7f[0] + ny * c7f[1] + nz * c7f[2]);
            src_p[ax * 2 + 0] = _mm_set_ps(w_pos,  nz,  ny,  nx);
            src_p[ax * 2 + 1] = _mm_set_ps(w_neg, -nz, -ny, -nx);
        }
    }

    /* 4) Test 8 clip corners against 6 box face planes */
    for (c = 0; c < 8; c++) {
        clip_c[c] = _mm_loadu_ps((const float *)(mapper + 0x4C8u + (uint32_t)c * 16u));
        clip_in[c] = 0u;
    }
    for (p = 0; p < 6; p++) {
        uint32_t bit = 1u << p;
        int any_inside = 0;
        for (c = 0; c < 8; c++) {
            float d = perf_dot4_sse2(src_p[p], clip_c[c]);
            d_cs[p][c] = d;
            if (d >= 0.0f) {
                clip_in[c] |= bit;
                any_inside = 1;
            }
        }
        if (!any_inside) {
            int any_src = 0;
            for (c = 0; c < 8; c++) {
                if (src_in[c] == 63u) { any_src = 1; break; }
            }
            if (!any_src) {
                g_stat_shadow_box_rej++;
                return 0;
            }
        }
    }

    /* 5) Emit corners strictly inside opposite volume */
    for (c = 0; c < 8; c++) {
        if (src_in[c] == 63u)  out_pts[n_out++] = src_c[c];
        else                   all_src_in = 0;
        if (clip_in[c] == 63u) out_pts[n_out++] = clip_c[c];
        else                   all_clip_in = 0;
    }

    /* 6) Clip edges against opposite planes */
    if (!all_src_in && !all_clip_in) {
        for (e = 0; e < 12; e++) {
            int i0 = k_edges[e][0], i1 = k_edges[e][1];
            uint32_t src_diff  = src_in[i0] ^ src_in[i1];
            uint32_t clip_diff = (clip_pair_mask & (1u << e)) ? (clip_in[i0] ^ clip_in[i1]) : 0u;
            if ((src_diff | clip_diff) == 0u) continue;

            for (p = 0; p < 6; p++) {
                uint32_t bit = 1u << p;
                if (src_diff & bit) {
                    float d0 = d_sc[p][i0], d1 = d_sc[p][i1], denom = d0 - d1;
                    if (denom != 0.0f) {
                        float t = d0 / denom;
                        if (t > 0.0f && t <= 1.0f) {
                            __m128 pt = _mm_add_ps(_mm_mul_ps(src_c[i0], _mm_set1_ps(1.0f - t)),
                                                   _mm_mul_ps(src_c[i1], _mm_set1_ps(t)));
                            int k, ok = 1;
                            for (k = 0; k < 6; k++) {
                                if (k != p && (clip_plane_mask & (1u << k)) != 0u &&
                                    perf_dot4_sse2(clip_p[k], pt) < 0.0f) {
                                    ok = 0;
                                    break;
                                }
                            }
                            if (ok) {
                                if (n_out == 24) goto done_clip;
                                out_pts[n_out++] = pt;
                            }
                        }
                    }
                }
                if (clip_diff & bit) {
                    float d0 = d_cs[p][i0], d1 = d_cs[p][i1], denom = d0 - d1;
                    if (denom != 0.0f) {
                        float t = d0 / denom;
                        if (t > 0.0f && t <= 1.0f) {
                            __m128 pt = _mm_add_ps(_mm_mul_ps(clip_c[i0], _mm_set1_ps(1.0f - t)),
                                                   _mm_mul_ps(clip_c[i1], _mm_set1_ps(t)));
                            int k, ok = 1;
                            for (k = 0; k < 6; k++) {
                                if (k != p && perf_dot4_sse2(src_p[k], pt) < 0.0f) {
                                    ok = 0;
                                    break;
                                }
                            }
                            if (ok) {
                                if (n_out == 24) goto done_clip;
                                out_pts[n_out++] = pt;
                            }
                        }
                    }
                }
            }
        }
    }

done_clip:
    if (n_out == 0)
        return 0;

    /* 7) Project clipped points through mat_3D8 & compute min/max bounds */
    {
        const float *mat3d8 = (const float *)(mapper + 0x3D8u);
        __m128 r0 = _mm_loadu_ps(mat3d8 + 0);
        __m128 r1 = _mm_loadu_ps(mat3d8 + 4);
        __m128 r2 = _mm_loadu_ps(mat3d8 + 8);
        __m128 r3 = _mm_loadu_ps(mat3d8 + 12);
        __m128 vmin = _mm_set_ps(1.0f,  3.3e33f,  3.3e33f,  3.3e33f);
        __m128 vmax = _mm_set_ps(1.0f, -3.3e33f, -3.3e33f, -3.3e33f);
        float bmin[4], bmax[4];
        const float *clip_min = (const float *)(mapper + 0x2F8u);
        const float *clip_max = (const float *)(mapper + 0x308u);
        int i;

        for (i = 0; i < n_out; i++) {
            __m128 v = out_pts[i];
            __m128 pr = _mm_add_ps(
                _mm_add_ps(_mm_mul_ps(r0, _mm_shuffle_ps(v, v, 0x00)),
                           _mm_mul_ps(r1, _mm_shuffle_ps(v, v, 0x55))),
                _mm_add_ps(_mm_mul_ps(r2, _mm_shuffle_ps(v, v, 0xAA)),
                           _mm_mul_ps(r3, _mm_shuffle_ps(v, v, 0xFF))));
            float w = _mm_cvtss_f32(_mm_shuffle_ps(pr, pr, 0xFF));
            if (w != 0.0f)
                pr = _mm_mul_ps(pr, _mm_set1_ps(1.0f / w));
            vmin = _mm_min_ps(vmin, pr);
            vmax = _mm_max_ps(vmax, pr);
        }

        _mm_storeu_ps(bmin, vmin);
        _mm_storeu_ps(bmax, vmax);
        bmin[3] = 1.0f;
        bmax[3] = 1.0f;

        if (bmin[2] >= clip_max[2])
            return 0;
        {
            float min_x = (clip_min[0] > bmin[0]) ? clip_min[0] : bmin[0];
            float max_x = (clip_max[0] < bmax[0]) ? clip_max[0] : bmax[0];
            if (max_x <= min_x) return 0;
            {
                float min_y = (clip_min[1] > bmin[1]) ? clip_min[1] : bmin[1];
                float max_y = (clip_max[1] < bmax[1]) ? clip_max[1] : bmax[1];
                if (max_y <= min_y) return 0;
            }
        }

        /* 8) Append points to mapper->p_shadow_points & update mapper->proj_bounds */
        {
            float *dst_pts = *(float **)(mapper + 0x5B4u);
            uint32_t cur_n = *(uint32_t *)(mapper + 0x5B8u);
            uint32_t cap   = *(uint32_t *)(mapper + 0x5BCu);
            if (dst_pts && (cap == 0u || cur_n + (uint32_t)n_out <= cap)) {
                memcpy(dst_pts + cur_n * 4u, out_pts, (size_t)n_out * 16u);
                *(uint32_t *)(mapper + 0x5B8u) = cur_n + (uint32_t)n_out;
            }
        }
        {
            float *pmin = (float *)(mapper + 0x318u);
            float *pmax = (float *)(mapper + 0x328u);
            _mm_storeu_ps(pmin, _mm_min_ps(_mm_loadu_ps(pmin), _mm_loadu_ps(bmin)));
            _mm_storeu_ps(pmax, _mm_max_ps(_mm_loadu_ps(pmax), _mm_loadu_ps(bmax)));
        }
        *(float *)(mapper + 0x35Cu) = bmin[2];
        return 1;
    }
}

static float * __fastcall __attribute__((noinline, force_align_arg_pointer))
perf_proj_bounds_sse2(float *bounds, void *edx_unused,
                      const float *p_points, uint32_t n_count, const float *p_matrix)
{
    __m128 r0, r1, r2, r3, vmin, vmax;
    uint32_t i;
    (void)edx_unused;

    if (n_count == 0u)
        return NULL;

    r0 = _mm_loadu_ps(p_matrix + 0);
    r1 = _mm_loadu_ps(p_matrix + 4);
    r2 = _mm_loadu_ps(p_matrix + 8);
    r3 = _mm_loadu_ps(p_matrix + 12);
    vmin = _mm_loadu_ps(bounds + 0);
    vmax = _mm_loadu_ps(bounds + 4);

    for (i = 0; i < n_count; i++, p_points += 4) {
        __m128 v = _mm_loadu_ps(p_points);
        __m128 pr = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(r0, _mm_shuffle_ps(v, v, 0x00)),
                       _mm_mul_ps(r1, _mm_shuffle_ps(v, v, 0x55))),
            _mm_add_ps(_mm_mul_ps(r2, _mm_shuffle_ps(v, v, 0xAA)),
                       _mm_mul_ps(r3, _mm_shuffle_ps(v, v, 0xFF))));
        float w = _mm_cvtss_f32(_mm_shuffle_ps(pr, pr, 0xFF));
        if (w != 0.0f)
            pr = _mm_mul_ps(pr, _mm_set1_ps(1.0f / w));
        vmin = _mm_min_ps(vmin, pr);
        vmax = _mm_max_ps(vmax, pr);
    }

    _mm_storeu_ps(bounds + 0, vmin);
    _mm_storeu_ps(bounds + 4, vmax);
    bounds[3] = 1.0f;
    bounds[7] = 1.0f;
    return bounds + 4;
}

/* ============================================================================
 * 4) 6-Site ID3DXConstantTable Direct SetVSCF / SetPSCF Bypass
 * ============================================================================ */

typedef struct {
    const char *Name;
    uint32_t    RegisterSet;
    uint32_t    RegisterIndex;
    uint32_t    RegisterCount;
    uint32_t    Class;
    uint32_t    Type;
    uint32_t    Rows;
    uint32_t    Columns;
    uint32_t    Elements;
    uint32_t    StructMembers;
    uint32_t    Bytes;
    const void *DefaultValue;
} perf_d3dx_desc_t;

typedef long (__stdcall *pfn_get_cdesc_t)(void *ct, const void *handle, perf_d3dx_desc_t *desc, UINT *cnt);
typedef long (__stdcall *pfn_ct_set_arr_t)(void *ct, void *rawdev, const void *handle, const float *data, UINT cnt);
typedef long (__stdcall *pfn_dev_set_cf_t)(void *rawdev, UINT start, const float *data, UINT cnt);

#define PERF_D3DX_CACHE_SIZE 2048u
#define PERF_D3DX_CACHE_MASK (PERF_D3DX_CACHE_SIZE - 1u)

typedef struct {
    const void *ctable;
    const void *handle;
    uint16_t    reg_idx;
    uint16_t    reg_cnt;
    uint8_t     reg_set;
    uint8_t     cls;
    uint8_t     type;
    uint8_t     rows_cols;
} perf_d3dx_entry_t;

static perf_d3dx_entry_t g_d3dx_cache[PERF_D3DX_CACHE_SIZE];

void perf_d3dx_cache_clear(void)
{
    memset(g_d3dx_cache, 0, sizeof(g_d3dx_cache));
}

static inline const perf_d3dx_entry_t *perf_d3dx_lookup(void *ctable, const void *handle)
{
    uint32_t h = (((uint32_t)(uintptr_t)ctable >> 4) ^ ((uint32_t)(uintptr_t)handle * 2654435761u)) & PERF_D3DX_CACHE_MASK;
    perf_d3dx_entry_t *e0 = &g_d3dx_cache[h];
    perf_d3dx_entry_t *e1;
    perf_d3dx_desc_t desc;
    UINT cnt = 1u;
    long hr;

    if (e0->ctable == ctable && e0->handle == handle) return e0;
    e1 = &g_d3dx_cache[(h + 1u) & PERF_D3DX_CACHE_MASK];
    if (e1->ctable == ctable && e1->handle == handle) return e1;

    memset(&desc, 0, sizeof(desc));
    hr = ((pfn_get_cdesc_t)(*(void ***)ctable)[6])(ctable, handle, &desc, &cnt);
    if (hr != 0 || cnt != 1u) return NULL;

    if (e0->ctable != NULL && e1->ctable == NULL) e0 = e1;
    e0->ctable    = ctable;
    e0->handle    = handle;
    e0->reg_idx   = (uint16_t)desc.RegisterIndex;
    e0->reg_cnt   = (uint16_t)desc.RegisterCount;
    e0->reg_set   = (uint8_t)desc.RegisterSet;
    e0->cls       = (uint8_t)desc.Class;
    e0->type      = (uint8_t)desc.Type;
    e0->rows_cols = (uint8_t)(((desc.Rows & 0xFu) << 4) | (desc.Columns & 0xFu));
    return e0;
}

static inline long perf_d3dx_vec_arr_impl(uint8_t *ksg_dev, const void *handle,
                                          uint32_t count, const float *data, int is_ps)
{
    uint8_t *wrap = *(uint8_t **)(ksg_dev + (is_ps ? 0x13Cu : 0x134u));
    void *rawdev  = *(void **)(wrap + 0x08u);
    void *ctable  = *(void **)(wrap + 0x0Cu);

    if (g_perf_d3dx_fast && ctable && rawdev && handle && data && count > 0u) {
        const perf_d3dx_entry_t *e = perf_d3dx_lookup(ctable, handle);
        if (e && e->reg_set == 2u && e->type == 3u && (e->cls == 1u || e->cls == 2u || e->cls == 3u)) {
            UINT n = (count < (uint32_t)e->reg_cnt) ? (UINT)count : (UINT)e->reg_cnt;
            g_stat_d3dx_hits++;
            if (n == 0u) return 0;
            return ((pfn_dev_set_cf_t)(*(void ***)rawdev)[is_ps ? 109 : 94])(rawdev, e->reg_idx, data, n);
        }
    }
    g_stat_d3dx_fallbacks++;
    return ((pfn_ct_set_arr_t)(*(void ***)ctable)[20])(ctable, rawdev, handle, data, count);
}

static inline long perf_d3dx_mat_arr_impl(uint8_t *ksg_dev, const void *handle,
                                          uint32_t count, const float *data, int is_ps)
{
    uint8_t *wrap = *(uint8_t **)(ksg_dev + (is_ps ? 0x13Cu : 0x134u));
    void *rawdev  = *(void **)(wrap + 0x08u);
    void *ctable  = *(void **)(wrap + 0x0Cu);

    if (g_perf_d3dx_fast && ctable && rawdev && handle && data && count > 0u) {
        const perf_d3dx_entry_t *e = perf_d3dx_lookup(ctable, handle);
        if (e && e->reg_set == 2u && e->type == 3u && e->rows_cols == 0x44u) {
            UINT n = count * 4u;
            if (n > (uint32_t)e->reg_cnt) n = (UINT)e->reg_cnt;
            if (e->cls == 2u) {
                g_stat_d3dx_hits++;
                if (n == 0u) return 0;
                return ((pfn_dev_set_cf_t)(*(void ***)rawdev)[is_ps ? 109 : 94])(rawdev, e->reg_idx, data, n);
            }
            if (e->cls == 3u && count <= 64u) {
                float tmp[64 * 16];
                uint32_t m;
                for (m = 0; m < count; m++) {
                    const float *src = data + m * 16u;
                    float *dst = tmp + m * 16u;
                    __m128 r0 = _mm_loadu_ps(src + 0);
                    __m128 r1 = _mm_loadu_ps(src + 4);
                    __m128 r2 = _mm_loadu_ps(src + 8);
                    __m128 r3 = _mm_loadu_ps(src + 12);
                    _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
                    _mm_storeu_ps(dst + 0,  r0);
                    _mm_storeu_ps(dst + 4,  r1);
                    _mm_storeu_ps(dst + 8,  r2);
                    _mm_storeu_ps(dst + 12, r3);
                }
                g_stat_d3dx_hits++;
                if (n == 0u) return 0;
                return ((pfn_dev_set_cf_t)(*(void ***)rawdev)[is_ps ? 109 : 94])(rawdev, e->reg_idx, tmp, n);
            }
        }
    }
    g_stat_d3dx_fallbacks++;
    return ((pfn_ct_set_arr_t)(*(void ***)ctable)[22])(ctable, rawdev, handle, data, count);
}

static inline long perf_d3dx_flt_arr_impl(uint8_t *ksg_dev, const void *handle,
                                          uint32_t count, const float *data, int is_ps)
{
    uint8_t *wrap = *(uint8_t **)(ksg_dev + (is_ps ? 0x13Cu : 0x134u));
    void *rawdev  = *(void **)(wrap + 0x08u);
    void *ctable  = *(void **)(wrap + 0x0Cu);

    if (g_perf_d3dx_fast && ctable && rawdev && handle && data && count > 0u) {
        const perf_d3dx_entry_t *e = perf_d3dx_lookup(ctable, handle);
        if (e && e->reg_set == 2u && e->type == 3u && e->reg_cnt >= 1u) {
            if (count == 1u && e->cls == 0u && e->rows_cols == 0x11u) {
                float tmp[4] = { data[0], 0.0f, 0.0f, 0.0f };
                g_stat_d3dx_hits++;
                return ((pfn_dev_set_cf_t)(*(void ***)rawdev)[is_ps ? 109 : 94])(rawdev, e->reg_idx, tmp, 1u);
            }
            if (count == 4u && e->cls == 1u && e->rows_cols == 0x14u) {
                g_stat_d3dx_hits++;
                return ((pfn_dev_set_cf_t)(*(void ***)rawdev)[is_ps ? 109 : 94])(rawdev, e->reg_idx, data, 1u);
            }
        }
    }
    g_stat_d3dx_fallbacks++;
    return ((pfn_ct_set_arr_t)(*(void ***)ctable)[18])(ctable, rawdev, handle, data, count);
}

static long __fastcall __attribute__((noinline, force_align_arg_pointer))
perf_d3dx_vs_vec(uint8_t *ksg_dev, void *edx_unused, const void *handle, uint32_t count, const float *data)
{ (void)edx_unused; return perf_d3dx_vec_arr_impl(ksg_dev, handle, count, data, 0); }

static long __fastcall __attribute__((noinline, force_align_arg_pointer))
perf_d3dx_ps_vec(uint8_t *ksg_dev, void *edx_unused, const void *handle, uint32_t count, const float *data)
{ (void)edx_unused; return perf_d3dx_vec_arr_impl(ksg_dev, handle, count, data, 1); }

static long __fastcall __attribute__((noinline, force_align_arg_pointer))
perf_d3dx_vs_mat(uint8_t *ksg_dev, void *edx_unused, const void *handle, uint32_t count, const float *data)
{ (void)edx_unused; return perf_d3dx_mat_arr_impl(ksg_dev, handle, count, data, 0); }

static long __fastcall __attribute__((noinline, force_align_arg_pointer))
perf_d3dx_ps_mat(uint8_t *ksg_dev, void *edx_unused, const void *handle, uint32_t count, const float *data)
{ (void)edx_unused; return perf_d3dx_mat_arr_impl(ksg_dev, handle, count, data, 1); }

static long __fastcall __attribute__((noinline, force_align_arg_pointer))
perf_d3dx_vs_flt(uint8_t *ksg_dev, void *edx_unused, const void *handle, uint32_t count, const float *data)
{ (void)edx_unused; return perf_d3dx_flt_arr_impl(ksg_dev, handle, count, data, 0); }

static long __fastcall __attribute__((noinline, force_align_arg_pointer))
perf_d3dx_ps_flt(uint8_t *ksg_dev, void *edx_unused, const void *handle, uint32_t count, const float *data)
{ (void)edx_unused; return perf_d3dx_flt_arr_impl(ksg_dev, handle, count, data, 1); }

/* ============================================================================
 * 5) B72: Deduplicate RG_ksg2_CDX9TexContext_ApplyFilterMode_R189 (0x408B60)
 *
 * IDA XMM liveness audit:
 *   0x408B60 and its direct caller 0x49C810 (RG_SceneObjSlot_SwapRenderable_R2)
 *   are pure-integer functions, while 0x496A70 (UpdateSlotsD) keeps xmm1..xmm6
 *   live across calls to 0x49C810. Compiled with target("no-sse,fpmath=387") and pure
 *   scalar integer ops -> 0 XMM instructions emitted, 0.00 ns XMM overhead!
 * ============================================================================ */

typedef short (__stdcall *pfn_apply_filter_mode_t)(uintptr_t ctx, int32_t *list);

typedef struct perf_b72_key_s {
    uintptr_t list;
    uint32_t  count;
    uint32_t  mode;
    uint32_t  bits;
    uintptr_t head;
    uintptr_t tail;
    uint32_t  frame;
} perf_b72_key_t;

static void          *g_perf_b72_tramp = NULL;
static perf_b72_key_t g_perf_b72_last;

static uint32_t __attribute__((target("no-sse,fpmath=387"))) perf_b72_mode_val(void)
{
    uintptr_t ts = 0u;
    if (g_va.audio.dat_tableset_ptr)
        ts = *(const volatile uintptr_t *)g_va.audio.dat_tableset_ptr;
    if (!ts && g_va.ui.fn_tableset_get)
        ts = ((uintptr_t (__cdecl *)(void))g_va.ui.fn_tableset_get)();
    if (!sm5_is_user_ptr(ts))
        return 0u;
    return *(const volatile uint32_t *)(ts + SM5_OFF_TS_FILTER_MODE);
}

static uint32_t __attribute__((target("no-sse,fpmath=387"))) perf_b72_frame_ctr(void)
{
    uintptr_t scene = 0u;
    if (g_va.gfx.dat_scene_ptr)
        scene = *(const volatile uintptr_t *)g_va.gfx.dat_scene_ptr;
    if (!sm5_is_user_ptr(scene))
        return 0u;
    return *(const volatile uint32_t *)(scene + SM5_OFF_SCENE_PRESENT_CTR);
}

static short __stdcall __attribute__((noinline, target("no-sse,fpmath=387")))
perf_b72_apply_filter_mode(uintptr_t ctx, int32_t *list)
{
    uint32_t n, mode, fa, fb, fc, bits, i;
    int32_t *base;
    int      cur_mode = g_perf_b72_mode;

    if (cur_mode == 0 && g_perf_b72_tramp)
        return ((pfn_apply_filter_mode_t)g_perf_b72_tramp)(ctx, list);

    if (!sm5_is_valid_ptr(list))
        return 0;
    n = (uint32_t)list[2];
    if (n == 0u || n > 0x100000u)
        return 0;
    base = (int32_t *)(uintptr_t)list[4];
    if (!sm5_is_valid_ptr(base))
        return 0;

    g_stat_b72_calls++;

    mode = perf_b72_mode_val();
    if (mode == 0u) {
        if (!sm5_is_user_ptr(ctx))
            return 0;
        {
            uint32_t w = *(const volatile uint32_t *)(ctx + 0x150u);
            fa = ((w & 0x04000000u) != 0u) + 1u;
            fb = ((w & 0x00000400u) != 0u) + 1u;
            fc = 2u;
        }
    } else if (mode <= 2u) {
        fa = 1u;
        fb = 1u;
        fc = 2u;
    } else {
        fa = 0u;
        fb = 0u;
        fc = 0u;
    }
    bits = (fa & 0xFu) | ((fb & 0xFu) << 4) | ((fc & 0xFu) << 8);

    if (cur_mode == 1) {
        uint32_t frame = perf_b72_frame_ctr();
        if (frame != 0u) {
            uintptr_t lptr = (uintptr_t)list;
            uintptr_t head = (uintptr_t)(uint32_t)base[0];
            uintptr_t tail = (uintptr_t)(uint32_t)base[n - 1u];
            if (g_perf_b72_last.frame == frame &&
                g_perf_b72_last.list  == lptr  &&
                g_perf_b72_last.count == n     &&
                g_perf_b72_last.mode  == mode  &&
                g_perf_b72_last.bits  == bits  &&
                g_perf_b72_last.head  == head  &&
                g_perf_b72_last.tail  == tail) {
                g_stat_b72_skips++;
                return 0;
            }
            g_perf_b72_last.list  = lptr;
            g_perf_b72_last.count = n;
            g_perf_b72_last.mode  = mode;
            g_perf_b72_last.bits  = bits;
            g_perf_b72_last.head  = head;
            g_perf_b72_last.tail  = tail;
            g_perf_b72_last.frame = frame;
        }
    }

    for (i = 0u; i < n; i++) {
        uintptr_t obj = (uintptr_t)(uint32_t)base[i];
        volatile uint16_t *p_flags = (volatile uint16_t *)(obj + 0x0Au);
        *p_flags = (uint16_t)((*p_flags & 0xF000u) | bits);
    }
    return 0;
}

int perf_engine_install_filter_dedup(void)
{
    static const uint8_t k_exp[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8 };

    if (!g_va.fixes.fn_apply_filter_mode)
        return 0;

    /* Always install lightweight detour so FilterDedupMode (SM5_APPLY_LIVE)
     * can be toggled 0 <-> 1 <-> 2 from the overlay menu without restart. */
    memset(&g_perf_b72_last, 0, sizeof(g_perf_b72_last));
    if (!sm5_hook_install_detour(g_va.fixes.fn_apply_filter_mode, k_exp, NULL, 6u,
                                 (void *)perf_b72_apply_filter_mode,
                                 &g_perf_b72_tramp, "perf.b72_filter_dedup"))
        return 0;

    SM5_LOGI("perf", "B72 FilterDedup armed @ 0x%08X (mode=%d, 0-XMM no-sse)",
             (unsigned)g_va.fixes.fn_apply_filter_mode, g_perf_b72_mode);
    return 1;
}

/* ============================================================================
 * Install / Shutdown
 * ============================================================================ */

static int perf_patch_jmp_nop(const char *tag, uintptr_t va, size_t len,
                              const void *target, const uint8_t *expect, size_t exp_len)
{
    uint8_t buf[16];
    int32_t rel;
    if (len < 5u || len > sizeof(buf)) return 0;
    if (expect && exp_len > 0 && !sm5_hook_verify_masked(va, expect, NULL, exp_len)) {
        SM5_LOGE("perf", "%s: verify failed @ 0x%08X", tag, (unsigned)va);
        return 0;
    }
    rel = (int32_t)((uintptr_t)target - (va + 5u));
    buf[0] = 0xE9u;
    memcpy(buf + 1, &rel, 4u);
    if (len > 5u) memset(buf + 5, 0x90, len - 5u);
    return sm5_hook_write_bytes(va, buf, len, tag, SM5_HOOK_FLAG_NONE);
}

int perf_engine_install(void)
{
    int hooks_ok = 0;

    perf_d3dx_cache_clear();

    /* 1) Affinity Unlock (15B @ 0x61397B -> EB 0D + 13x90) */
    if (g_perf_affinity_unlock && g_va.fixes.va_affinity_patch) {
        static const uint8_t k_exp_aff[2] = { 0x6A, 0x01 };
        uint8_t patch[15];
        patch[0] = 0xEB;
        patch[1] = 0x0D;
        memset(patch + 2, 0x90, 13);
        if (sm5_hook_verify_masked(g_va.fixes.va_affinity_patch, k_exp_aff, NULL, 2u) &&
            sm5_hook_write_bytes(g_va.fixes.va_affinity_patch, patch, 15u,
                                 "perf.affinity_unlock", SM5_HOOK_FLAG_NONE)) {
            hooks_ok++;
            DWORD_PTR proc_mask = 0, sys_mask = 0;
            if (GetProcessAffinityMask(GetCurrentProcess(), &proc_mask, &sys_mask) && proc_mask)
                SetThreadAffinityMask(GetCurrentThread(), proc_mask);
        }
    }

    /* 2) Dynamic VB/IB Lock NOOVERWRITE + Effect VB DISCARD */
    if (g_va.fixes.fn_lock_batch_buffers) {
        static const uint8_t k_exp_vb[6] = { 0x83, 0xEC, 0x08, 0x53, 0x55, 0x56 };
        if (perf_patch_jmp_nop("perf.lock_batch_buffers",
                               g_va.fixes.fn_lock_batch_buffers, 6u,
                               (const void *)perf_stub_lock_batch_buffers, k_exp_vb, 6u))
            hooks_ok++;
    }
    if (g_va.fixes.va_effect_vb_lock) {
        static const uint8_t k_exp_eff[10] = { 0x53,0x56,0x53,0x53,0x50,0x8B,0x42,0x2C,0xFF,0xD0 };
        g_perf_eff_vb_resume_va = (uint32_t)(g_va.fixes.va_effect_vb_lock + 10u);
        if (perf_patch_jmp_nop("perf.effect_vb_lock",
                               g_va.fixes.va_effect_vb_lock, 10u,
                               (const void *)perf_stub_effect_vb_lock, k_exp_eff, 10u))
            hooks_ok++;
    }

    /* 3) Optional VSync Override (3B @ 0x406039) */
    if (g_perf_vsync_override != 0 && g_va.fixes.va_vsync_patch) {
        static const uint8_t k_exp_vs[3] = { 0x8B, 0x55, 0x68 };
        static const uint8_t k_off[3]    = { 0x31, 0xD2, 0x90 };
        static const uint8_t k_on[3]     = { 0x6A, 0x01, 0x5A };
        const uint8_t *p = (g_perf_vsync_override == 1) ? k_off : k_on;
        if (sm5_hook_patch_masked(g_va.fixes.va_vsync_patch, k_exp_vs, NULL, p, 3u,
                                  "perf.vsync_override"))
            hooks_ok++;
    }

    /* 4) SSE2 Hot Math & CLSPShadowMapper Kernels */
    if (g_perf_sse2_math) {
        static const uint8_t k_exp_mul[6]  = { 0x8B, 0x44, 0x24, 0x04, 0x81, 0xEC };
        static const uint8_t k_exp_trn[6]  = { 0x8B, 0x44, 0x24, 0x04, 0x83, 0xEC };
        static const uint8_t k_exp_app[6]  = { 0x81, 0xEC, 0xA0, 0x02, 0x00, 0x00 };
        static const uint8_t k_exp_prj[6]  = { 0x83, 0xEC, 0x10, 0x55, 0x8B, 0x6C };
        if (g_va.fixes.fn_mat4_multiply &&
            perf_patch_jmp_nop("perf.mat4_mul_sse2", g_va.fixes.fn_mat4_multiply, 10u,
                               (const void *)perf_mat4_mul_sse2, k_exp_mul, 6u))
            hooks_ok++;
        if (g_va.fixes.fn_mat4_transpose &&
            perf_patch_jmp_nop("perf.mat4_transpose_sse2", g_va.fixes.fn_mat4_transpose, 7u,
                               (const void *)perf_mat4_transpose_sse2, k_exp_trn, 6u))
            hooks_ok++;
        if (g_va.fixes.fn_shadow_append_caster &&
            perf_patch_jmp_nop("perf.shadow_append_sse2", g_va.fixes.fn_shadow_append_caster, 6u,
                               (const void *)perf_shadow_append_caster_sse2, k_exp_app, 6u))
            hooks_ok++;
        if (g_va.fixes.fn_shadow_project_bounds &&
            perf_patch_jmp_nop("perf.shadow_proj_sse2", g_va.fixes.fn_shadow_project_bounds, 8u,
                               (const void *)perf_proj_bounds_sse2, k_exp_prj, 6u))
            hooks_ok++;
    }

    /* 5) 6-site ID3DXConstantTable Direct SetVSCF/SetPSCF Bypass */
    {
        static const uint8_t k_exp_vs[6] = { 0x8B, 0x81, 0x34, 0x01, 0x00, 0x00 };
        static const uint8_t k_exp_ps[6] = { 0x8B, 0x81, 0x3C, 0x01, 0x00, 0x00 };
        if (g_va.fixes.fn_vs_set_float_array &&
            perf_patch_jmp_nop("perf.d3dx_vs_flt", g_va.fixes.fn_vs_set_float_array, 6u,
                               (const void *)perf_d3dx_vs_flt, k_exp_vs, 6u))
            hooks_ok++;
        if (g_va.fixes.fn_vs_set_vector_array &&
            perf_patch_jmp_nop("perf.d3dx_vs_vec", g_va.fixes.fn_vs_set_vector_array, 6u,
                               (const void *)perf_d3dx_vs_vec, k_exp_vs, 6u))
            hooks_ok++;
        if (g_va.fixes.fn_vs_set_matrix_array &&
            perf_patch_jmp_nop("perf.d3dx_vs_mat", g_va.fixes.fn_vs_set_matrix_array, 6u,
                               (const void *)perf_d3dx_vs_mat, k_exp_vs, 6u))
            hooks_ok++;
        if (g_va.fixes.fn_ps_set_float_array &&
            perf_patch_jmp_nop("perf.d3dx_ps_flt", g_va.fixes.fn_ps_set_float_array, 6u,
                               (const void *)perf_d3dx_ps_flt, k_exp_ps, 6u))
            hooks_ok++;
        if (g_va.fixes.fn_ps_set_vector_array &&
            perf_patch_jmp_nop("perf.d3dx_ps_vec", g_va.fixes.fn_ps_set_vector_array, 6u,
                               (const void *)perf_d3dx_ps_vec, k_exp_ps, 6u))
            hooks_ok++;
        if (g_va.fixes.fn_ps_set_matrix_array &&
            perf_patch_jmp_nop("perf.d3dx_ps_mat", g_va.fixes.fn_ps_set_matrix_array, 6u,
                               (const void *)perf_d3dx_ps_mat, k_exp_ps, 6u))
            hooks_ok++;
    }

    /* 6) Register frame_loop callbacks for battle-scoped D3D-MT & D3DX cache invalidation */
    if (frame_loop_is_installed()) {
        frame_loop_add_before_draw(perf_on_before_draw);
        frame_loop_add_after_draw(perf_on_after_draw);
        frame_loop_add_before_present(perf_on_before_present);
        frame_loop_add_after_present(perf_on_after_present);
        frame_loop_add_after_submode(perf_on_after_submode);
    }

    SM5_LOGI("perf", "Perf engine armed (%d hooks, aff=%d dynlock=%d vsync=%d d3dmt=%d sse2=%d d3dxfast=%d)",
             hooks_ok, g_perf_affinity_unlock, g_perf_dynlock_fix, g_perf_vsync_override,
             g_perf_d3d_mt_unlock, g_perf_sse2_math, g_perf_d3dx_fast);
    return 1;
}

void perf_engine_shutdown(int proc_term)
{
    if (!proc_term) {
        perf_d3d_mt_restore();
    } else {
        g_d3d_mt_active_dev = NULL;
    }
    perf_d3dx_cache_clear();
    if (g_stat_d3d_mt_frames || g_stat_shadow_box_tot || g_stat_b72_calls) {
        SM5_LOGI("perf", "Shutdown stats: d3d_mt_frames=%u shadow_box(tot=%u acc=%u rej=%u) b72(calls=%u skips=%u)",
                 g_stat_d3d_mt_frames, g_stat_shadow_box_tot,
                 g_stat_shadow_box_acc, g_stat_shadow_box_rej,
                 g_stat_b72_calls, g_stat_b72_skips);
    }
}
