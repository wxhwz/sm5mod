/* ============================================================================
 * terrain_tex.c - B90: 150k Far Terrain Clarity & Build-Once Slot Cache
 *
 * Zero hardcoded VAs, 4GB LAA safe (sm5_is_valid_ptr), integrates directly
 * with d3d_hub post-reset lifecycle (zero duplicate 0x62630B hook).
 *
 * IDA XMM liveness audit:
 *   0x4987B6 (land base), 0x4987FD (land mesh), 0x4AACC0 (dev capture),
 *   0x4AC1AC (stream update): 0 live XMM registers at all 4 sites -> 0 XMM save.
 * ============================================================================ */
#include "terrain_tex.h"
#include "d3d_hub.h"
#include "sm5_hook.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"

#include <math.h>
#include <string.h>

#define B90_MAX_SLOTS 512
#define B90_VS        (B90_MAX_SLOTS * 8) /* 4096 stream slots / view */
#define B90_VC        (B90_MAX_SLOTS * 4) /* 2048 count slots  / view */

#define B90_ST_UNBUILT 0
#define B90_ST_FULL    1
#define B90_ST_MUTED   2
#define B90_ST_SKIPPED 3

/* ---- Configurable Parameters ([Scene]) ---- */
static int   g_b90_enable   = 1;
static float g_b90_range    = 150000.0f;
static int   g_b90_cache    = 1;
static int   g_b90_slot_max = B90_MAX_SLOTS;

/* Read-only telemetry */
static int g_b90_stat_builds   = 0;
static int g_b90_stat_hits     = 0;
static int g_b90_stat_fastskip = 0;
static int g_b90_stat_stalefix = 0;

static int g_b90_active       = 0;
static int g_b90_radius_cells = 606;

static void b90_recalc_radius(void)
{
    int n_cells;
    if (!(g_b90_range >= 2000.0f) || g_b90_range > 1000000.0f)
        g_b90_range = 150000.0f;
    n_cells = (int)((g_b90_range + 125.0f) / 250.0f) + 6;
    if (n_cells < 8)    n_cells = 8;
    if (n_cells > 4096) n_cells = 4096;
    g_b90_radius_cells = n_cells;
}

static void on_terrtex_range_changed(const sm5_param_t *p)
{
    (void)p;
    b90_recalc_radius();
}

static const sm5_param_t k_terrain_tex_params[] = {
    {
        .section = "Scene", .key = "TerrainClarity", .env_alias = "SM5GFX_TERRTEX",
        .label = "Far Terrain Texture Clarity (B90)",
        .tooltip = "Eliminate near=1050 terrain blur ramp and enable 512/view build-once index cache",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_b90_enable, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Scene", .key = "TerrainClarityRange", .env_alias = "SM5GFX_TERRTEX_RANGE",
        .label = "Terrain Clarity Distance",
        .tooltip = "Full-detail terrain surface splat distance (2000..1000000, default 150000)",
        .type = SM5_PARAM_FLOAT, .apply = SM5_APPLY_STAGE_RELOAD, .flags = SM5_PF_NONE,
        .value_ptr = &g_b90_range, .def_val = 150000.0, .min_val = 2000.0, .max_val = 1000000.0, .step = 5000.0,
        .on_change = on_terrtex_range_changed
    },
    {
        .section = "Scene", .key = "TerrainBuildOnceCache", .env_alias = "SM5GFX_TERRTEX_CACHE",
        .label = "Terrain Build-Once Cache",
        .tooltip = "Build full chunk index streams once per battle in bank 0 (50% less VRAM, zero per-turn rebuild)",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_b90_cache, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Scene", .key = "TerrainMaxChunksPerView", .env_alias = "SM5GFX_TERRTEX_SLOTMAX",
        .label = "Terrain Chunk Slot Cap",
        .tooltip = "Max dedicated terrain chunk slots per view (25..512)",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_b90_slot_max, .def_val = B90_MAX_SLOTS, .min_val = 25, .max_val = B90_MAX_SLOTS, .step = 16
    },
    {
        .section = "Scene", .key = "StatTerrainBuilds",
        .label = "Terrain Chunk Builds", .tooltip = "Total terrain chunk index-stream builds",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_READONLY | SM5_PF_NO_SAVE,
        .value_ptr = &g_b90_stat_builds, .def_val = 0, .min_val = 0, .max_val = 2147483647, .step = 1
    },
    {
        .section = "Scene", .key = "StatTerrainCacheHits",
        .label = "Terrain Cache Hits", .tooltip = "Terrain chunk streaming cache hits",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_READONLY | SM5_PF_NO_SAVE,
        .value_ptr = &g_b90_stat_hits, .def_val = 0, .min_val = 0, .max_val = 2147483647, .step = 1
    }
};

void gfx_terrain_tex_register_params(void)
{
    sm5_param_register_list(k_terrain_tex_params, SM5_ARRAY_LEN(k_terrain_tex_params));
}

int gfx_terrain_tex_is_active(void)
{
    return g_b90_active;
}

/* ---- Relocated Slot Tables & Runtime State ---- */
static void    *g_b90_streams[2 * B90_VS];
static int32_t  g_b90_counts[2 * B90_VC];
static int32_t  g_b90_saved_counts[2 * B90_VC];
static uint8_t  g_b90_chunk_state[2][B90_MAX_SLOTS];
static void    *g_b90_stream_raw[2][B90_MAX_SLOTS][4];

static volatile int g_b90_reset_pending = 0;
static uintptr_t    g_b90_view_land[2]  = { 0u, 0u };
static int          g_b90_alloc[2]      = { 0, 0 };
static int          g_b90_bytes         = 0;
static int          g_b90_slots_patched = 0;
static int          g_b90_slots_failed  = 0;
static int          g_b90_slots_aborted = 0;

/* Runtime VAs bound dynamically in gfx_terrain_tex_install() (0 hardcoded VAs) */
static volatile uintptr_t g_b90_dev            __attribute__((used)) = 0u;
static uintptr_t          g_b90_va_land_ptr    __attribute__((used)) = 0u;
static uintptr_t          g_b90_va_cell_250    __attribute__((used)) = 0u;
static uintptr_t          g_b90_land_base_ret  __attribute__((used)) = 0u;
static uintptr_t          g_b90_land_mesh_ret  __attribute__((used)) = 0u;
static uintptr_t          g_b90_dev_ret        __attribute__((used)) = 0u;
static uintptr_t          g_b90_stream_cont    __attribute__((used)) = 0u;
static uintptr_t          g_b90_stream_done    __attribute__((used)) = 0u;
static uintptr_t          g_b90_fn_load_chunka __attribute__((used)) = 0u;

