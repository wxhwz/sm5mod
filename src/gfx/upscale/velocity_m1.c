/* ============================================================================
 * velocity_m1.c - Selective Dynamic-Object Velocity Buffer Pass (Skinned /
 *                 Rigid / Cloth) & Scoped SR Negative MipLODBias Tracker
 *
 * Architecture (IDA Tier A + Live Battle Verified):
 *   1) 4 pure-GPR scoped code hooks via sm5_hook (0 XMM registers touched):
 *        - va_m1_coord3_call   (TW: 0x40B428 -> 0x506420): opaque/alpha dynamic units
 *        - va_m1_coord1_call   (TW: 0x40B48F -> 0x5064B0): transparent dynamic units
 *        - fn_prim_apply_cloth (TW: 0x509A60, 6B detour):  captures p_slot = *(e1+0x18)
 *        - fn_prim_apply_norm  (TW: 0x48EC90, 5B detour):  captures p_slot + detects
 *          dynamic stage matrix arenas (RVG_ScenePtr_R94 + SM5_OFF_SCENE_DYN_ARENAS)
 *   2) Pure d3d_hub integration (shader creation observer + scoped tracker).
 *      Zero legacy vtable patching code; all raw COM calls go via d3d_hub_orig().
 *   3) Lazy VirtualAlloc history arenas (0 bytes allocated when Upscale.Enable=0).
 *   4) Automatic CTAB + bytecode VS classifier (Rigid / Skinned / Cloth 1..4 bones).
 *   5) O(N) counting-bucket-sorted Early-Z velocity replay pass into T_mv_dyn.
 * ============================================================================ */
#include "gfx/upscale/velocity_m1.h"
#include "d3d/d3d_hub.h"
#include "addr/sm5_va.h"
#include "addr/sm5_offsets.h"
#include "core/sm5_hook.h"
#include "core/sm5_log.h"
#include "compiled/vel_m1_shaders.h"

#include <d3d9.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* ---- Capacities (allocated lazily on install, 0 per-frame heap allocs) ---- */
#define M1_VS_CACHE_CAP    256u
#define M1_MAX_DRAWS       4096u
#define M1_HIST_CAP        8192u     /* power of 2 */
#define M1_HIST_MASK       (M1_HIST_CAP - 1u)
#define M1_ARENA_VEC4_CAP  131072u   /* 2.0 MiB per bank x 2 banks = 4.0 MiB total */
#define M1_TRACK_VSC_REGS  160u      /* c0..c159: mW2P + mL2W[96] + bMatIdx + vCtrl[40] */
#define M1_MAX_STREAMS     4u

/* VS classification kind */
#define M1_VSKIND_NONE     0u
#define M1_VSKIND_SKIN     1u        /* Type A: bSkin + mL2W[<=96] + bMatIdx */
#define M1_VSKIND_RIGID    2u        /* Type B: mL2W[3] */
#define M1_VSKIND_CLOTH    3u        /* Type C: mL2W[<=24] + vCtrl[<=40] */

/* Cross-EXE invariant entry bytes for detour verification */
static const uint8_t k_exp_apply_cloth[6] = { 0x8B, 0x48, 0x04, 0x53, 0x55, 0x57 };
static const uint8_t k_exp_apply_norm[5]  = { 0x8B, 0x48, 0x04, 0x53, 0x57 };

/* ---- Pure-GPR Asm Stub Shared State (zero XMM touched) ---- */
static volatile uint32_t g_m1_in_dyn_pass     __attribute__((used)) = 0u;
static volatile uint32_t g_m1_cur_slot        __attribute__((used)) = 0u;
static volatile uint32_t g_m1_entry_is_stage  __attribute__((used)) = 0u;
static volatile uint32_t g_m1_stage_arena0_lo __attribute__((used)) = 0u;
static volatile uint32_t g_m1_stage_arena0_hi __attribute__((used)) = 0u;
static volatile uint32_t g_m1_stage_arena1_lo __attribute__((used)) = 0u;
static volatile uint32_t g_m1_stage_arena1_hi __attribute__((used)) = 0u;

static uintptr_t g_m1_fn_coord3       __attribute__((used)) = 0u;
static uintptr_t g_m1_fn_coord1       __attribute__((used)) = 0u;
static void     *g_m1_tramp_cloth     __attribute__((used)) = NULL;
static void     *g_m1_tramp_norm      __attribute__((used)) = NULL;

/* 0x40B428 (5B call): RG_Scene_DrawPlayerCoordinators3_R118 (__usercall(eax, edi), 0 stack args)
 * Pure GPR stub: 0 XMM instructions, preserves all registers/flags across target call. */
static void __attribute__((naked)) stub_m1_coord3(void)
{
    __asm__ __volatile__(
        "mov  dword ptr [%P[in_dyn]], 1\n\t"
        "mov  dword ptr [%P[is_stg]], 0\n\t"
        "call dword ptr [%P[fn]]\n\t"
        "mov  dword ptr [%P[in_dyn]], 0\n\t"
        "mov  dword ptr [%P[slot]], 0\n\t"
        "ret\n\t"
        : : [in_dyn]"i"(&g_m1_in_dyn_pass),
            [is_stg]"i"(&g_m1_entry_is_stage),
            [slot]"i"(&g_m1_cur_slot),
            [fn]"i"(&g_m1_fn_coord3)
    );
}

/* 0x40B48F (5B call): RG_Scene_DrawPlayerCoordinator1_R118 (__usercall(eax, edi), 0 stack args)
 * Pure GPR stub: 0 XMM instructions. */
static void __attribute__((naked)) stub_m1_coord1(void)
{
    __asm__ __volatile__(
        "mov  dword ptr [%P[in_dyn]], 1\n\t"
        "mov  dword ptr [%P[is_stg]], 0\n\t"
        "call dword ptr [%P[fn]]\n\t"
        "mov  dword ptr [%P[in_dyn]], 0\n\t"
        "mov  dword ptr [%P[slot]], 0\n\t"
        "ret\n\t"
        : : [in_dyn]"i"(&g_m1_in_dyn_pass),
            [is_stg]"i"(&g_m1_entry_is_stage),
            [slot]"i"(&g_m1_cur_slot),
            [fn]"i"(&g_m1_fn_coord1)
    );
}

/* 0x509A60 (6B detour): RG_PrimSet_ApplyEntryCloth_R80
 * First original insn is `mov ecx, [eax+4]`, so ECX is dead at entry; EFLAGS untouched. */
static void __attribute__((naked)) stub_m1_apply_cloth(void)
{
    __asm__ __volatile__(
        "mov  ecx, dword ptr [eax+4]\n\t"
        "mov  ecx, dword ptr [ecx+0x18]\n\t"
        "mov  dword ptr [%P[slot]], ecx\n\t"
        "jmp  dword ptr [%P[tramp]]\n\t"
        : : [slot]"i"(&g_m1_cur_slot),
            [tramp]"i"(&g_m1_tramp_cloth)
    );
}

/* 0x48EC90 (5B detour): RG_PrimSet_ApplyEntry_R80
 * ECX (overwritten at 0x48EC90), EDX (overwritten at 0x48ECA3 `mov edx, [eax]`),
 * and EFLAGS (overwritten at 0x48EC98 `test edi, edi`) are dead at entry. Pure GPR. */
static void __attribute__((naked)) stub_m1_apply_norm(void)
{
    __asm__ __volatile__(
        "mov  ecx, dword ptr [eax+4]\n\t"
        "mov  edx, dword ptr [ecx+0x18]\n\t"
        "mov  dword ptr [%P[slot]], edx\n\t"
        "mov  dword ptr [%P[is_stg]], 0\n\t"
        "cmp  dword ptr [%P[in_dyn]], 0\n\t"
        "jne  3f\n\t"
        "mov  ecx, dword ptr [ecx+0x08]\n\t"
        "mov  edx, dword ptr [%P[a0_lo]]\n\t"
        "test edx, edx\n\t"
        "jz   1f\n\t"
        "cmp  ecx, edx\n\t"
        "jb   1f\n\t"
        "cmp  ecx, dword ptr [%P[a0_hi]]\n\t"
        "jb   2f\n\t"
        "1:\n\t"
        "mov  edx, dword ptr [%P[a1_lo]]\n\t"
        "test edx, edx\n\t"
        "jz   3f\n\t"
        "cmp  ecx, edx\n\t"
        "jb   3f\n\t"
        "cmp  ecx, dword ptr [%P[a1_hi]]\n\t"
        "jae  3f\n\t"
        "2:\n\t"
        "mov  dword ptr [%P[is_stg]], 1\n\t"
        "3:\n\t"
        "jmp  dword ptr [%P[tramp]]\n\t"
        : : [slot]"i"(&g_m1_cur_slot),
            [is_stg]"i"(&g_m1_entry_is_stage),
            [in_dyn]"i"(&g_m1_in_dyn_pass),
            [a0_lo]"i"(&g_m1_stage_arena0_lo),
            [a0_hi]"i"(&g_m1_stage_arena0_hi),
            [a1_lo]"i"(&g_m1_stage_arena1_lo),
            [a1_hi]"i"(&g_m1_stage_arena1_hi),
            [tramp]"i"(&g_m1_tramp_norm)
    );
}

/* ---- Local Types ---- */
typedef HRESULT (__stdcall *pfn_vs_getfn_t)(IDirect3DVertexShader9 *, void *, UINT *);

typedef struct m1_vs_info_s {
    IDirect3DVertexShader9 *vs;
    uint8_t  kind;          /* M1_VSKIND_* */
    uint8_t  cloth_nbones;  /* 1..4 for Type C cloth */
    uint8_t  ml2w_reg;      /* start reg of mL2W (e.g. 4, 8, 12) */
    uint8_t  ml2w_cnt;      /* max float4 count of mL2W (3, 6..24, 96) */
    uint8_t  vctrl_reg;     /* start reg of vCtrl (e.g. 104) */
    uint8_t  vctrl_cnt;     /* float4 count of vCtrl (40) */
    int16_t  bmatidx_reg;   /* float4 reg of bMatIdx (e.g. 104, 102, or -1) */
    int16_t  bskin_creg;    /* optional float mirror of bSkin[0..1], or -1 */
    uint8_t  mw2p_reg;      /* start reg of mW2P (0 or 4) */
    uint8_t  _pad;
} m1_vs_info_t;

typedef struct m1_hist_slot_s {
    uint32_t frame_tag;
    uint32_t slot_ptr;
    uint32_t vb0_ptr;
    uint32_t ib_ptr;
    uint32_t start_prim;
    uint32_t data_off;      /* float4 offset into bank's arena */
    uint16_t ml2w_cnt;
    uint16_t vctrl_cnt;
} m1_hist_slot_t;

typedef struct m1_draw_rec_s {
    IDirect3DVertexDeclaration9 *vdecl;
    IDirect3DIndexBuffer9       *ib;
    IDirect3DBaseTexture9       *tex0;
    IDirect3DVertexBuffer9      *vb[M1_MAX_STREAMS];
    UINT                         vb_off[M1_MAX_STREAMS];
    UINT                         vb_stride[M1_MAX_STREAMS];
    D3DPRIMITIVETYPE             prim_type;
    INT                          base_vtx;
    UINT                         min_vtx;
    UINT                         num_vtx;
    UINT                         start_idx;
    UINT                         prim_cnt;
    uint32_t                     cur_off;     /* float4 offset in cur_bank arena */
    uint32_t                     prev_off;    /* float4 offset in prev_bank arena (or cur_off if new) */
    uint8_t                      prev_is_cur; /* 1 if new object -> read from cur_bank */
    uint8_t                      kind;        /* M1_VSKIND_* */
    uint8_t                      ml2w_cnt;    /* 3..96 */
    uint8_t                      vctrl_cnt;   /* 0 or 40 */
    uint8_t                      b0;          /* bSkin[0] or cloth bone hi bit */
    uint8_t                      b1;          /* bSkin[1] or cloth bone lo bit */
    uint8_t                      alpha_test;  /* 1 if alpha-tested cutout with valid tex0 */
    uint8_t                      alpha_ref;   /* 0..255 */
    uint8_t                      cull_mode;   /* D3DCULL_* */
    uint8_t                      num_streams; /* 1..M1_MAX_STREAMS */
    uint8_t                      _pad[2];
    float                        bmatidx;     /* Type A skinFlags.x */
} m1_draw_rec_t;

/* Lazily allocated work block (keeps DLL .bss = 0 when Upscale.Enable = 0) */
typedef struct m1_work_mem_s {
    m1_hist_slot_t  hist_tbl[2][M1_HIST_CAP];
    float           hist_arena[2][M1_ARENA_VEC4_CAP * 4u];
    m1_draw_rec_t   draws[M1_MAX_DRAWS];
    m1_draw_rec_t  *sort_ptrs[M1_MAX_DRAWS];
    m1_vs_info_t    vs_cache[M1_VS_CACHE_CAP];
    float           trk_vsc[M1_TRACK_VSC_REGS * 4u];
    DWORD           vs_analyze_buf[4096];
} m1_work_mem_t;

static m1_work_mem_t    *g_mem         = NULL;
static int               g_installed   = 0;
static IDirect3DDevice9 *g_owner_dev   = NULL;

/* P4 SR scoped negative MipLODBias state (stages 0..7 only, active strictly inside DrawPlayerView) */
static int   g_sr_mipbias_active = 0;
static float g_sr_mipbias_delta  = 0.0f;
static DWORD g_sr_saved_mipbias[8];

/* Owned velocity shaders (created once per device) */
static IDirect3DVertexShader9 *g_vel_vs_rigid  = NULL;
static IDirect3DVertexShader9 *g_vel_vs_skin   = NULL;
static IDirect3DVertexShader9 *g_vel_vs_cloth  = NULL;
static IDirect3DPixelShader9  *g_vel_ps_opaque = NULL;
static IDirect3DPixelShader9  *g_vel_ps_alpha  = NULL;

/* VS classifier cache metadata */
static uint32_t                g_vs_cache_count = 0u;
static IDirect3DVertexShader9 *g_vs_mru_ptr     = NULL;
static const m1_vs_info_t     *g_vs_mru_inf     = NULL;
static const m1_vs_info_t      g_vs_none_inf    = { NULL, M1_VSKIND_NONE, 0, 0, 0, 0, 0, -1, -1, 0, 0 };

/* Per-frame tracked D3D9 state */
static int g_m1_in_scene        = 0;
static int g_m1_replaying       = 0;
static int g_m1_opt_nozwrite    = 0;
static int g_m1_opt_skip_static = 1;

static IDirect3DSurface9           *g_m1_expected_rt0 = NULL;
static IDirect3DSurface9           *g_trk_rt0         = NULL;
static IDirect3DVertexShader9      *g_trk_vs          = NULL;
static IDirect3DVertexDeclaration9 *g_trk_vdecl       = NULL;
static IDirect3DIndexBuffer9       *g_trk_ib          = NULL;
static IDirect3DBaseTexture9       *g_trk_tex0        = NULL;
static struct {
    IDirect3DVertexBuffer9 *vb;
    UINT offset;
    UINT stride;
} g_trk_stream[M1_MAX_STREAMS];

static DWORD    g_trk_zwrite      = 1u;
static DWORD    g_trk_alphatest   = 0u;
static DWORD    g_trk_alphafunc   = D3DCMP_ALWAYS;
static DWORD    g_trk_alpharef    = 0u;
static DWORD    g_trk_cullmode    = D3DCULL_CCW;
static BOOL     g_trk_vscb[4]     = { 0, 0, 0, 0 };
static uint32_t g_trk_ml2w_end_c4 = 96u;

/* Double-buffered history bank metadata */
static uint32_t g_hist_arena_used[2] = { 0u, 0u };
static uint32_t g_hist_gen[2]        = { 0u, 0u };
static uint32_t g_hist_entries[2]    = { 0u, 0u };
static uint32_t g_cur_bank           = 0u;
static uint32_t g_prev_bank_valid    = 0u;
static uint32_t g_m1_draw_count      = 0u;

/* Per-frame stats */
static uint32_t      g_stat_recorded     = 0u;
static uint32_t      g_stat_skipped_same = 0u;
static uint32_t      g_stat_skipped_dist = 0u;
static uint32_t      g_stat_stage_dyn    = 0u;
static uint32_t      g_stat_new_obj      = 0u;
static uint32_t      g_stat_overflows    = 0u;
static float         g_m1_cam_eye[3]     = { 0.0f, 0.0f, 0.0f };
static float         g_m1_max_dist2      = 0.0f;
static LARGE_INTEGER g_m1_qpc_freq;

static inline void m1_safe_release(void **pp)
{
    if (pp && *pp) {
        IUnknown *u = (IUnknown *)(*pp);
        *pp = NULL;
        u->lpVtbl->Release(u);
    }
}

/* ---- Automatic CTAB + Bytecode VS Classifier ---- */

static void m1_vs_cache_clear(void)
{
    g_vs_cache_count = 0u;
    g_vs_mru_ptr     = NULL;
    g_vs_mru_inf     = NULL;
}

static void m1_vs_cache_evict(IDirect3DVertexShader9 *vs)
{
    uint32_t i;
    if (!vs || !g_mem)
        return;
    if (g_vs_mru_ptr == vs) {
        g_vs_mru_ptr = NULL;
        g_vs_mru_inf = NULL;
    }
    for (i = 0u; i < g_vs_cache_count; ++i) {
        if (g_mem->vs_cache[i].vs == vs) {
            if (i + 1u < g_vs_cache_count)
                g_mem->vs_cache[i] = g_mem->vs_cache[g_vs_cache_count - 1u];
            g_vs_cache_count--;
            g_vs_mru_ptr = NULL;
            g_vs_mru_inf = NULL;
            return;
        }
    }
}