extern void gfx_b90_land_base_stub(void);
extern void gfx_b90_land_mesh_stub(void);
extern void gfx_b90_dev_stub(void);
extern void gfx_b90_stream_stub(void);
extern void __cdecl gfx_b90_call_load_chunk_a(
    int n_lod_level, void *p_chunk,
    int n_col_base, int n_row_base,
    int n_row_min, int n_col_min,
    int n_row_max, int n_col_max);

void __cdecl __attribute__((used, noinline, force_align_arg_pointer))
gfx_b90_on_land_load_c(uintptr_t land, int is_mesh);

int __cdecl __attribute__((used, noinline, force_align_arg_pointer))
gfx_b90_stream_update_c(uintptr_t land, const float *p_cam_pos,
                        uint32_t dist_scale_bits, int b_force_update);

__asm__(
".text\n"

/* 0x4987B6 (5B): base landscape load (`mov [RVG_LandscapePtr], eax`) */
".globl _gfx_b90_land_base_stub\n"
"_gfx_b90_land_base_stub:\n"
"    pushfd\n"
"    pushad\n"
"    push 0\n"
"    push eax\n"
"    call _gfx_b90_on_land_load_c\n"
"    add  esp, 8\n"
"    popad\n"
"    popfd\n"
"    push edx\n"
"    mov  edx, dword ptr [_g_b90_va_land_ptr]\n"
"    mov  dword ptr [edx], eax\n"
"    pop  edx\n"
"    jmp  dword ptr [_g_b90_land_base_ret]\n"

/* 0x4987FD (7B): 2P mesh landscape load (`mov [ebx+esi*4+28254h], eax`) */
".globl _gfx_b90_land_mesh_stub\n"
"_gfx_b90_land_mesh_stub:\n"
"    pushfd\n"
"    pushad\n"
"    push 1\n"
"    push eax\n"
"    call _gfx_b90_on_land_load_c\n"
"    add  esp, 8\n"
"    popad\n"
"    popfd\n"
"    mov  dword ptr [ebx+esi*4+0x28254], eax\n"
"    jmp  dword ptr [_g_b90_land_mesh_ret]\n"

/* 0x4AACC0 (6B): capture GSG_KsgDX9Device* from GG_KsgModelPartSet_Build_R8 */
".globl _gfx_b90_dev_stub\n"
"_gfx_b90_dev_stub:\n"
"    mov  eax, dword ptr [esp+8]\n"
"    mov  dword ptr [_g_b90_dev], eax\n"
"    xorps xmm0, xmm0\n"
"    sub  esp, 0x0C\n"
"    jmp  dword ptr [_g_b90_dev_ret]\n"

/* 0x4AC1AC (12B): flag5==0 && flag6==0 entry of UpdateCellChunkStreaming_R7 */
".globl _gfx_b90_stream_stub\n"
"_gfx_b90_stream_stub:\n"
"    pushfd\n"
"    pushad\n"
"    movzx eax, byte ptr [ebp+0x10]\n"
"    push eax\n"
"    push dword ptr [ebp+0x0C]\n"
"    push dword ptr [ebp+0x08]\n"
"    push esi\n"
"    call _gfx_b90_stream_update_c\n"
"    add  esp, 16\n"
"    test eax, eax\n"
"    jz   1f\n"
"    popad\n"
"    popfd\n"
"    jmp  dword ptr [_g_b90_stream_done]\n"
"1:\n"
"    popad\n"
"    popfd\n"
"    movss xmm6, dword ptr [edx]\n"
"    push eax\n"
"    mov  eax, dword ptr [_g_b90_va_cell_250]\n"
"    movsd xmm7, qword ptr [eax]\n"
"    pop  eax\n"
"    jmp  dword ptr [_g_b90_stream_cont]\n"

/* cdecl -> RG_PrimSet_LoadChunkA_R9 (__userpurge: eax=n_lod_level, 7 stack args, ret 1Ch) */
".globl _gfx_b90_call_load_chunk_a\n"
"_gfx_b90_call_load_chunk_a:\n"
"    push dword ptr [esp+32]\n"
"    push dword ptr [esp+32]\n"
"    push dword ptr [esp+32]\n"
"    push dword ptr [esp+32]\n"
"    push dword ptr [esp+32]\n"
"    push dword ptr [esp+32]\n"
"    push dword ptr [esp+32]\n"
"    mov  eax, dword ptr [esp+32]\n"
"    call dword ptr [_g_b90_fn_load_chunka]\n"
"    ret\n"
);

/* ---- Lazy 19 Slot-Table Relocation Patches ---- */
static const struct {
    uint8_t exp[8];
    uint8_t n;
} k_b90_slot_tbl[6] = {
    { { 0x8B,0x8C,0x91,0xFC,0x00,0x00,0x00 }, 7 },
    { { 0x83,0xBC,0x91,0xFC,0x00,0x00,0x00,0x00 }, 8 },
    { { 0x8B,0x84,0x81,0xFC,0x00,0x00,0x00 }, 7 },
    { { 0x89,0xB4,0x8A,0x28,0x04,0x00,0x00 }, 7 },
    { { 0x83,0xBC,0x81,0x28,0x04,0x00,0x00,0x02 }, 8 },
    { { 0x8B,0x9C,0x90,0x28,0x04,0x00,0x00 }, 7 },
};

static const uint8_t k_b90_cmp_exp[3]  = { 0x83, 0xF8, 0x18 };
static const uint8_t k_b90_cmp_repl[3] = { 0x85, 0xC0, 0x90 };

static const struct {
    uint8_t exp[6];
    uint8_t mask[6];
    uint8_t repl_op0;
    uint8_t repl_op1;
    uint8_t n;
} k_b90_br[7] = {
    { { 0x7C,0x03 }, { 0xFF,0xFF }, 0xEB, 0x03, 2 },
    { { 0x77,0x19 }, { 0xFF,0xFF }, 0x78, 0x19, 2 },
    { { 0x77,0x0D }, { 0xFF,0xFF }, 0x78, 0x0D, 2 },
    { { 0x0F,0x87,0,0,0,0 }, { 0xFF,0xFF,0,0,0,0 }, 0x0F, 0x88, 6 },
    { { 0x0F,0x87,0,0,0,0 }, { 0xFF,0xFF,0,0,0,0 }, 0x0F, 0x88, 6 },
    { { 0x77,0x10 }, { 0xFF,0xFF }, 0x78, 0x10, 2 },
    { { 0x77,0x1A }, { 0xFF,0xFF }, 0x78, 0x1A, 2 },
};

static uint8_t g_b90_br_orig[7][6];
static uint8_t g_b90_tbl_ok[6];
static uint8_t g_b90_cmp_ok[6];
static uint8_t g_b90_br_ok[7];