static void m1_analyze_vs(IDirect3DVertexShader9 *vs, m1_vs_info_t *out)
{
    DWORD *s_code;
    void **vt;
    pfn_vs_getfn_t fn_get;
    UINT sz;
    UINT ndw, i;
    int has_mw2p = 0, has_ml2w = 0, has_vctrl = 0, has_bskin = 0;
    uint32_t dp4_c4_rel = 0u;

    memset(out, 0, sizeof(*out));
    out->vs          = vs;
    out->bmatidx_reg = -1;
    out->bskin_creg  = -1;

    if (!vs || !g_mem)
        return;
    s_code = g_mem->vs_analyze_buf;
    sz = (UINT)sizeof(g_mem->vs_analyze_buf);

    vt = *(void ***)vs;
    if (!sm5_is_valid_ptr(vt))
        return;
    fn_get = (pfn_vs_getfn_t)vt[4]; /* IDirect3DVertexShader9::GetFunction */
    if (!fn_get || FAILED(fn_get(vs, s_code, &sz)) || sz < 8u || sz > sizeof(g_mem->vs_analyze_buf))
        return;

    ndw = sz >> 2;
    if ((s_code[0] >> 16) != 0xFFFEu)
        return;

    i = 1u;
    while (i < ndw) {
        DWORD tok = s_code[i];
        uint16_t op = (uint16_t)(tok & 0xFFFFu);
        UINT ilen;
        if (op == 0xFFFFu)
            break;
        if (op == 0xFFFEu) {
            UINT clen = (tok >> 16) & 0x7FFFu;
            if (clen >= 8u && i + 1u + clen <= ndw && s_code[i + 1u] == 0x42415443u /* 'CTAB' */) {
                const uint8_t *base = (const uint8_t *)&s_code[i + 2u];
                uint32_t ctab_bytes = (clen - 1u) * 4u;
                if (ctab_bytes >= 28u) {
                    uint32_t nconst   = *(const uint32_t *)(base + 12u);
                    uint32_t info_off = *(const uint32_t *)(base + 16u);
                    uint32_t c;
                    if (info_off < ctab_bytes && nconst <= 128u &&
                        info_off + nconst * 20u <= ctab_bytes) {
                        for (c = 0u; c < nconst; ++c) {
                            const uint8_t *ci = base + info_off + c * 20u;
                            uint32_t nm_off = *(const uint32_t *)(ci + 0u);
                            uint16_t rset   = *(const uint16_t *)(ci + 4u);
                            uint16_t ridx   = *(const uint16_t *)(ci + 6u);
                            uint16_t rcnt   = *(const uint16_t *)(ci + 8u);
                            const char *nm;
                            if (nm_off >= ctab_bytes) continue;
                            nm = (const char *)(base + nm_off);
                            if (strcmp(nm, "mW2P") == 0 && rset == 2u) {
                                has_mw2p = 1;
                                out->mw2p_reg = (uint8_t)ridx;
                            } else if (strcmp(nm, "mL2W") == 0 && rset == 2u) {
                                has_ml2w = 1;
                                out->ml2w_reg = (uint8_t)ridx;
                                out->ml2w_cnt = (uint8_t)(rcnt > 96u ? 96u : rcnt);
                            } else if (strcmp(nm, "vCtrl") == 0 && rset == 2u) {
                                has_vctrl = 1;
                                out->vctrl_reg = (uint8_t)ridx;
                                out->vctrl_cnt = (uint8_t)(rcnt > 40u ? 40u : rcnt);
                            } else if (strcmp(nm, "bSkin") == 0) {
                                has_bskin = 1;
                                if (rset == 2u)
                                    out->bskin_creg = (int16_t)ridx;
                            } else if (strcmp(nm, "bMatIdx") == 0 && rset == 2u) {
                                out->bmatidx_reg = (int16_t)ridx;
                            }
                        }
                    }
                }
            }
            i += 1u + clen;
            continue;
        }
        ilen = (tok >> 24) & 0xFu;
        if (i + 1u + ilen > ndw)
            break;
        if (op == 0x0009u && ilen >= 3u) { /* D3DSIO_DP4 */
            UINT idx = 1u;
            DWORD dt = s_code[i + idx++];
            if (dt & 0x2000u) idx++;
            while (idx <= ilen) {
                DWORD st = s_code[i + idx++];
                uint8_t  rt  = (uint8_t)(((st >> 28) & 0x7u) | ((st >> 8) & 0x18u));
                uint16_t rn  = (uint16_t)(st & 0x7FFu);
                uint8_t  rel = (uint8_t)((st & 0x2000u) ? 1u : 0u);
                if (rel) idx++;
                if (rt == 2u && rn == 4u && rel)
                    dp4_c4_rel++;
            }
        }
        i += 1u + ilen;
    }

    if (!has_mw2p || !has_ml2w)
        return;

    if (has_vctrl && out->ml2w_cnt <= 24u && out->vctrl_cnt > 0u && out->vctrl_cnt <= 40u) {
        uint8_t nb = (uint8_t)dp4_c4_rel;
        if (nb == 0u || nb > 4u) {
            nb = (uint8_t)(out->ml2w_cnt / 3u);
            if (nb < 1u) nb = 1u;
            if (nb > 4u) nb = 4u;
        }
        out->kind         = M1_VSKIND_CLOTH;
        out->cloth_nbones = nb;
    } else if (has_bskin && out->ml2w_cnt >= 3u && out->ml2w_cnt <= 96u) {
        out->kind = M1_VSKIND_SKIN;
    } else if (out->ml2w_cnt == 3u) {
        out->kind = M1_VSKIND_RIGID;
    }
}

static inline const m1_vs_info_t *m1_get_vs_info(IDirect3DVertexShader9 *vs)
{
    uint32_t i;
    if (!vs || !g_mem) return &g_vs_none_inf;
    if (vs == g_vs_mru_ptr && g_vs_mru_inf)
        return g_vs_mru_inf;
    for (i = 0u; i < g_vs_cache_count; ++i) {
        if (g_mem->vs_cache[i].vs == vs) {
            g_vs_mru_ptr = vs;
            g_vs_mru_inf = &g_mem->vs_cache[i];
            return g_vs_mru_inf;
        }
    }
    if (g_vs_cache_count < M1_VS_CACHE_CAP) {
        m1_vs_info_t *e = &g_mem->vs_cache[g_vs_cache_count++];
        m1_analyze_vs(vs, e);
        g_vs_mru_ptr = vs;
        g_vs_mru_inf = e;
        return e;
    }
    return &g_vs_none_inf;
}

/* ---- History Hash Table Helpers (O(1) frame_tag clear, 0 memset/frame) ---- */

static inline uint32_t m1_hash_key(uint32_t slot, uint32_t vb0, uint32_t ib, uint32_t sp)
{
    uint32_t h = slot * 2654435761u;
    h ^= vb0 * 2246822519u;
    h ^= ib  * 3266489917u;
    h ^= sp  * 668265263u;
    h ^= h >> 16;
    h *= 0x7FEB352Du;
    h ^= h >> 15;
    return h;
}

static const m1_hist_slot_t *m1_hist_find(uint32_t bank, uint32_t slot, uint32_t vb0, uint32_t ib, uint32_t sp)
{
    uint32_t gen = g_hist_gen[bank];
    uint32_t idx = m1_hash_key(slot, vb0, ib, sp) & M1_HIST_MASK;
    uint32_t probe;
    for (probe = 0u; probe < 16u; ++probe) {
        const m1_hist_slot_t *s = &g_mem->hist_tbl[bank][(idx + probe) & M1_HIST_MASK];
        if (s->frame_tag != gen)
            return NULL;
        if (s->slot_ptr == slot && s->vb0_ptr == vb0 && s->ib_ptr == ib && s->start_prim == sp)
            return s;
    }
    return NULL;
}

static m1_hist_slot_t *m1_hist_insert(uint32_t bank, uint32_t slot, uint32_t vb0, uint32_t ib, uint32_t sp,
                                      uint32_t data_off, uint16_t ml2w_cnt, uint16_t vctrl_cnt)
{
    uint32_t gen = g_hist_gen[bank];
    uint32_t idx = m1_hash_key(slot, vb0, ib, sp) & M1_HIST_MASK;
    uint32_t probe;
    for (probe = 0u; probe < 16u; ++probe) {
        m1_hist_slot_t *s = &g_mem->hist_tbl[bank][(idx + probe) & M1_HIST_MASK];
        if (s->frame_tag != gen) {
            s->frame_tag  = gen;
            s->slot_ptr   = slot;
            s->vb0_ptr    = vb0;
            s->ib_ptr     = ib;
            s->start_prim = sp;
            s->data_off   = data_off;
            s->ml2w_cnt   = ml2w_cnt;
            s->vctrl_cnt  = vctrl_cnt;
            g_hist_entries[bank]++;
            return s;
        }
        if (s->slot_ptr == slot && s->vb0_ptr == vb0 && s->ib_ptr == ib && s->start_prim == sp) {
            /* Already stored in this frame (multi-pass sub-mesh): keep first snapshot */
            return s;
        }
    }
    return NULL;
}

/* ---- d3d_hub Scoped Tracker Callbacks ---- */

static HRESULT __stdcall m1_hk_SetRT(void *dev, DWORD idx, void *surf)
{
    const d3d_hub_orig_t *o = d3d_hub_orig();
    if (idx == 0u && g_m1_in_scene && !g_m1_replaying)
        g_trk_rt0 = (IDirect3DSurface9 *)surf;
    return o->SetRT(dev, idx, surf);
}

static HRESULT __stdcall m1_hk_SetRS(void *dev, DWORD rs, DWORD val)
{
    const d3d_hub_orig_t *o = d3d_hub_orig();
    if (g_m1_in_scene && !g_m1_replaying) {
        if (rs == D3DRS_ZWRITEENABLE)        g_trk_zwrite    = val;
        else if (rs == D3DRS_ALPHATESTENABLE) g_trk_alphatest = val;
        else if (rs == D3DRS_ALPHAFUNC)       g_trk_alphafunc = val;
        else if (rs == D3DRS_ALPHAREF)        g_trk_alpharef  = val;
        else if (rs == D3DRS_CULLMODE)        g_trk_cullmode  = val;
    }
    return o->SetRS(dev, rs, val);
}

static HRESULT __stdcall m1_hk_SetTex(void *dev, DWORD stage, void *tex)
{
    const d3d_hub_orig_t *o = d3d_hub_orig();
    if (stage == 0u && g_m1_in_scene && !g_m1_replaying)
        g_trk_tex0 = (IDirect3DBaseTexture9 *)tex;
    return o->SetTex(dev, stage, tex);
}

static HRESULT __stdcall m1_hk_SetSS(void *dev, DWORD stage, DWORD type, DWORD val)
{
    const d3d_hub_orig_t *o = d3d_hub_orig();
    if (g_sr_mipbias_active && type == D3DSAMP_MIPMAPLODBIAS && stage < 8u) {
        float f;
        g_sr_saved_mipbias[stage] = val;
        memcpy(&f, &val, sizeof(f));
        f += g_sr_mipbias_delta;
        if (f < -8.0f) f = -8.0f;
        if (f >  4.0f) f =  4.0f;
        memcpy(&val, &f, sizeof(val));
    }
    return o->SetSS(dev, stage, type, val);
}

static HRESULT __stdcall m1_hk_SetVDecl(void *dev, void *decl)
{
    const d3d_hub_orig_t *o = d3d_hub_orig();
    if (g_m1_in_scene && !g_m1_replaying)
        g_trk_vdecl = (IDirect3DVertexDeclaration9 *)decl;
    return o->SetVDecl(dev, decl);
}

static void m1_hub_on_vs_created(void *handle, DWORD crc, const DWORD *orig_bc, DWORD orig_len, int replaced_tag)
{
    (void)crc;
    (void)orig_bc;
    (void)orig_len;
    (void)replaced_tag;
    if (handle)
        m1_vs_cache_evict((IDirect3DVertexShader9 *)handle);
}

static void m1_hub_on_set_vs(void *dev, void *vs)
{
    (void)dev;
    if (g_m1_in_scene && !g_m1_replaying)
        g_trk_vs = (IDirect3DVertexShader9 *)vs;
}

static HRESULT __stdcall m1_hk_SetVSCF(void *dev, UINT start, const float *data, UINT cnt)
{
    const d3d_hub_orig_t *o = d3d_hub_orig();
    if (g_m1_in_scene && !g_m1_replaying && g_mem && data && cnt > 0u && start < M1_TRACK_VSC_REGS) {
        if (g_m1_in_dyn_pass || g_m1_entry_is_stage) {
            UINT n = cnt;
            if (start + n > M1_TRACK_VSC_REGS)
                n = M1_TRACK_VSC_REGS - start;
            memcpy(&g_mem->trk_vsc[start * 4u], data, (size_t)n * 16u);
            if (start <= 4u && start + n > 4u) {
                uint32_t e = (uint32_t)(start + n - 4u);
                if (e > 96u) e = 96u;
                if (e >= 3u) g_trk_ml2w_end_c4 = e;
            } else if (start > 4u && start == 4u + g_trk_ml2w_end_c4 && start < 100u && (n % 3u) == 0u) {
                /* Extend mL2W only on contiguous bone-matrix chunks (3 float4/bone) */
                uint32_t e = (uint32_t)(start + n - 4u);
                if (e > 96u) e = 96u;
                g_trk_ml2w_end_c4 = e;
            }
        }
    }
    return o->SetVSCF(dev, start, data, cnt);
}

static HRESULT __stdcall m1_hk_SetVSCB(void *dev, UINT start, const BOOL *data, UINT cnt)
{
    const d3d_hub_orig_t *o = d3d_hub_orig();
    if (g_m1_in_scene && !g_m1_replaying && data && start < 4u) {
        UINT i, n = cnt;
        if (start + n > 4u) n = 4u - start;
        for (i = 0u; i < n; ++i)
            g_trk_vscb[start + i] = data[i] ? 1 : 0;
    }
    return o->SetVSCB(dev, start, data, cnt);
}

static HRESULT __stdcall m1_hk_SetStream(void *dev, UINT sn, void *vb, UINT off, UINT stride)
{
    const d3d_hub_orig_t *o = d3d_hub_orig();
    if (sn < M1_MAX_STREAMS && g_m1_in_scene && !g_m1_replaying) {
        g_trk_stream[sn].vb     = (IDirect3DVertexBuffer9 *)vb;
        g_trk_stream[sn].offset = off;
        g_trk_stream[sn].stride = stride;
    }
    return o->SetStream(dev, sn, vb, off, stride);
}

static HRESULT __stdcall m1_hk_SetIdx(void *dev, void *ib)
{
    const d3d_hub_orig_t *o = d3d_hub_orig();
    if (g_m1_in_scene && !g_m1_replaying)
        g_trk_ib = (IDirect3DIndexBuffer9 *)ib;
    return o->SetIdx(dev, ib);
}

static HRESULT __stdcall m1_hk_DrawIP(void *dev, DWORD pt,
                                      INT bvi, UINT mvi, UINT nv, UINT si, UINT pc)
{
    const d3d_hub_orig_t *o = d3d_hub_orig();
    HRESULT hr = o->DrawIP(dev, pt, bvi, mvi, nv, si, pc);

    if (!g_m1_in_scene || g_m1_replaying || !g_mem || FAILED(hr))
        return hr;

    /* Fast reject: only dynamic units or dynamic stage arenas (ships/gates/catapults) */
    if (!g_m1_in_dyn_pass && !g_m1_entry_is_stage)
        return hr;

    /* Sub-pass guard: never record Water Reflection / LensFlare / offscreen RT draws */
    if (g_trk_rt0 != g_m1_expected_rt0)
        return hr;

    /* Only record geometry that wrote to depth buffer (unless overridden) */
    if (!g_trk_zwrite && !g_m1_opt_nozwrite)
        return hr;

    if (pc == 0u || !g_trk_vs || !g_trk_vdecl || !g_trk_ib || !g_trk_stream[0].vb)
        return hr;

    {
        const m1_vs_info_t *vsi = m1_get_vs_info(g_trk_vs);
        uint32_t slot_ptr = g_m1_cur_slot;
        uint32_t vb0_ptr  = (uint32_t)(uintptr_t)g_trk_stream[0].vb;
        uint32_t ib_ptr   = (uint32_t)(uintptr_t)g_trk_ib;
        uint32_t sp       = (si << 16) ^ pc ^ ((uint32_t)bvi * 2654435761u);
        uint16_t ml2w_cnt;
        uint16_t vctrl_cnt = 0u;
        uint32_t need_vec4;
        uint32_t cur_off;
        uint32_t prev_off;
        uint8_t  prev_is_cur = 1u;
        uint8_t  b0 = 0u, b1 = 0u;
        float    bmatidx = 0.0f;
        const m1_hist_slot_t *prev_ent = NULL;
        float   *cur_dst;
        int      pose_identical = 0;

        if (vsi->kind == M1_VSKIND_NONE)
            return hr;

        g_stat_recorded++;
        if (g_m1_entry_is_stage)
            g_stat_stage_dyn++;

        if (vsi->kind == M1_VSKIND_RIGID) {
            ml2w_cnt = 3u;
        } else if (vsi->kind == M1_VSKIND_SKIN) {
            if (vsi->bskin_creg >= 0 && vsi->bskin_creg + 1 < (int)M1_TRACK_VSC_REGS) {
                b0 = (g_mem->trk_vsc[(vsi->bskin_creg + 0) * 4u] > 0.5f) ? 1u : 0u;
                b1 = (g_mem->trk_vsc[(vsi->bskin_creg + 1) * 4u] > 0.5f) ? 1u : 0u;
            } else {
                b0 = g_trk_vscb[0] ? 1u : 0u;
                b1 = g_trk_vscb[1] ? 1u : 0u;
            }
            if (vsi->bmatidx_reg >= 0 && vsi->bmatidx_reg < (int)M1_TRACK_VSC_REGS)
                bmatidx = g_mem->trk_vsc[vsi->bmatidx_reg * 4u];
            if (bmatidx <= 0.0f) {
                if (!b0 && !b1)      ml2w_cnt = 3u;
                else if (!b0 && b1)  ml2w_cnt = 6u;
                else if (b0 && !b1)  ml2w_cnt = 9u;
                else                 ml2w_cnt = 12u;
            } else {
                ml2w_cnt = (uint16_t)g_trk_ml2w_end_c4;
                if (ml2w_cnt < 3u) ml2w_cnt = 3u;
                if (ml2w_cnt > vsi->ml2w_cnt) ml2w_cnt = vsi->ml2w_cnt;
            }
        } else { /* M1_VSKIND_CLOTH */
            ml2w_cnt  = vsi->ml2w_cnt;
            vctrl_cnt = vsi->vctrl_cnt;
            b0 = (vsi->cloth_nbones >= 3u) ? 1u : 0u;
            b1 = ((vsi->cloth_nbones == 2u) || (vsi->cloth_nbones >= 4u)) ? 1u : 0u;
        }

        /* Clamp register reads against tracked VSC array bounds */
        if ((uint32_t)vsi->ml2w_reg + (uint32_t)ml2w_cnt > M1_TRACK_VSC_REGS)
            return hr;
        if (vctrl_cnt > 0u && (uint32_t)vsi->vctrl_reg + (uint32_t)vctrl_cnt > M1_TRACK_VSC_REGS)
            return hr;

        need_vec4 = (uint32_t)ml2w_cnt + (uint32_t)vctrl_cnt;
        if (g_hist_arena_used[g_cur_bank] + need_vec4 > M1_ARENA_VEC4_CAP) {
            g_stat_overflows++;
            return hr;
        }

        cur_off = g_hist_arena_used[g_cur_bank];
        cur_dst = &g_mem->hist_arena[g_cur_bank][cur_off * 4u];
        memcpy(cur_dst, &g_mem->trk_vsc[vsi->ml2w_reg * 4u], (size_t)ml2w_cnt * 16u);
        if (vctrl_cnt > 0u) {
            memcpy(cur_dst + ml2w_cnt * 4u,
                   &g_mem->trk_vsc[vsi->vctrl_reg * 4u],
                   (size_t)vctrl_cnt * 16u);
        }
        g_hist_arena_used[g_cur_bank] += need_vec4;

        (void)m1_hist_insert(g_cur_bank, slot_ptr, vb0_ptr, ib_ptr, sp,
                             cur_off, ml2w_cnt, vctrl_cnt);

        if (g_prev_bank_valid) {
            uint32_t pb = g_cur_bank ^ 1u;
            prev_ent = m1_hist_find(pb, slot_ptr, vb0_ptr, ib_ptr, sp);
        }

        if (prev_ent && prev_ent->ml2w_cnt == ml2w_cnt && prev_ent->vctrl_cnt == vctrl_cnt) {
            uint32_t pb = g_cur_bank ^ 1u;
            const float *prev_src = &g_mem->hist_arena[pb][prev_ent->data_off * 4u];
            prev_off    = prev_ent->data_off;
            prev_is_cur = 0u;
            if (memcmp(cur_dst, prev_src, (size_t)need_vec4 * 16u) == 0)
                pose_identical = 1;
        } else {
            prev_off       = cur_off;
            prev_is_cur    = 1u;
            pose_identical = 1;
            g_stat_new_obj++;
        }

        if (pose_identical && g_m1_opt_skip_static) {
            g_stat_skipped_same++;
            return hr;
        }

        /* Distance pruning (still stored in history above for seamless walk-in) */
        if (g_m1_max_dist2 > 0.0f && !g_m1_entry_is_stage) {
            float dx = cur_dst[3]  - g_m1_cam_eye[0];
            float dy = cur_dst[7]  - g_m1_cam_eye[1];
            float dz = cur_dst[11] - g_m1_cam_eye[2];
            if ((dx * dx + dy * dy + dz * dz) > g_m1_max_dist2) {
                g_stat_skipped_dist++;
                return hr;
            }
        }

        if (g_m1_draw_count >= M1_MAX_DRAWS) {
            g_stat_overflows++;
            return hr;
        }

        {
            m1_draw_rec_t *d = &g_mem->draws[g_m1_draw_count++];
            UINT s;
            uint8_t ns = 1u;
            d->vdecl = g_trk_vdecl;
            d->ib    = g_trk_ib;
            d->tex0  = g_trk_tex0;
            for (s = 0u; s < M1_MAX_STREAMS; ++s) {
                d->vb[s]        = g_trk_stream[s].vb;
                d->vb_off[s]    = g_trk_stream[s].offset;
                d->vb_stride[s] = g_trk_stream[s].stride;
                if (g_trk_stream[s].vb != NULL)
                    ns = (uint8_t)(s + 1u);
            }
            d->num_streams = ns;
            d->prim_type   = (D3DPRIMITIVETYPE)pt;
            d->base_vtx    = bvi;
            d->min_vtx     = mvi;
            d->num_vtx     = nv;
            d->start_idx   = si;
            d->prim_cnt    = pc;
            d->cur_off     = cur_off;
            d->prev_off    = prev_off;
            d->prev_is_cur = prev_is_cur;
            d->kind        = vsi->kind;
            d->ml2w_cnt    = (uint8_t)ml2w_cnt;
            d->vctrl_cnt   = (uint8_t)vctrl_cnt;
            d->b0          = b0;
            d->b1          = b1;
            d->alpha_test  = (g_trk_alphatest && g_trk_alphafunc != D3DCMP_ALWAYS &&
                              g_trk_alpharef > 0u && g_trk_tex0 != NULL) ? 1u : 0u;
            d->alpha_ref   = (uint8_t)(g_trk_alpharef > 255u ? 255u : g_trk_alpharef);
            d->cull_mode   = (uint8_t)g_trk_cullmode;
            d->bmatidx     = bmatidx;
        }
    }
    return hr;
}