static void b90_make_tbl_repl(int idx, uint8_t *out)
{
    uint32_t bs = (uint32_t)(uintptr_t)&g_b90_streams[0];
    uint32_t bc = (uint32_t)(uintptr_t)&g_b90_counts[0];
    switch (idx) {
    case 0: out[0] = 0x8B; out[1] = 0x0C; out[2] = 0x95; memcpy(out + 3, &bs, 4u); break;
    case 1: out[0] = 0x83; out[1] = 0x3C; out[2] = 0x95; memcpy(out + 3, &bs, 4u); out[7] = 0; break;
    case 2: out[0] = 0x8B; out[1] = 0x04; out[2] = 0x85; memcpy(out + 3, &bs, 4u); break;
    case 3: out[0] = 0x89; out[1] = 0x34; out[2] = 0x8D; memcpy(out + 3, &bc, 4u); break;
    case 4: out[0] = 0x83; out[1] = 0x3C; out[2] = 0x85; memcpy(out + 3, &bc, 4u); out[7] = 2; break;
    case 5: out[0] = 0x8B; out[1] = 0x1C; out[2] = 0x95; memcpy(out + 3, &bc, 4u); break;
    }
}

static void b90_slots_restore_all(void)
{
    int i;
    for (i = 6; i >= 0; i--) {
        if (g_b90_br_ok[i] && g_va.gfx.va_b90_slot_br[i]) {
            sm5_hook_write_bytes(g_va.gfx.va_b90_slot_br[i], g_b90_br_orig[i], k_b90_br[i].n,
                                 "gfx.b90_rb_br", SM5_HOOK_ALLOW_OVERLAP);
            g_b90_br_ok[i] = 0;
        }
    }
    for (i = 5; i >= 0; i--) {
        if (g_b90_cmp_ok[i] && g_va.gfx.va_b90_slot_cmp[i]) {
            sm5_hook_write_bytes(g_va.gfx.va_b90_slot_cmp[i], k_b90_cmp_exp, 3u,
                                 "gfx.b90_rb_cmp", SM5_HOOK_ALLOW_OVERLAP);
            g_b90_cmp_ok[i] = 0;
        }
    }
    for (i = 5; i >= 0; i--) {
        if (g_b90_tbl_ok[i] && g_va.gfx.va_b90_slot_tbl[i]) {
            sm5_hook_write_bytes(g_va.gfx.va_b90_slot_tbl[i], k_b90_slot_tbl[i].exp, k_b90_slot_tbl[i].n,
                                 "gfx.b90_rb_tbl", SM5_HOOK_ALLOW_OVERLAP);
            g_b90_tbl_ok[i] = 0;
        }
    }
    g_b90_slots_patched = 0;
}

static int b90_slots_patch_all(void)
{
    uint8_t pat[8];
    int i;

    for (i = 0; i < 6; i++) {
        if (!g_va.gfx.va_b90_slot_tbl[i] ||
            !sm5_hook_verify_masked(g_va.gfx.va_b90_slot_tbl[i], k_b90_slot_tbl[i].exp, NULL, k_b90_slot_tbl[i].n))
            return 0;
    }
    for (i = 0; i < 6; i++) {
        if (!g_va.gfx.va_b90_slot_cmp[i] ||
            !sm5_hook_verify_masked(g_va.gfx.va_b90_slot_cmp[i], k_b90_cmp_exp, NULL, 3u))
            return 0;
    }
    for (i = 0; i < 7; i++) {
        if (!g_va.gfx.va_b90_slot_br[i] ||
            !sm5_hook_verify_masked(g_va.gfx.va_b90_slot_br[i], k_b90_br[i].exp, k_b90_br[i].mask, k_b90_br[i].n))
            return 0;
    }

    for (i = 0; i < 6; i++) {
        b90_make_tbl_repl(i, pat);
        if (!sm5_hook_write_bytes(g_va.gfx.va_b90_slot_tbl[i], pat, k_b90_slot_tbl[i].n,
                                  "gfx.b90_slot_tbl", SM5_HOOK_FLAG_NONE)) {
            b90_slots_restore_all();
            return 0;
        }
        g_b90_tbl_ok[i] = 1;
    }
    for (i = 0; i < 6; i++) {
        if (!sm5_hook_write_bytes(g_va.gfx.va_b90_slot_cmp[i], k_b90_cmp_repl, 3u,
                                  "gfx.b90_slot_cmp", SM5_HOOK_FLAG_NONE)) {
            b90_slots_restore_all();
            return 0;
        }
        g_b90_cmp_ok[i] = 1;
    }
    for (i = 0; i < 7; i++) {
        memcpy(g_b90_br_orig[i], (const void *)g_va.gfx.va_b90_slot_br[i], k_b90_br[i].n);
        memcpy(pat, g_b90_br_orig[i], k_b90_br[i].n);
        pat[0] = k_b90_br[i].repl_op0;
        pat[1] = k_b90_br[i].repl_op1;
        if (!sm5_hook_write_bytes(g_va.gfx.va_b90_slot_br[i], pat, k_b90_br[i].n,
                                  "gfx.b90_slot_br", SM5_HOOK_FLAG_NONE)) {
            b90_slots_restore_all();
            return 0;
        }
        g_b90_br_ok[i] = 1;
    }

    g_b90_slots_patched = 1;
    SM5_LOGI("terrain", "B90 lazy slot tables patched (19/19, up to %d/view)", g_b90_slot_max);
    return 1;
}

/* ---- Index Stream Allocation & Reset Cache ---- */
typedef void *(__fastcall *b90_create_is_t)(
    void *dev, void *edx_unused, void *src, uint32_t bytes, int kind, int dyn);

static int b90_ensure_streams(int view, int nslots)
{
    b90_create_is_t create_is = (b90_create_is_t)g_va.gfx.fn_create_idx_stream;
    int base = view * B90_VS;
    int old  = g_b90_alloc[view];
    int s, g, b, banks;

    if (old >= nslots)
        return 1;
    if (!sm5_is_user_ptr(g_b90_dev) || !create_is)
        return 0;

    banks = g_b90_cache ? 1 : 2;
    for (s = old; s < nslots; ++s) {
        for (g = 0; g < 4; ++g) {
            for (b = 0; b < banks; ++b) {
                int idx = base + 8 * s + 2 * g + b;
                void *st;
                if (g_b90_streams[idx])
                    continue;
                st = create_is((void *)g_b90_dev, NULL, NULL, (uint32_t)g_b90_bytes, 1, 1);
                if (!st) {
                    g_b90_alloc[view] = s;
                    SM5_LOGW("terrain", "B90 CreateIndexStream failed view%d slot=%d/%d", view, s, nslots);
                    return 0;
                }
                g_b90_streams[idx] = st;
            }
        }
    }
    g_b90_alloc[view] = nslots;
    SM5_LOGI("terrain", "B90 streams view%d: %d -> %d slots (%d bank(s), %u B/stream)",
             view, old, nslots, banks, (unsigned)g_b90_bytes);
    return 1;
}