static const d3d_hub_tracker_t g_m1_hub_tracker = {
    "velocity_m1",
    D3D_SLOT_SET_RT | D3D_SLOT_SET_RS | D3D_SLOT_SET_TEX | D3D_SLOT_SET_SS |
    D3D_SLOT_DRAW_IP | D3D_SLOT_SET_VDECL | D3D_SLOT_SET_VS |
    D3D_SLOT_SET_VSCF | D3D_SLOT_SET_VSCB | D3D_SLOT_SET_STREAM | D3D_SLOT_SET_INDICES,
    m1_hk_SetRT,
    m1_hk_SetRS,
    m1_hk_SetTex,
    m1_hk_SetSS,
    NULL,
    m1_hk_DrawIP,
    m1_hk_SetVDecl,
    m1_hub_on_set_vs,
    m1_hk_SetVSCF,
    m1_hk_SetVSCB,
    m1_hk_SetStream,
    m1_hk_SetIdx,
    NULL,
    NULL
};

/* ---- Scoped SR MipLODBias Control ---- */

void gfx_vel_m1_set_sr_mipbias(void *rawdev_p, int active, float bias_delta)
{
    IDirect3DDevice9 *dev = (IDirect3DDevice9 *)rawdev_p;
    const d3d_hub_orig_t *o = d3d_hub_orig();
    DWORD s;
    d3d_pfn_set_ss_t fn_ss;

    if (!dev || !o)
        return;
    fn_ss = o->SetSS ? o->SetSS : (d3d_pfn_set_ss_t)dev->lpVtbl->SetSamplerState;

    if (active && bias_delta != 0.0f) {
        g_sr_mipbias_delta  = bias_delta;
        g_sr_mipbias_active = 1;
        d3d_hub_set_active_tracker(&g_m1_hub_tracker);
        for (s = 0u; s < 8u; ++s) {
            DWORD cur_dw = 0u, out_dw;
            float f;
            dev->lpVtbl->GetSamplerState(dev, s, D3DSAMP_MIPMAPLODBIAS, &cur_dw);
            g_sr_saved_mipbias[s] = cur_dw;
            memcpy(&f, &cur_dw, sizeof(f));
            f += bias_delta;
            if (f < -8.0f) f = -8.0f;
            if (f >  4.0f) f =  4.0f;
            memcpy(&out_dw, &f, sizeof(out_dw));
            fn_ss(dev, s, D3DSAMP_MIPMAPLODBIAS, out_dw);
        }
    } else if (g_sr_mipbias_active) {
        g_sr_mipbias_active = 0;
        g_sr_mipbias_delta  = 0.0f;
        for (s = 0u; s < 8u; ++s) {
            fn_ss(dev, s, D3DSAMP_MIPMAPLODBIAS, g_sr_saved_mipbias[s]);
        }
        if (!g_m1_in_scene)
            d3d_hub_set_active_tracker(NULL);
    }
}

float gfx_vel_m1_get_sr_mipbias(void)
{
    return g_sr_mipbias_active ? g_sr_mipbias_delta : 0.0f;
}

/* ---- Device / Lifecycle ---- */

void gfx_vel_m1_ensure_device(void *rawdev_p)
{
    IDirect3DDevice9 *dev = (IDirect3DDevice9 *)rawdev_p;
    const d3d_hub_orig_t *o;

    if (!dev || !g_installed)
        return;
    if (g_owner_dev != dev) {
        gfx_vel_m1_release_device(1);
        g_owner_dev = dev;
    }
    d3d_hub_ensure_device(dev);
    o = d3d_hub_orig();
    if (!o)
        return;

    if (!g_vel_vs_rigid && o->CreateVS)
        o->CreateVS(dev, (const DWORD *)g_vel_vs_rigid_bc, (void **)&g_vel_vs_rigid);
    if (!g_vel_vs_skin && o->CreateVS)
        o->CreateVS(dev, (const DWORD *)g_vel_vs_skin_bc, (void **)&g_vel_vs_skin);
    if (!g_vel_vs_cloth && o->CreateVS)
        o->CreateVS(dev, (const DWORD *)g_vel_vs_cloth_bc, (void **)&g_vel_vs_cloth);
    if (!g_vel_ps_opaque && o->CreatePS)
        o->CreatePS(dev, (const DWORD *)g_vel_ps_opaque_bc, (void **)&g_vel_ps_opaque);
    if (!g_vel_ps_alpha && o->CreatePS)
        o->CreatePS(dev, (const DWORD *)g_vel_ps_alpha_bc, (void **)&g_vel_ps_alpha);
}

void gfx_vel_m1_release_device(int full_release)
{
    g_m1_in_scene        = 0;
    g_m1_replaying       = 0;
    g_sr_mipbias_active  = 0;
    g_sr_mipbias_delta   = 0.0f;
    if (d3d_hub_is_active())
        d3d_hub_set_active_tracker(NULL);
    g_m1_in_dyn_pass     = 0u;
    g_m1_entry_is_stage  = 0u;
    g_m1_cur_slot        = 0u;
    g_m1_draw_count      = 0u;
    g_prev_bank_valid    = 0u;
    g_hist_gen[0]       += 2u;
    g_hist_gen[1]       += 2u;
    m1_vs_cache_clear();

    if (full_release) {
        m1_safe_release((void **)&g_vel_vs_rigid);
        m1_safe_release((void **)&g_vel_vs_skin);
        m1_safe_release((void **)&g_vel_vs_cloth);
        m1_safe_release((void **)&g_vel_ps_opaque);
        m1_safe_release((void **)&g_vel_ps_alpha);
        g_owner_dev = NULL;
    }
}

/* ---- Moving Stage Object Arena Discovery (RVG_ScenePtr_R94 + SM5_OFF_SCENE_DYN_ARENAS) ---- */

static void m1_refresh_stage_arenas(int include_stage_dyn)
{
    g_m1_stage_arena0_lo = 0u;
    g_m1_stage_arena0_hi = 0u;
    g_m1_stage_arena1_lo = 0u;
    g_m1_stage_arena1_hi = 0u;
    if (!include_stage_dyn || !g_va.gfx.dat_scene_ptr)
        return;

    {
        const uint8_t *scene = *(const uint8_t * const *)g_va.gfx.dat_scene_ptr;
        const uint32_t *a0;
        const uint32_t *a1;
        if (!sm5_is_valid_ptr(scene))
            return;

        /* scene + SM5_OFF_SCENE_DYN_ARENAS (0x274F0):
         * bank[0] view0 {base, cur, cap} at +0, bank[0] view1 at +12;
         * bank[1] view0 {base, cur, cap} at +24, bank[1] view1 at +36. */
        a0 = (const uint32_t *)(scene + SM5_OFF_SCENE_DYN_ARENAS);
        a1 = (const uint32_t *)(scene + SM5_OFF_SCENE_DYN_ARENAS + 24u);
        if (sm5_is_user_ptr(a0[0]) && a0[1] > 0u && a0[1] <= a0[2] && a0[2] <= 0x2000000u) {
            uint32_t end0 = a0[0] + a0[1];
            if (end0 > a0[0] && sm5_is_user_ptr(end0)) {
                g_m1_stage_arena0_lo = a0[0];
                g_m1_stage_arena0_hi = end0;
            }
        }
        if (sm5_is_user_ptr(a1[0]) && a1[1] > 0u && a1[1] <= a1[2] && a1[2] <= 0x2000000u) {
            uint32_t end1 = a1[0] + a1[1];
            if (end1 > a1[0] && sm5_is_user_ptr(end1)) {
                g_m1_stage_arena1_lo = a1[0];
                g_m1_stage_arena1_hi = end1;
            }
        }
    }
}

void gfx_vel_m1_begin_frame(void *rawdev_p, void *expected_rt0_p,
                            int enable_m1, int include_stage_dyn,
                            int include_nozwrite, int skip_static,
                            const float cam_eye[3], float max_dist)
{
    IDirect3DDevice9 *dev = (IDirect3DDevice9 *)rawdev_p;
    UINT s;

    g_m1_draw_count      = 0u;
    g_stat_recorded      = 0u;
    g_stat_skipped_same  = 0u;
    g_stat_skipped_dist  = 0u;
    g_stat_stage_dyn     = 0u;
    g_stat_new_obj       = 0u;
    g_stat_overflows     = 0u;
    g_m1_in_dyn_pass     = 0u;
    g_m1_entry_is_stage  = 0u;
    g_m1_cur_slot        = 0u;
    g_m1_opt_nozwrite    = include_nozwrite ? 1 : 0;
    g_m1_opt_skip_static = skip_static ? 1 : 0;
    if (cam_eye && max_dist > 0.0f) {
        g_m1_cam_eye[0] = cam_eye[0];
        g_m1_cam_eye[1] = cam_eye[1];
        g_m1_cam_eye[2] = cam_eye[2];
        g_m1_max_dist2  = max_dist * max_dist;
    } else {
        g_m1_max_dist2  = 0.0f;
    }

    if (!enable_m1 || !dev || !g_installed || !g_mem || !d3d_hub_is_active()) {
        g_m1_in_scene = 0;
        return;
    }

    /* Advance current bank O(1) — zero memset on normal frames */
    g_cur_bank ^= 1u;
    g_hist_gen[g_cur_bank]++;
    if (g_hist_gen[g_cur_bank] == 0u) {
        memset(g_mem->hist_tbl[g_cur_bank], 0, sizeof(g_mem->hist_tbl[g_cur_bank]));
        g_hist_gen[g_cur_bank] = 1u;
    }
    g_hist_arena_used[g_cur_bank] = 0u;
    g_hist_entries[g_cur_bank]    = 0u;

    /* Seed initial tracked state from device so first draw is always valid */
    g_m1_expected_rt0 = (IDirect3DSurface9 *)expected_rt0_p;
    g_trk_rt0         = (IDirect3DSurface9 *)expected_rt0_p;
    g_trk_vs          = NULL;
    g_trk_vdecl       = NULL;
    g_trk_ib          = NULL;
    g_trk_tex0        = NULL;
    for (s = 0u; s < M1_MAX_STREAMS; ++s) {
        g_trk_stream[s].vb     = NULL;
        g_trk_stream[s].offset = 0u;
        g_trk_stream[s].stride = 0u;
    }
    dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE,    &g_trk_zwrite);
    dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHATESTENABLE, &g_trk_alphatest);
    dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHAFUNC,       &g_trk_alphafunc);
    dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHAREF,        &g_trk_alpharef);
    dev->lpVtbl->GetRenderState(dev, D3DRS_CULLMODE,        &g_trk_cullmode);
    g_trk_vscb[0] = g_trk_vscb[1] = g_trk_vscb[2] = g_trk_vscb[3] = 0;
    g_trk_ml2w_end_c4 = 96u;

    m1_refresh_stage_arenas(include_stage_dyn);
    g_m1_in_scene = 1;
    d3d_hub_set_active_tracker(&g_m1_hub_tracker);
}

void gfx_vel_m1_end_record(void)
{
    g_m1_in_scene       = 0;
    g_m1_in_dyn_pass    = 0u;
    g_m1_entry_is_stage = 0u;
    g_m1_cur_slot       = 0u;
    if (d3d_hub_is_active() && !g_sr_mipbias_active)
        d3d_hub_set_active_tracker(NULL);
}

static inline void m1_transpose4x4(float dst[16], const float src[16])
{
    int r, c;
    for (r = 0; r < 4; ++r)
        for (c = 0; c < 4; ++c)
            dst[c * 4 + r] = src[r * 4 + c];
}