static void b90_capture_raw(int view, int idx)
{
    int slot = view * B90_MAX_SLOTS + idx;
    int g;
    for (g = 0; g < 4; ++g) {
        void *st = g_b90_streams[8 * slot + 2 * g];
        g_b90_stream_raw[view][idx][g] =
            sm5_is_valid_ptr(st) ? *(void * const *)((const uint8_t *)st + 0x0Cu) : NULL;
    }
}

static int b90_raw_changed(int view, int idx)
{
    int slot = view * B90_MAX_SLOTS + idx;
    int g;
    for (g = 0; g < 4; ++g) {
        void *st = g_b90_streams[8 * slot + 2 * g];
        void *raw = sm5_is_valid_ptr(st) ? *(void * const *)((const uint8_t *)st + 0x0Cu) : NULL;
        if (raw != g_b90_stream_raw[view][idx][g])
            return 1;
    }
    return 0;
}

static void b90_reset_view_cache(int view)
{
    int base_c = view * B90_VC;
    memset(g_b90_chunk_state[view], 0, sizeof(g_b90_chunk_state[view]));
    memset(g_b90_stream_raw[view], 0, sizeof(g_b90_stream_raw[view]));
    memset(&g_b90_counts[base_c], 0, (size_t)B90_VC * sizeof(int32_t));
    memset(&g_b90_saved_counts[base_c], 0, (size_t)B90_VC * sizeof(int32_t));
}

/* ---- Pass 1 (Base/Shadow) lod_max Index Buffer Sync ----
 * Offline-baked Pass 1 lod_max index buffers decimate map-border edges to even
 * vertices (step-2 wide triangles like (32,2k)-(32,2k+2)-(31,2k+1)) and split the
 * adjacent cell along the opposite diagonal. When B90 extends n_detail_radius
 * across the map, Pass 1 writes w_base=0 (black+fog) and depth for those wide
 * triangles, while Pass 2 (RG_PrimSet_EmitCellStrip_R10) emits a uniform step-1
 * grid using all 33x33 vertices. The mismatched triangles fail the depth test
 * in Pass 2 and remain solid black sawtooth wedges along map edges.
 *
 * Rebuilding each chunk's static (D3DPOOL_MANAGED) Pass 1 lod_max strip with
 * bit-exact RG_PrimSet_EmitCellStrip_R10 topology makes Pass 1, Pass 2, and
 * Pass 3 (LNDB shadow) share identical vertex indices and rasterized Z. */
#define B90_P1_TMP_CAP 24576

typedef int32_t (__stdcall *b90_ib_lock_t)(
    void *ib, uint32_t offset, uint32_t size, void **pp_data, uint32_t flags);
typedef int32_t (__stdcall *b90_ib_unlock_t)(void *ib);
typedef void (__attribute__((thiscall)) *b90_is_release_t)(void *self);

static uint16_t  g_b90_p1_tmp[B90_P1_TMP_CAP];
static uintptr_t g_b90_p1_synced_land[2];

static int b90_build_pass1_strip(uint16_t *out, int cap,
                                 const uint16_t *cell_tag, int lim_x, int lim_z,
                                 int nsub, int col_base, int row_base,
                                 int col_max, int row_max)
{
    int count = 0;
    int row, col;

    if (lim_x <= 0 || lim_z <= 0)
        return -1;

    for (row = row_base; row < row_max; ++row) {
        int flag = 1;
        int r_clamp = (row <= 0) ? 0 : ((row < lim_z - 1) ? row : (lim_z - 1));
        const uint16_t *tag_row = cell_tag + (size_t)r_clamp * (size_t)lim_x;

        for (col = col_base; col < col_max; ++col) {
            int c_clamp = (col <= 0) ? 0 : ((col < lim_x - 1) ? col : (lim_x - 1));
            uint16_t tag = tag_row[c_clamp];
            uint16_t v14;

            if ((tag & 0x4000u) == 0u) {
                flag = 1;
                continue;
            }
            v14 = (uint16_t)((row - row_base) * nsub + (col - col_base));

            if ((tag & 0x3000u) == 0x2000u) {
                int prev_variant = count;
                if (count + 7 > cap)
                    return -1;
                if (prev_variant > 0) {
                    out[count] = out[count - 1];
                    count++;
                    out[count++] = (uint16_t)(v14 + nsub);
                    if (prev_variant & 1)
                        out[count++] = (uint16_t)(v14 + nsub);
                }
                out[count++] = (uint16_t)(v14 + nsub);
                out[count++] = (uint16_t)(v14 + nsub + 1);
                out[count++] = v14;
                out[count++] = (uint16_t)(v14 + 1);
                flag = 1;
            } else {
                if (flag == 1) {
                    int prev_variant = count;
                    if (count + 7 > cap)
                        return -1;
                    if (prev_variant > 0) {
                        out[count] = out[count - 1];
                        count++;
                        out[count++] = v14;
                        if (prev_variant & 1)
                            out[count++] = v14;
                    }
                    out[count++] = v14;
                    out[count++] = (uint16_t)(v14 + nsub);
                    flag = 0;
                }
                if (count + 2 > cap)
                    return -1;
                out[count++] = (uint16_t)(v14 + 1);
                out[count++] = (uint16_t)(v14 + nsub + 1);
            }
        }
    }
    return count;
}