int gfx_vel_m1_replay(void *rawdev_p,
                      void *mv_dyn_surf_p,
                      void *ds_surf_p,
                      int w, int h,
                      int reset_flag,
                      float depth_bias,
                      const float jit_vp[16],
                      const float unjit_vp[16],
                      const float prev_unjit_vp[16],
                      gfx_vel_m1_stats_t *out_stats)
{
    IDirect3DDevice9  *dev         = (IDirect3DDevice9 *)rawdev_p;
    IDirect3DSurface9 *mv_dyn_surf = (IDirect3DSurface9 *)mv_dyn_surf_p;
    IDirect3DSurface9 *ds_surf     = (IDirect3DSurface9 *)ds_surf_p;
    const d3d_hub_orig_t *o        = d3d_hub_orig();
    LARGE_INTEGER t0, t1;
    uint32_t n_draws = g_m1_draw_count;
    uint32_t i, n_replayed = 0u, n_skin = 0u, n_rigid = 0u, n_cloth = 0u;

    if (out_stats) {
        memset(out_stats, 0, sizeof(*out_stats));
        out_stats->draws_recorded     = g_stat_recorded;
        out_stats->draws_skipped_same = g_stat_skipped_same;
        out_stats->draws_skipped_dist = g_stat_skipped_dist;
        out_stats->draws_stage_dyn    = g_stat_stage_dyn;
        out_stats->draws_new_obj      = g_stat_new_obj;
        out_stats->hist_entries       = g_hist_entries[g_cur_bank];
        out_stats->arena_vec4_used    = g_hist_arena_used[g_cur_bank];
        out_stats->overflows          = g_stat_overflows;
    }

    /* Mark cur_bank as valid prev_bank for NEXT render frame (even if reset skips replay) */
    g_prev_bank_valid = 1u;
    g_m1_draw_count   = 0u;

    if (!dev || !mv_dyn_surf || !ds_surf || !g_mem || !o ||
        !o->SetRT || !o->SetRS || !o->SetTex || !o->SetVDecl || !o->SetVS ||
        !o->SetPS || !o->SetVSCF || !o->SetVSCB || !o->SetStream || !o->SetIdx || !o->DrawIP ||
        !g_vel_vs_rigid || !g_vel_vs_skin || !g_vel_vs_cloth ||
        !g_vel_ps_opaque || !g_vel_ps_alpha)
        return 0;

    if (reset_flag)
        return 0;

    QueryPerformanceCounter(&t0);
    g_m1_replaying = 1;

    if (n_draws == 0u) {
        g_m1_replaying = 0;
        QueryPerformanceCounter(&t1);
        if (out_stats && g_m1_qpc_freq.QuadPart > 0) {
            out_stats->rec_us =
                (uint32_t)(((t1.QuadPart - t0.QuadPart) * 1000000LL) / g_m1_qpc_freq.QuadPart);
        }
        return 0; /* 0 dynamic pixels -> host CS skips T_mv_dyn read completely */
    }

    {
        IDirect3DSurface9           *saved_rt0   = NULL;
        IDirect3DSurface9           *saved_ds    = NULL;
        D3DVIEWPORT9                 saved_vp, pass_vp;
        IDirect3DVertexShader9      *saved_vs    = NULL;
        IDirect3DPixelShader9       *saved_ps    = NULL;
        IDirect3DVertexDeclaration9 *saved_vdecl = NULL;
        DWORD                        saved_fvf   = 0u;
        IDirect3DIndexBuffer9       *saved_ib    = NULL;
        IDirect3DVertexBuffer9      *saved_vb[M1_MAX_STREAMS];
        UINT                         saved_vb_off[M1_MAX_STREAMS];
        UINT                         saved_vb_stride[M1_MAX_STREAMS];
        IDirect3DBaseTexture9       *saved_tex0  = NULL;
        DWORD saved_zen = 0, saved_zwr = 0, saved_zfn = 0, saved_at = 0, saved_ab = 0;
        DWORD saved_cull = 0, saved_sten = 0, saved_cw = 0, saved_scis = 0, saved_srgbw = 0;
        DWORD saved_dbias = 0, saved_sbias = 0;
        BOOL  saved_b01[2] = { 0, 0 };
        float saved_ps_c0[4] = { 0, 0, 0, 0 };
        float mat_jit[16], mat_unjit[16], mat_prev[16];
        float ps_c0[4];
        DWORD bias_dw;
        UINT s;

        /* State-change coalescing caches during replay */
        uint8_t cur_kind = 0xFFu;
        uint8_t cur_at   = 0xFFu;
        uint8_t cur_aref = 0xFFu;
        uint8_t cur_cull = 0xFFu;
        uint8_t cur_b0   = 0xFFu;
        uint8_t cur_b1   = 0xFFu;
        float   cur_bmat = -999.0f;
        IDirect3DVertexDeclaration9 *cur_vdecl = (IDirect3DVertexDeclaration9 *)(uintptr_t)1u;
        IDirect3DIndexBuffer9       *cur_ib    = (IDirect3DIndexBuffer9 *)(uintptr_t)1u;
        IDirect3DBaseTexture9       *cur_tex0  = (IDirect3DBaseTexture9 *)(uintptr_t)1u;
        IDirect3DVertexBuffer9      *cur_vb[M1_MAX_STREAMS];
        UINT                         cur_vbo[M1_MAX_STREAMS];
        UINT                         cur_vbs[M1_MAX_STREAMS];
        const float                 *last_ml2w_cur      = NULL;
        const float                 *last_ml2w_prev     = NULL;
        uint8_t                      last_ml2w_cur_cnt  = 0u;
        uint8_t                      last_ml2w_prev_cnt = 0u;
        uint32_t                     prev_bank = g_cur_bank ^ 1u;

        /* O(N) counting bucket sort by (kind, alpha_test) for minimum VS/PS switches */
        uint32_t bkt_cnt[6] = { 0, 0, 0, 0, 0, 0 };
        uint32_t bkt_off[6];
        uint32_t bkt, total = 0u;
        for (i = 0u; i < n_draws; ++i) {
            uint32_t k = g_mem->draws[i].kind;
            if (k >= 1u && k <= 3u)
                bkt_cnt[((k - 1u) << 1) | (g_mem->draws[i].alpha_test & 1u)]++;
        }
        for (bkt = 0u; bkt < 6u; ++bkt) {
            bkt_off[bkt] = total;
            total += bkt_cnt[bkt];
        }
        for (i = 0u; i < n_draws; ++i) {
            uint32_t k = g_mem->draws[i].kind;
            if (k >= 1u && k <= 3u) {
                uint32_t b = ((k - 1u) << 1) | (g_mem->draws[i].alpha_test & 1u);
                g_mem->sort_ptrs[bkt_off[b]++] = &g_mem->draws[i];
            }
        }
        n_draws = total;

        dev->lpVtbl->GetRenderTarget(dev, 0u, &saved_rt0);
        dev->lpVtbl->GetDepthStencilSurface(dev, &saved_ds);
        memset(&saved_vp, 0, sizeof(saved_vp));
        dev->lpVtbl->GetViewport(dev, &saved_vp);
        dev->lpVtbl->GetVertexShader(dev, &saved_vs);
        dev->lpVtbl->GetPixelShader(dev, &saved_ps);
        dev->lpVtbl->GetVertexDeclaration(dev, &saved_vdecl);
        if (!saved_vdecl) dev->lpVtbl->GetFVF(dev, &saved_fvf);
        dev->lpVtbl->GetIndices(dev, &saved_ib);
        for (s = 0u; s < M1_MAX_STREAMS; ++s) {
            saved_vb[s] = NULL; saved_vb_off[s] = 0u; saved_vb_stride[s] = 0u;
            dev->lpVtbl->GetStreamSource(dev, s, &saved_vb[s], &saved_vb_off[s], &saved_vb_stride[s]);
            cur_vb[s]  = (IDirect3DVertexBuffer9 *)(uintptr_t)1u;
            cur_vbo[s] = 0xFFFFFFFFu;
            cur_vbs[s] = 0xFFFFFFFFu;
        }
        dev->lpVtbl->GetTexture(dev, 0u, &saved_tex0);
        dev->lpVtbl->GetVertexShaderConstantB(dev, 0u, saved_b01, 2u);
        dev->lpVtbl->GetPixelShaderConstantF(dev, 0u, saved_ps_c0, 1u);

        dev->lpVtbl->GetRenderState(dev, D3DRS_ZENABLE,            &saved_zen);
        dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE,       &saved_zwr);
        dev->lpVtbl->GetRenderState(dev, D3DRS_ZFUNC,              &saved_zfn);
        dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHATESTENABLE,    &saved_at);
        dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE,   &saved_ab);
        dev->lpVtbl->GetRenderState(dev, D3DRS_CULLMODE,           &saved_cull);
        dev->lpVtbl->GetRenderState(dev, D3DRS_STENCILENABLE,      &saved_sten);
        dev->lpVtbl->GetRenderState(dev, D3DRS_COLORWRITEENABLE,   &saved_cw);
        dev->lpVtbl->GetRenderState(dev, D3DRS_SCISSORTESTENABLE,  &saved_scis);
        dev->lpVtbl->GetRenderState(dev, D3DRS_SRGBWRITEENABLE,    &saved_srgbw);
        dev->lpVtbl->GetRenderState(dev, D3DRS_DEPTHBIAS,          &saved_dbias);
        dev->lpVtbl->GetRenderState(dev, D3DRS_SLOPESCALEDEPTHBIAS,&saved_sbias);

        o->SetRT(dev, 0u, mv_dyn_surf);
        dev->lpVtbl->SetDepthStencilSurface(dev, ds_surf);

        pass_vp.X = 0u; pass_vp.Y = 0u;
        pass_vp.Width = (DWORD)w; pass_vp.Height = (DWORD)h;
        pass_vp.MinZ = 0.0f; pass_vp.MaxZ = 1.0f;
        dev->lpVtbl->SetViewport(dev, &pass_vp);

        /* Clear color target to (0,0,0,0): z=0 signals M0 fallback to host CS */
        dev->lpVtbl->Clear(dev, 0u, NULL, D3DCLEAR_TARGET, 0x00000000u, 1.0f, 0u);

        memcpy(&bias_dw, &depth_bias, sizeof(bias_dw));
        o->SetRS(dev, D3DRS_ZENABLE,             D3DZB_TRUE);
        o->SetRS(dev, D3DRS_ZWRITEENABLE,        0u);
        o->SetRS(dev, D3DRS_ZFUNC,               D3DCMP_LESSEQUAL);
        o->SetRS(dev, D3DRS_ALPHATESTENABLE,     0u);
        o->SetRS(dev, D3DRS_ALPHABLENDENABLE,    0u);
        o->SetRS(dev, D3DRS_STENCILENABLE,       0u);
        o->SetRS(dev, D3DRS_COLORWRITEENABLE,    0x0Fu);
        o->SetRS(dev, D3DRS_SCISSORTESTENABLE,   0u);
        o->SetRS(dev, D3DRS_SRGBWRITEENABLE,     0u);
        o->SetRS(dev, D3DRS_DEPTHBIAS,           bias_dw);
        o->SetRS(dev, D3DRS_SLOPESCALEDEPTHBIAS, 0u);

        m1_transpose4x4(mat_jit,   jit_vp);
        m1_transpose4x4(mat_unjit, unjit_vp);
        m1_transpose4x4(mat_prev,  prev_unjit_vp);
        o->SetVSCF(dev,   0u, mat_jit,   4u);
        o->SetVSCF(dev, 144u, mat_unjit, 4u);
        o->SetVSCF(dev, 148u, mat_prev,  4u);

        ps_c0[0] =  0.5f * (float)w;
        ps_c0[1] = -0.5f * (float)h;
        ps_c0[2] =  0.0f;
        ps_c0[3] =  0.0f;
        if (o->SetPSCF) o->SetPSCF(dev, 0u, ps_c0, 1u);
        else            dev->lpVtbl->SetPixelShaderConstantF(dev, 0u, ps_c0, 1u);

        for (i = 0u; i < n_draws; ++i) {
            const m1_draw_rec_t *d = g_mem->sort_ptrs[i];
            const float *cur_data  = &g_mem->hist_arena[g_cur_bank][d->cur_off * 4u];
            const float *prev_data = d->prev_is_cur
                                   ? cur_data
                                   : &g_mem->hist_arena[prev_bank][d->prev_off * 4u];

            if (d->kind != cur_kind) {
                cur_kind = d->kind;
                if (cur_kind == M1_VSKIND_SKIN)       o->SetVS(dev, g_vel_vs_skin);
                else if (cur_kind == M1_VSKIND_RIGID) o->SetVS(dev, g_vel_vs_rigid);
                else                                  o->SetVS(dev, g_vel_vs_cloth);
            }
            if (d->alpha_test != cur_at) {
                cur_at = d->alpha_test;
                o->SetPS(dev, cur_at ? g_vel_ps_alpha : g_vel_ps_opaque);
            }
            if (d->alpha_test) {
                if (d->alpha_ref != cur_aref) {
                    cur_aref = d->alpha_ref;
                    ps_c0[2] = (float)cur_aref * (1.0f / 255.0f);
                    if (o->SetPSCF) o->SetPSCF(dev, 0u, ps_c0, 1u);
                    else            dev->lpVtbl->SetPixelShaderConstantF(dev, 0u, ps_c0, 1u);
                }
                if (d->tex0 != cur_tex0) {
                    cur_tex0 = d->tex0;
                    o->SetTex(dev, 0u, cur_tex0);
                }
            }
            if (d->cull_mode != cur_cull) {
                cur_cull = d->cull_mode;
                o->SetRS(dev, D3DRS_CULLMODE, (DWORD)cur_cull);
            }
            if (d->kind != M1_VSKIND_RIGID && (d->b0 != cur_b0 || d->b1 != cur_b1)) {
                BOOL bv[2];
                cur_b0 = d->b0; cur_b1 = d->b1;
                bv[0] = cur_b0 ? TRUE : FALSE;
                bv[1] = cur_b1 ? TRUE : FALSE;
                o->SetVSCB(dev, 0u, bv, 2u);
            }
            if (d->kind == M1_VSKIND_SKIN && d->bmatidx != cur_bmat) {
                float sf[4];
                cur_bmat = d->bmatidx;
                sf[0] = cur_bmat; sf[1] = 0.0f; sf[2] = 0.0f; sf[3] = 0.0f;
                o->SetVSCF(dev, 100u, sf, 1u);
            }

            if (!last_ml2w_cur || last_ml2w_cur_cnt < d->ml2w_cnt ||
                memcmp(last_ml2w_cur, cur_data, (size_t)d->ml2w_cnt * 16u) != 0) {
                o->SetVSCF(dev, 4u, cur_data, (UINT)d->ml2w_cnt);
                last_ml2w_cur     = cur_data;
                last_ml2w_cur_cnt = d->ml2w_cnt;
            }
            if (!last_ml2w_prev || last_ml2w_prev_cnt < d->ml2w_cnt ||
                memcmp(last_ml2w_prev, prev_data, (size_t)d->ml2w_cnt * 16u) != 0) {
                o->SetVSCF(dev, 152u, prev_data, (UINT)d->ml2w_cnt);
                last_ml2w_prev     = prev_data;
                last_ml2w_prev_cnt = d->ml2w_cnt;
            }
            if (d->kind == M1_VSKIND_CLOTH && d->vctrl_cnt > 0u) {
                o->SetVSCF(dev, 104u, cur_data  + d->ml2w_cnt * 4u, (UINT)d->vctrl_cnt);
                o->SetVSCF(dev, 176u, prev_data + d->ml2w_cnt * 4u, (UINT)d->vctrl_cnt);
            }

            if (d->vdecl != cur_vdecl) {
                cur_vdecl = d->vdecl;
                o->SetVDecl(dev, cur_vdecl);
            }
            if (d->ib != cur_ib) {
                cur_ib = d->ib;
                o->SetIdx(dev, cur_ib);
            }
            for (s = 0u; s < (UINT)d->num_streams; ++s) {
                if (d->vb[s] != cur_vb[s] || d->vb_off[s] != cur_vbo[s] || d->vb_stride[s] != cur_vbs[s]) {
                    cur_vb[s]  = d->vb[s];
                    cur_vbo[s] = d->vb_off[s];
                    cur_vbs[s] = d->vb_stride[s];
                    o->SetStream(dev, s, cur_vb[s], cur_vbo[s], cur_vbs[s]);
                }
            }

            o->DrawIP(dev, (DWORD)d->prim_type, d->base_vtx, d->min_vtx, d->num_vtx, d->start_idx, d->prim_cnt);
            n_replayed++;
            if (d->kind == M1_VSKIND_SKIN)       n_skin++;
            else if (d->kind == M1_VSKIND_RIGID) n_rigid++;
            else                                 n_cloth++;
        }

        /* Restore D3D9 state cleanly */
        o->SetTex(dev, 0u, saved_tex0);
        o->SetVSCB(dev, 0u, saved_b01, 2u);
        if (o->SetPSCF) o->SetPSCF(dev, 0u, saved_ps_c0, 1u);
        else            dev->lpVtbl->SetPixelShaderConstantF(dev, 0u, saved_ps_c0, 1u);
        o->SetVS(dev, saved_vs);
        o->SetPS(dev, saved_ps);
        d3d_hub_invalidate_hw_shaders(0);
        if (saved_vdecl)
            o->SetVDecl(dev, saved_vdecl);
        else if (saved_fvf)
            dev->lpVtbl->SetFVF(dev, saved_fvf);
        o->SetIdx(dev, saved_ib);
        for (s = 0u; s < M1_MAX_STREAMS; ++s)
            o->SetStream(dev, s, saved_vb[s], saved_vb_off[s], saved_vb_stride[s]);

        o->SetRS(dev, D3DRS_ZENABLE,             saved_zen);
        o->SetRS(dev, D3DRS_ZWRITEENABLE,        saved_zwr);
        o->SetRS(dev, D3DRS_ZFUNC,               saved_zfn);
        o->SetRS(dev, D3DRS_ALPHATESTENABLE,     saved_at);
        o->SetRS(dev, D3DRS_ALPHABLENDENABLE,    saved_ab);
        o->SetRS(dev, D3DRS_CULLMODE,            saved_cull);
        o->SetRS(dev, D3DRS_STENCILENABLE,       saved_sten);
        o->SetRS(dev, D3DRS_COLORWRITEENABLE,    saved_cw);
        o->SetRS(dev, D3DRS_SCISSORTESTENABLE,   saved_scis);
        o->SetRS(dev, D3DRS_SRGBWRITEENABLE,     saved_srgbw);
        o->SetRS(dev, D3DRS_DEPTHBIAS,           saved_dbias);
        o->SetRS(dev, D3DRS_SLOPESCALEDEPTHBIAS, saved_sbias);

        o->SetRT(dev, 0u, saved_rt0);
        dev->lpVtbl->SetDepthStencilSurface(dev, saved_ds);
        dev->lpVtbl->SetViewport(dev, &saved_vp);

        m1_safe_release((void **)&saved_rt0);
        m1_safe_release((void **)&saved_ds);
        m1_safe_release((void **)&saved_vs);
        m1_safe_release((void **)&saved_ps);
        m1_safe_release((void **)&saved_vdecl);
        m1_safe_release((void **)&saved_ib);
        for (s = 0u; s < M1_MAX_STREAMS; ++s)
            m1_safe_release((void **)&saved_vb[s]);
        m1_safe_release((void **)&saved_tex0);
    }

    g_m1_replaying = 0;
    QueryPerformanceCounter(&t1);

    if (out_stats) {
        out_stats->draws_replayed = n_replayed;
        out_stats->draws_skin     = n_skin;
        out_stats->draws_rigid    = n_rigid;
        out_stats->draws_cloth    = n_cloth;
        if (g_m1_qpc_freq.QuadPart > 0) {
            out_stats->rec_us =
                (uint32_t)(((t1.QuadPart - t0.QuadPart) * 1000000LL) / g_m1_qpc_freq.QuadPart);
        }
    }
    return (n_replayed > 0u) ? 1 : 0;
}