static int b90_sync_pass1_lod_max(uint8_t *p, int view)
{
    int cols, rows, nsub, nlev, lod_max, lim_x, lim_z;
    int r, c, n_inplace = 0, n_realloc = 0, n_skipped = 0;
    const uint16_t *cell_tag;
    uintptr_t *p_chunks;
    b90_create_is_t create_is = (b90_create_is_t)g_va.gfx.fn_create_idx_stream;

    if (!sm5_is_valid_ptr(p) || p[5] || p[6])
        return 0;

    cols     = *(const int32_t *)(p + 0x80u);
    rows     = *(const int32_t *)(p + 0x84u);
    nsub     = *(const int32_t *)(p + 0x74u);
    nlev     = *(const int32_t *)(p + 0x78u);
    lim_x    = *(const int32_t *)(p + 0x18u);
    lim_z    = *(const int32_t *)(p + 0x1Cu);
    cell_tag = *(const uint16_t * const *)(p + 0x2Cu);
    p_chunks = *(uintptr_t * const *)(p + 0x88u);

    if (cols <= 0 || rows <= 0 || cols > B90_MAX_SLOTS || rows > B90_MAX_SLOTS ||
        cols * rows > B90_MAX_SLOTS || nsub < 2 || nsub > 65 ||
        nlev < 2 || nlev > 8 || lim_x <= 0 || lim_z <= 0 ||
        !sm5_is_valid_ptr(cell_tag) || !sm5_is_valid_ptr(p_chunks))
        return 0;

    lod_max = nlev - 1;

    for (r = 0; r < rows; ++r) {
        int row_base = r * (nsub - 1);
        int row_max  = row_base + (nsub - 1);
        if (row_max > lim_z)
            row_max = lim_z;

        for (c = 0; c < cols; ++c) {
            int col_base = c * (nsub - 1);
            int col_max  = col_base + (nsub - 1);
            uint8_t *ch = (uint8_t *)p_chunks[c + r * cols];
            uintptr_t *p_strip_slot;
            int32_t *p_strip_cnt, *p_list_cnt;
            uint8_t *p_stream;
            int new_cnt;

            if (col_max > lim_x)
                col_max = lim_x;
            if (!sm5_is_valid_ptr(ch) || ch[1] != 0)
                continue;
            if (*(const int32_t *)(ch + 0x04u) != nsub)
                continue;

            p_strip_slot = (uintptr_t *)(ch + 0xB0u + 8u * (unsigned)lod_max);
            p_strip_cnt  = (int32_t *)(ch + 0xF0u + 8u * (unsigned)lod_max);
            p_list_cnt   = (int32_t *)(ch + 0xF4u + 8u * (unsigned)lod_max);

            if (*p_strip_cnt <= 2 && *p_list_cnt <= 2)
                continue;

            new_cnt = b90_build_pass1_strip(g_b90_p1_tmp, B90_P1_TMP_CAP,
                                            cell_tag, lim_x, lim_z,
                                            nsub, col_base, row_base,
                                            col_max, row_max);
            if (new_cnt < 0 || new_cnt > B90_P1_TMP_CAP) {
                n_skipped++;
                continue;
            }
            if (new_cnt <= 2) {
                *p_strip_cnt = 0;
                *p_list_cnt  = 0;
                n_inplace++;
                continue;
            }

            p_stream = (uint8_t *)(*p_strip_slot);
            if (sm5_is_valid_ptr(p_stream) &&
                *(const uint16_t *)(p_stream + 0x16u) == 1u &&
                *(const uint8_t *)(p_stream + 0x14u) == 0u &&
                *(const uint8_t *)(p_stream + 0x15u) == 2u &&
                (uint32_t)new_cnt <= *(const uint32_t *)(p_stream + 0x18u)) {
                void *d3dib = *(void * const *)(p_stream + 0x0Cu);
                if (sm5_is_valid_ptr(d3dib)) {
                    void * const *vtbl = *(void * const * const *)d3dib;
                    if (sm5_is_valid_ptr(vtbl)) {
                        b90_ib_lock_t fn_lock = (b90_ib_lock_t)vtbl[11];
                        b90_ib_unlock_t fn_unlock = (b90_ib_unlock_t)vtbl[12];
                        if (fn_lock && fn_unlock) {
                            void *dst = NULL;
                            if (fn_lock(d3dib, 0u, (uint32_t)new_cnt * 2u, &dst, 0u) == 0) {
                                int copied = 0;
                                if (sm5_is_valid_ptr(dst)) {
                                    memcpy(dst, g_b90_p1_tmp, (size_t)new_cnt * 2u);
                                    copied = 1;
                                }
                                if (fn_unlock(d3dib) == 0 && copied) {
                                    *p_strip_cnt = new_cnt;
                                    *p_list_cnt  = 0;
                                    n_inplace++;
                                    continue;
                                }
                            }
                        }
                    }
                }
            }

            if (sm5_is_user_ptr(g_b90_dev) && create_is) {
                void *new_st = create_is((void *)g_b90_dev, NULL, g_b90_p1_tmp,
                                         (uint32_t)new_cnt * 2u, 1, 0);
                if (sm5_is_valid_ptr(new_st)) {
                    *p_strip_slot = (uintptr_t)new_st;
                    *p_strip_cnt  = new_cnt;
                    *p_list_cnt   = 0;
                    if (sm5_is_valid_ptr(p_stream)) {
                        int32_t *rc = (int32_t *)(p_stream + 0x04u);
                        if (--(*rc) == 0) {
                            void * const *vtbl = *(void * const * const *)p_stream;
                            if (sm5_is_valid_ptr(vtbl)) {
                                b90_is_release_t fn_rel = (b90_is_release_t)vtbl[1];
                                if (fn_rel)
                                    fn_rel(p_stream);
                            }
                        }
                    }
                    n_realloc++;
                    continue;
                }
            }
            n_skipped++;
        }
    }

    SM5_LOGI("terrain", "B90 Pass1 lod%d sync view%d: inplace=%d realloc=%d skipped=%d",
             lod_max, view, n_inplace, n_realloc, n_skipped);
    return 1;
}

static void b90_on_post_reset(void *ksg_dev)
{
    (void)ksg_dev;
    if (!g_b90_reset_pending) {
        g_b90_reset_pending = 1;
        SM5_LOGI("terrain", "B90 post-reset: caches marked stale for lazy rebuild");
    }
}

void __cdecl __attribute__((used, noinline, force_align_arg_pointer))
gfx_b90_on_land_load_c(uintptr_t land, int is_mesh)
{
    uint8_t *p = (uint8_t *)land;
    if (!sm5_is_valid_ptr(p))
        return;

    if (!is_mesh) {
        if (p[5] || p[6])
            return;
        *(int32_t *)(p + 0x20u) = g_b90_radius_cells;
        g_b90_view_land[0] = 0u;
        g_b90_p1_synced_land[0] = 0u;
        b90_reset_view_cache(0);
        SM5_LOGI("terrain", "B90 base landscape=%p detail_n=%d (near=%.0f far=%.0f grid=%dx%d)",
                 (void *)p, g_b90_radius_cells,
                 (double)((g_b90_radius_cells > 6) ? (g_b90_radius_cells - 6) : 0) * 250.0,
                 (double)((g_b90_radius_cells > 1) ? (g_b90_radius_cells - 1) : 0) * 250.0,
                 *(int32_t *)(p + 0x80u), *(int32_t *)(p + 0x84u));
    } else {
        uint8_t *base = g_va.gfx.dat_landscape_ptr
                      ? *(uint8_t * const *)g_va.gfx.dat_landscape_ptr : NULL;
        if (!sm5_is_valid_ptr(base))
            return;
        *(int32_t *)(p + 0x20u) = *(const int32_t *)(base + 0x20u);
        g_b90_view_land[1] = 0u;
        g_b90_p1_synced_land[1] = 0u;
        b90_reset_view_cache(1);

        if (!p[5] && !p[6]) {
            int cols = *(const int32_t *)(p + 0x80u);
            int rows = *(const int32_t *)(p + 0x84u);
            uintptr_t *chunks = *(uintptr_t * const *)(p + 0x88u);
            int n = cols * rows, i;
            if (sm5_is_valid_ptr(chunks) && n > 0 && n <= B90_MAX_SLOTS) {
                for (i = 0; i < n; ++i) {
                    uint8_t *ch = (uint8_t *)chunks[i];
                    if (sm5_is_valid_ptr(ch))
                        *(int32_t *)(ch + 0x94u) = -1;
                }
            }
        }
    }
}