/* ---- Install & Shutdown ---- */

typedef struct m1_saved_patch_s {
    uintptr_t va;
    uint8_t   orig[16];
    uint8_t   len;
} m1_saved_patch_t;

static void m1_restore_text(const m1_saved_patch_t *saved, int count)
{
    int i;
    for (i = count - 1; i >= 0; --i) {
        DWORD oldp = 0;
        void *p = (void *)saved[i].va;
        if (VirtualProtect(p, (SIZE_T)saved[i].len, PAGE_EXECUTE_READWRITE, &oldp)) {
            memcpy(p, saved[i].orig, (size_t)saved[i].len);
            FlushInstructionCache(GetCurrentProcess(), p, (SIZE_T)saved[i].len);
            VirtualProtect(p, (SIZE_T)saved[i].len, oldp, &oldp);
        }
    }
}

int gfx_vel_m1_can_install(void)
{
    if (!d3d_hub_is_active())
        return 0;
    if (!g_va.gfx.va_m1_coord3_call || !g_va.gfx.fn_m1_coord3 ||
        !g_va.gfx.va_m1_coord1_call || !g_va.gfx.fn_m1_coord1 ||
        !g_va.gfx.fn_prim_apply_cloth || !g_va.gfx.fn_prim_apply_norm)
        return 0;
    return 1;
}

int gfx_vel_m1_install(void)
{
    uint32_t mark;
    d3d_hub_shader_sub_t sh;
    m1_saved_patch_t saved[4];
    int n_saved = 0;

    if (g_installed)
        return 1;

    if (!gfx_vel_m1_can_install()) {
        SM5_LOGW("vel_m1", "Incomplete VA profile or inactive d3d_hub -> skipping M1 velocity pass");
        return 0;
    }

    /* Atomic pre-check of all 4 sites before allocating or patching */
    if (!sm5_hook_verify_rel32_target(g_va.gfx.va_m1_coord3_call, 0xE8u, g_va.gfx.fn_m1_coord3) ||
        !sm5_hook_verify_rel32_target(g_va.gfx.va_m1_coord1_call, 0xE8u, g_va.gfx.fn_m1_coord1) ||
        !sm5_hook_verify_masked(g_va.gfx.fn_prim_apply_cloth, k_exp_apply_cloth, NULL, 6) ||
        !sm5_hook_verify_masked(g_va.gfx.fn_prim_apply_norm,  k_exp_apply_norm,  NULL, 5)) {
        SM5_LOGE("vel_m1", "Pre-check failed -> 0 velocity_m1 hooks installed");
        return 0;
    }

    g_mem = (m1_work_mem_t *)VirtualAlloc(NULL, sizeof(m1_work_mem_t),
                                          MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_mem) {
        SM5_LOGE("vel_m1", "VirtualAlloc(%u B) failed", (unsigned)sizeof(m1_work_mem_t));
        return 0;
    }

    QueryPerformanceFrequency(&g_m1_qpc_freq);
    g_m1_fn_coord3 = g_va.gfx.fn_m1_coord3;
    g_m1_fn_coord1 = g_va.gfx.fn_m1_coord1;

    /* Snapshot original .text bytes so any partial failure restores exact bytes */
    saved[0].va = g_va.gfx.va_m1_coord3_call;   saved[0].len = 5; memcpy(saved[0].orig, (const void *)saved[0].va, 5);
    saved[1].va = g_va.gfx.va_m1_coord1_call;   saved[1].len = 5; memcpy(saved[1].orig, (const void *)saved[1].va, 5);
    saved[2].va = g_va.gfx.fn_prim_apply_cloth; saved[2].len = 6; memcpy(saved[2].orig, (const void *)saved[2].va, 6);
    saved[3].va = g_va.gfx.fn_prim_apply_norm;  saved[3].len = 5; memcpy(saved[3].orig, (const void *)saved[3].va, 5);

    mark = sm5_hook_region_mark();
    if (sm5_hook_patch_rel_call(g_va.gfx.va_m1_coord3_call, (void *)stub_m1_coord3,
                                g_va.gfx.fn_m1_coord3, &g_m1_fn_coord3, "vel_m1.coord3")) {
        n_saved = 1;
        if (sm5_hook_patch_rel_call(g_va.gfx.va_m1_coord1_call, (void *)stub_m1_coord1,
                                    g_va.gfx.fn_m1_coord1, &g_m1_fn_coord1, "vel_m1.coord1")) {
            n_saved = 2;
            if (sm5_hook_install_detour(g_va.gfx.fn_prim_apply_cloth, k_exp_apply_cloth, NULL, 6,
                                        (void *)stub_m1_apply_cloth, &g_m1_tramp_cloth, "vel_m1.apply_cloth")) {
                n_saved = 3;
                if (sm5_hook_install_detour(g_va.gfx.fn_prim_apply_norm, k_exp_apply_norm, NULL, 5,
                                            (void *)stub_m1_apply_norm, &g_m1_tramp_norm, "vel_m1.apply_norm")) {
                    n_saved = 4;
                }
            }
        }
    }
    if (n_saved != 4) {
        m1_restore_text(saved, n_saved);
        sm5_hook_rollback_regions(mark);
        VirtualFree(g_mem, 0, MEM_RELEASE);
        g_mem = NULL;
        SM5_LOGE("vel_m1", "Hook install failed at step %d -> restored .text & rolled back cleanly", n_saved);
        return 0;
    }

    memset(&sh, 0, sizeof(sh));
    sh.name          = "velocity_m1";
    sh.want_slots    = D3D_SLOT_CREATE_VS;
    sh.on_vs_created = m1_hub_on_vs_created;
    d3d_hub_reg_shader(&sh);
    d3d_hub_reg_tracker(&g_m1_hub_tracker);

    g_installed = 1;
    SM5_LOGI("vel_m1", "ACTIVE (4 pure-GPR hooks + d3d_hub tracker, arena=%.1f MiB)",
             (double)sizeof(m1_work_mem_t) / (1024.0 * 1024.0));
    return 1;
}

void gfx_vel_m1_shutdown(int proc_term)
{
    if (!g_installed)
        return;
    if (!proc_term) {
        gfx_vel_m1_release_device(1);
        if (g_mem) {
            VirtualFree(g_mem, 0, MEM_RELEASE);
            g_mem = NULL;
        }
        g_installed = 0;
    }
}