static int b90_view_of(uintptr_t land)
{
    uintptr_t scene = g_va.gfx.dat_scene_ptr
                    ? *(const volatile uintptr_t *)g_va.gfx.dat_scene_ptr : 0u;
    if (!sm5_is_user_ptr(scene))
        return 0;
    if (land == *(const volatile uintptr_t *)(scene + SM5_OFF_SCENE_LAND_MESH))
        return 1;
    return 0;
}

static float b90_chunk_dist(const uint8_t *ch, float cx, float cz, float scale)
{
    float minx = *(const float *)(ch + 0x1Cu);
    float minz = *(const float *)(ch + 0x24u);
    float maxx = *(const float *)(ch + 0x2Cu);
    float maxz = *(const float *)(ch + 0x34u);
    float dx0, dx1, dz0, dz1, d0, d1, d2, d3, best;

    if (cx > minx && cx < maxx && cz > minz && cz < maxz)
        return 0.0f;

    dx0 = cx - minx; dx1 = cx - maxx;
    dz0 = cz - minz; dz1 = cz - maxz;
    d0 = dx0 * dx0 + dz0 * dz0;
    d1 = dx1 * dx1 + dz0 * dz0;
    d2 = dx0 * dx0 + dz1 * dz1;
    d3 = dx1 * dx1 + dz1 * dz1;
    best = d0;
    if (d1 < best) best = d1;
    if (d2 < best) best = d2;
    if (d3 < best) best = d3;
    return sqrtf(best) * scale;
}

int __cdecl __attribute__((used, noinline, force_align_arg_pointer))
gfx_b90_stream_update_c(uintptr_t land, const float *p_cam_pos,
                        uint32_t dist_scale_bits, int b_force_update)
{
    uint8_t *p = (uint8_t *)land;
    uintptr_t *p_chunks;
    union { uint32_t u; float f; } sc;
    int view, cols, rows, nsub, nlev, n, bytes, view_base;
    int cam_cell_x, cam_cell_z, need_cam, need_stale, idx, r, c;
    int lim_x, lim_z, detail_n;
    float cx, cz, f_dist_scale, f_detail_far, f_build_cutoff;

    if (!sm5_is_valid_ptr(p) || !sm5_is_valid_ptr(p_cam_pos) ||
        g_b90_slots_aborted || g_b90_slots_failed)
        return 0;

    cols     = *(const int32_t *)(p + 0x80u);
    rows     = *(const int32_t *)(p + 0x84u);
    nsub     = *(const int32_t *)(p + 0x74u);
    nlev     = *(const int32_t *)(p + 0x78u);
    p_chunks = *(uintptr_t * const *)(p + 0x88u);
    if (!sm5_is_valid_ptr(p_chunks) || cols <= 0 || rows <= 0 || nsub < 2 || nlev < 2)
        return 0;

    n = cols * rows;
    if (n <= 0 || n > g_b90_slot_max) {
        SM5_LOGW("terrain", "B90 abort: %d chunks/view > %d, reverting to stock", n, g_b90_slot_max);
        if (g_b90_slots_patched)
            b90_slots_restore_all();
        g_b90_slots_aborted = 1;
        return 0;
    }

    bytes = 48 * (nsub >> 1) * (nsub >> 1);
    if (bytes <= 0)
        return 0;
    if (g_b90_bytes == 0)
        g_b90_bytes = bytes;
    if (bytes > g_b90_bytes) {
        SM5_LOGW("terrain", "B90 abort: stream bytes %d > %d, reverting to stock", bytes, g_b90_bytes);
        if (g_b90_slots_patched)
            b90_slots_restore_all();
        g_b90_slots_aborted = 1;
        return 0;
    }

    view = b90_view_of(land);
    view_base = view * B90_MAX_SLOTS;

    if (g_b90_reset_pending) {
        g_b90_reset_pending = 0;
        b90_reset_view_cache(0);
        b90_reset_view_cache(1);
    }

    if (g_b90_view_land[view] != land) {
        g_b90_view_land[view] = land;
        b90_reset_view_cache(view);
        if (*(int32_t *)(p + 0x20u) != g_b90_radius_cells)
            *(int32_t *)(p + 0x20u) = g_b90_radius_cells;
    }

    if (!b90_ensure_streams(view, n))
        return 0;
    if (g_b90_p1_synced_land[view] != land) {
        if (b90_sync_pass1_lod_max(p, view))
            g_b90_p1_synced_land[view] = land;
    }
    if (!g_b90_slots_patched) {
        if (!b90_slots_patch_all()) {
            g_b90_slots_failed = 1;
            return 0;
        }
    }

    /* Fallback detection for any reset path that recreated raw index buffers */
    if (g_b90_cache) {
        for (idx = 0; idx < n; ++idx) {
            uint8_t st = g_b90_chunk_state[view][idx];
            uint8_t *ch;
            if (st != B90_ST_FULL && st != B90_ST_MUTED)
                continue;
            ch = (uint8_t *)p_chunks[idx];
            if (!sm5_is_valid_ptr(ch) || !ch[2])
                continue;
            if (b90_raw_changed(view, idx)) {
                b90_reset_view_cache(view);
                break;
            }
        }
    }

    cx = p_cam_pos[0];
    cz = p_cam_pos[2];
    sc.u = dist_scale_bits;
    f_dist_scale = sc.f;

    cam_cell_x = (int)floorf(cx / 250.0f);
    cam_cell_z = (int)floorf(cz / 250.0f);
    need_cam = (cam_cell_x != *(const int32_t *)(p + 0x24u)) ||
               (cam_cell_z != *(const int32_t *)(p + 0x28u)) ||
               (b_force_update != 0);

    need_stale = 0;
    if (!need_cam) {
        for (idx = 0; idx < n; ++idx) {
            uint8_t *ch = (uint8_t *)p_chunks[idx];
            if (!sm5_is_valid_ptr(ch) || !ch[2])
                continue;
            if ((g_b90_cache && g_b90_chunk_state[view][idx] == B90_ST_UNBUILT) ||
                *(const int32_t *)(ch + 0x0Cu) != (nlev - 1) ||
                *(const int32_t *)(ch + 0x94u) != (view_base + idx)) {
                need_stale = 1;
                break;
            }
        }
        if (!need_stale) {
            g_b90_stat_fastskip++;
            return 1;
        }
        g_b90_stat_stalefix++;
    }

    detail_n = *(const int32_t *)(p + 0x20u);
    f_detail_far = (float)((detail_n > 1) ? (detail_n - 1) : 0) * 250.0f;
    f_build_cutoff = f_detail_far + 2000.0f;

    lim_x = *(const int32_t *)(p + 0x18u);
    lim_z = *(const int32_t *)(p + 0x1Cu);

    if (g_b90_cache)
        *(int32_t *)(p + 0x420u) = 0;
    else
        *(int32_t *)(p + 0x420u) = (*(int32_t *)(p + 0x420u) == 0) ? 1 : 0;

    for (r = 0; r < rows; ++r) {
        int row_base = r * (nsub - 1);
        int row_max  = row_base + (nsub - 1);
        if (lim_z > 0 && row_max > lim_z)
            row_max = lim_z;

        for (c = 0; c < cols; ++c) {
            int col_base, col_max, slot, want_full, g;
            uint8_t *ch;
            float dist;

            idx = c + r * cols;
            ch = (uint8_t *)p_chunks[idx];
            if (!sm5_is_valid_ptr(ch) || !ch[2])
                continue;

            dist = b90_chunk_dist(ch, cx, cz, f_dist_scale);
            *(float *)(ch + 0x10u) = dist;

            slot = view_base + idx;
            want_full = (dist <= f_build_cutoff);

            if (g_b90_cache) {
                uint8_t st = g_b90_chunk_state[view][idx];
                if (want_full) {
                    if (st == B90_ST_FULL) {
                        *(int32_t *)(ch + 0x0Cu) = nlev - 1;
                        *(int32_t *)(ch + 0x94u) = slot;
                        g_b90_stat_hits++;
                    } else if (st == B90_ST_MUTED) {
                        for (g = 0; g < 4; ++g)
                            g_b90_counts[4 * slot + g] = g_b90_saved_counts[4 * slot + g];
                        *(int32_t *)(ch + 0x0Cu) = nlev - 1;
                        *(int32_t *)(ch + 0x94u) = slot;
                        g_b90_chunk_state[view][idx] = B90_ST_FULL;
                    } else {
                        col_base = c * (nsub - 1);
                        col_max  = col_base + (nsub - 1);
                        if (lim_x > 0 && col_max > lim_x)
                            col_max = lim_x;
                        *(int32_t *)(p + 0x41Cu) = slot - 1;
                        gfx_b90_call_load_chunk_a(nlev - 1, ch,
                                                  col_base, row_base,
                                                  row_base, col_base,
                                                  row_max,  col_max);
                        for (g = 0; g < 4; ++g)
                            g_b90_saved_counts[4 * slot + g] = g_b90_counts[4 * slot + g];
                        b90_capture_raw(view, idx);
                        g_b90_chunk_state[view][idx] = B90_ST_FULL;
                        g_b90_stat_builds++;
                    }
                } else {
                    if (st == B90_ST_FULL) {
                        for (g = 0; g < 4; ++g) {
                            g_b90_saved_counts[4 * slot + g] = g_b90_counts[4 * slot + g];
                            g_b90_counts[4 * slot + g] = 0;
                        }
                        g_b90_chunk_state[view][idx] = B90_ST_MUTED;
                    } else {
                        for (g = 0; g < 4; ++g)
                            g_b90_counts[4 * slot + g] = 0;
                        if (st == B90_ST_UNBUILT)
                            g_b90_chunk_state[view][idx] = B90_ST_SKIPPED;
                    }
                    *(int32_t *)(ch + 0x0Cu) = nlev - 1;
                    *(int32_t *)(ch + 0x94u) = slot;
                }
            } else {
                if (want_full) {
                    col_base = c * (nsub - 1);
                    col_max  = col_base + (nsub - 1);
                    if (lim_x > 0 && col_max > lim_x)
                        col_max = lim_x;
                    *(int32_t *)(p + 0x41Cu) = slot - 1;
                    gfx_b90_call_load_chunk_a(nlev - 1, ch,
                                              col_base, row_base,
                                              row_base, col_base,
                                              row_max,  col_max);
                    g_b90_stat_builds++;
                } else {
                    for (g = 0; g < 4; ++g)
                        g_b90_counts[4 * slot + g] = 0;
                    *(int32_t *)(ch + 0x0Cu) = nlev - 1;
                    *(int32_t *)(ch + 0x94u) = slot;
                }
            }
        }
    }

    *(int32_t *)(p + 0x24u) = cam_cell_x;
    *(int32_t *)(p + 0x28u) = cam_cell_z;
    return 1;
}

static int b90_patch_jmp(uintptr_t va, const uint8_t *exp, const uint8_t *mask,
                         size_t len, void *stub, const char *tag)
{
    uint8_t pat[16];
    int32_t rel;
    if (len < 5u || len > sizeof(pat))
        return 0;
    rel = (int32_t)((uintptr_t)stub - (va + 5u));
    pat[0] = 0xE9u;
    memcpy(pat + 1, &rel, 4u);
    if (len > 5u)
        memset(pat + 5, 0x90, len - 5u);
    return sm5_hook_patch_masked(va, exp, mask, pat, len, tag);
}

int gfx_terrain_tex_install(void)
{
    static const uint8_t k_exp_alt1[7]    = { 0x0F,0xB6,0x93,0xF5,0x00,0x00,0x00 };
    static const uint8_t k_pat_alt1[7]    = { 0x31,0xD2,0x90,0x90,0x90,0x90,0x90 };
    static const uint8_t k_exp_alt2[7]    = { 0x0F,0xB6,0x83,0xF5,0x00,0x00,0x00 };
    static const uint8_t k_pat_alt2[7]    = { 0x31,0xC0,0x90,0x90,0x90,0x90,0x90 };
    static const uint8_t k_exp_base[5]    = { 0xA3,0,0,0,0 };
    static const uint8_t k_msk_base[5]    = { 0xFF,0,0,0,0 };
    static const uint8_t k_exp_mesh[7]    = { 0x89,0x84,0xB3,0x54,0x82,0x02,0x00 };
    static const uint8_t k_exp_dev[6]     = { 0x0F,0x57,0xC0,0x83,0xEC,0x0C };
    static const uint8_t k_exp_stream[12] = { 0xF3,0x0F,0x10,0x32, 0xF2,0x0F,0x10,0x3D, 0,0,0,0 };
    static const uint8_t k_msk_stream[12] = { 0xFF,0xFF,0xFF,0xFF, 0xFF,0xFF,0xFF,0xFF, 0,0,0,0 };

    g_b90_active = 0;
    if (!g_b90_enable)
        return 1;

    if (!g_va.gfx.va_b90_alt_pass1 || !g_va.gfx.va_b90_alt_pass2 ||
        !g_va.gfx.va_b90_land_base || !g_va.gfx.va_b90_land_mesh ||
        !g_va.gfx.va_b90_dev_cap   || !g_va.gfx.va_b90_stream    ||
        !g_va.gfx.va_b90_stream_done || !g_va.gfx.fn_load_chunk_a ||
        !g_va.gfx.fn_create_idx_stream || !g_va.gfx.dat_landscape_ptr ||
        !g_va.gfx.dat_cell_size_250) {
        SM5_LOGW("terrain", "B90 skipped: incomplete profile VAs");
        return 0;
    }

    b90_recalc_radius();
    if (g_b90_slot_max < 25) g_b90_slot_max = 25;
    if (g_b90_slot_max > B90_MAX_SLOTS) g_b90_slot_max = B90_MAX_SLOTS;

    /* Precheck all 6 boot sites before writing */
    if (!sm5_hook_verify_masked(g_va.gfx.va_b90_alt_pass1, k_exp_alt1, NULL, 7u) ||
        !sm5_hook_verify_masked(g_va.gfx.va_b90_alt_pass2, k_exp_alt2, NULL, 7u) ||
        !sm5_hook_verify_masked(g_va.gfx.va_b90_land_base, k_exp_base, k_msk_base, 5u) ||
        !sm5_hook_verify_abs32_operand(g_va.gfx.va_b90_land_base, 1u, g_va.gfx.dat_landscape_ptr) ||
        !sm5_hook_verify_masked(g_va.gfx.va_b90_land_mesh, k_exp_mesh, NULL, 7u) ||
        !sm5_hook_verify_masked(g_va.gfx.va_b90_dev_cap,   k_exp_dev,  NULL, 6u) ||
        !sm5_hook_verify_masked(g_va.gfx.va_b90_stream,    k_exp_stream, k_msk_stream, 12u) ||
        !sm5_hook_verify_abs32_operand(g_va.gfx.va_b90_stream, 8u, g_va.gfx.dat_cell_size_250)) {
        SM5_LOGW("terrain", "B90 precheck failed -> 0 patches installed");
        return 0;
    }

    g_b90_va_land_ptr    = g_va.gfx.dat_landscape_ptr;
    g_b90_va_cell_250    = g_va.gfx.dat_cell_size_250;
    g_b90_land_base_ret  = g_va.gfx.va_b90_land_base + 5u;
    g_b90_land_mesh_ret  = g_va.gfx.va_b90_land_mesh + 7u;
    g_b90_dev_ret        = g_va.gfx.va_b90_dev_cap + 6u;
    g_b90_stream_cont    = g_va.gfx.va_b90_stream + 12u;
    g_b90_stream_done    = g_va.gfx.va_b90_stream_done;
    g_b90_fn_load_chunka = g_va.gfx.fn_load_chunk_a;

    /* Snapshot originals of all 6 boot sites for atomic reverse-order rollback */
    {
        struct { uintptr_t va; uint8_t orig[12]; size_t len; } boot_undo[6];
        int n_done = 0, i;

        boot_undo[0].va = g_va.gfx.va_b90_alt_pass1; boot_undo[0].len = 7u;
        boot_undo[1].va = g_va.gfx.va_b90_alt_pass2; boot_undo[1].len = 7u;
        boot_undo[2].va = g_va.gfx.va_b90_land_base; boot_undo[2].len = 5u;
        boot_undo[3].va = g_va.gfx.va_b90_land_mesh; boot_undo[3].len = 7u;
        boot_undo[4].va = g_va.gfx.va_b90_dev_cap;   boot_undo[4].len = 6u;
        boot_undo[5].va = g_va.gfx.va_b90_stream;    boot_undo[5].len = 12u;
        for (i = 0; i < 6; i++)
            memcpy(boot_undo[i].orig, (const void *)boot_undo[i].va, boot_undo[i].len);

        if (sm5_hook_patch_masked(g_va.gfx.va_b90_alt_pass1, k_exp_alt1, NULL, k_pat_alt1, 7u, "gfx.b90_alt1")) {
            n_done = 1;
            if (sm5_hook_patch_masked(g_va.gfx.va_b90_alt_pass2, k_exp_alt2, NULL, k_pat_alt2, 7u, "gfx.b90_alt2")) {
                n_done = 2;
                if (b90_patch_jmp(g_va.gfx.va_b90_land_base, k_exp_base, k_msk_base, 5u, (void *)gfx_b90_land_base_stub, "gfx.b90_land_base")) {
                    n_done = 3;
                    if (b90_patch_jmp(g_va.gfx.va_b90_land_mesh, k_exp_mesh, NULL, 7u, (void *)gfx_b90_land_mesh_stub, "gfx.b90_land_mesh")) {
                        n_done = 4;
                        if (b90_patch_jmp(g_va.gfx.va_b90_dev_cap, k_exp_dev, NULL, 6u, (void *)gfx_b90_dev_stub, "gfx.b90_dev_cap")) {
                            n_done = 5;
                            if (b90_patch_jmp(g_va.gfx.va_b90_stream, k_exp_stream, k_msk_stream, 12u, (void *)gfx_b90_stream_stub, "gfx.b90_stream"))
                                n_done = 6;
                        }
                    }
                }
            }
        }
        if (n_done != 6) {
            SM5_LOGE("terrain", "B90 boot hook %d/6 failed -> rolling back", n_done);
            for (i = n_done - 1; i >= 0; i--)
                sm5_hook_write_bytes(boot_undo[i].va, boot_undo[i].orig, boot_undo[i].len,
                                     "gfx.b90_boot_rb", SM5_HOOK_ALLOW_OVERLAP);
            return 0;
        }
    }

    if (d3d_hub_is_active()) {
        d3d_hub_lifecycle_t lc;
        memset(&lc, 0, sizeof(lc));
        lc.name          = "gfx_terrain_tex";
        lc.on_post_reset = b90_on_post_reset;
        d3d_hub_reg_lifecycle(&lc);
    }

    g_b90_active = 1;
    SM5_LOGI("terrain", "B90 terrain clarity armed (range=%.0f n=%d cache=%d slotmax=%d)",
             (double)g_b90_range, g_b90_radius_cells, g_b90_cache, g_b90_slot_max);
    return 1;
}

void gfx_terrain_tex_shutdown(void)
{
    g_b90_p1_synced_land[0] = 0u;
    g_b90_p1_synced_land[1] = 0u;
    if (!g_b90_active)
        return;
    SM5_LOGI("terrain", "B90 shutdown stats: builds=%d hits=%d fastskip=%d stalefix=%d",
             g_b90_stat_builds, g_b90_stat_hits, g_b90_stat_fastskip, g_b90_stat_stalefix);
}
