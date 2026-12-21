/* ============================================================================
 * tree_billboard.c - B97: Tree Billboard Z-Push (Offline VS) & 3D AABB Rescue
 *
 * Improvements over legacy _gfxmod/b97_tree.c:
 *   - 100% offline precompiled vs_2_0 bytecode (zero d3dx9_36.dll dependency)
 *   - 4GB LAA safe (sm5_is_valid_ptr everywhere; zero < 0x7FFF0000u checks)
 *   - Zero hardcoded VAs (all VAs via g_va.gfx.*)
 *   - Trampoline allocated in shared sm5_hook arena (no per-hook VirtualAlloc)
 *   - Zero hot-path log spam; telemetry exposed via SM5_PARAM_INT read-only
 *
 * IDA XMM liveness audit:
 *   RG_PrimSet_SubmitEntryPrimSets_R80 (0x665500): 0 live XMM locally or in
 *   callers -> 0 XMM save overhead.
 * ============================================================================ */
#include "tree_billboard.h"
#include "near_grass.h"
#include "slot_pools.h"
#include "d3d_hub.h"
#include "sm5_hook.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"
#include "compiled/tree_stdb0_vs_shader.h"

#include <math.h>
#include <string.h>

#define B97_STDB0_VS_CRC     0xAF433FB7u
#define B97_VS_REG_PUSH      210u
#define B97_VB_VT_LOCK       11u
#define B97_VB_VT_UNLOCK     12u
#define B97_D3DLOCK_READONLY 0x00000010u

#define B97_MAX_VS_HANDLES   64
#define B97_MODEL_CACHE_SZ   256u
#define B97_MODEL_CACHE_MASK (B97_MODEL_CACHE_SZ - 1u)

typedef HRESULT (__stdcall *b97_vb_lock_t)(
    void *vb, UINT OffsetToLock, UINT SizeToLock, void **ppbData, DWORD Flags);
typedef HRESULT (__stdcall *b97_vb_unlock_t)(void *vb);

/* ---- Configurable Parameters ([Scene]) ---- */
static float g_tree_bg_push   = 700.0f;
static float g_tree_bg_rad    = 420.0f;
static int   g_tree_bg_hide   = 0;
static int   g_tree_cull_fix  = 1;

/* Read-only telemetry */
static int g_stat_vs_replaced = 0;
static int g_stat_bg_models   = 0;
static int g_stat_fine_models = 0;
static int g_stat_c210_pushes = 0;
static int g_stat_g2_rescue   = 0;
static int g_stat_g3_rescue   = 0;
static int g_stat_g3_uncull   = 0;

static const sm5_param_t k_tree_bb_params[] = {
    {
        .section = "Scene", .key = "TreeBgDepthPush", .env_alias = "SM5GFX_TREE_BG_PUSH",
        .label = "Backdrop Forest Depth Push",
        .tooltip = "Push giant backdrop forest-wall billboards deeper along CamForward (0=off, default 700)",
        .type = SM5_PARAM_FLOAT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_NONE,
        .value_ptr = &g_tree_bg_push, .def_val = 700.0, .min_val = 0.0, .max_val = 5000.0, .step = 50.0
    },
    {
        .section = "Scene", .key = "TreeBgMinRadius", .env_alias = "SM5GFX_TREE_BG_RAD",
        .label = "Backdrop Wall Card Radius",
        .tooltip = "Minimum billboard half-width (world units) classified as giant backdrop wall (default 420)",
        .type = SM5_PARAM_FLOAT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_tree_bg_rad, .def_val = 420.0, .min_val = 100.0, .max_val = 2000.0, .step = 20.0
    },
    {
        .section = "Scene", .key = "TreeBgHide", .env_alias = "SM5GFX_TREE_BG_HIDE",
        .label = "Hide Backdrop Forest Walls",
        .tooltip = "Diagnostic toggle: skip drawing giant backdrop forest-wall billboards",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_tree_bg_hide, .def_val = 0, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Scene", .key = "TreeCullFix", .env_alias = "SM5GFX_TREE_CULL_FIX",
        .label = "3D AABB Tree Frustum Rescue",
        .tooltip = "Rescue foliage/trees from near/edge frustum culling pop-in using padded 3D world AABB",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_NONE,
        .value_ptr = &g_tree_cull_fix, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Scene", .key = "StatTreeBgModels",
        .label = "Classified Backdrop Walls", .tooltip = "Distinct giant backdrop forest-wall models detected",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_READONLY | SM5_PF_NO_SAVE,
        .value_ptr = &g_stat_bg_models, .def_val = 0, .min_val = 0, .max_val = 2147483647, .step = 1
    },
    {
        .section = "Scene", .key = "StatTreeCullRescues",
        .label = "Tree Frustum Rescues", .tooltip = "Foliage/tree objects rescued on Gate 3 frustum miss",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_READONLY | SM5_PF_NO_SAVE,
        .value_ptr = &g_stat_g3_rescue, .def_val = 0, .min_val = 0, .max_val = 2147483647, .step = 1
    }
};

void gfx_tree_bb_register_params(void)
{
    sm5_param_register_list(k_tree_bb_params, SM5_ARRAY_LEN(k_tree_bb_params));
}

/* ---- Internal State ---- */
static int g_fix_a_armed = 0;
static int g_fix_b_armed = 0;

static void *g_bb_handles[B97_MAX_VS_HANDLES];
static int   g_bb_handle_count = 0;

static volatile uint8_t g_b97_vs_is_bb     __attribute__((used)) = 0;
static void            *g_b97_submit_tramp __attribute__((used)) = NULL;

static int   g_c210_valid = 0;
static void *g_c210_dev   = NULL;
static float g_c210_last  = 0.0f;

typedef struct b97_prim_cache_s {
    const void *p_model;
    const void *p_prim_set;
    float       max_bx;
    float       max_by;
    uint32_t    n_vb;
    uint32_t    nv;
    uint8_t     valid;
    uint8_t     used_fallback;
    uint8_t     _pad[2];
} b97_prim_cache_t;

static b97_prim_cache_t g_prim_cache[B97_MODEL_CACHE_SZ];
static const void      *g_prim_cache_scene = NULL;

static inline float tree_absf(float x) { return x < 0.0f ? -x : x; }

/* ---- d3d_hub Shader & Lifecycle Callbacks ---- */
static const DWORD *tree_hub_intercept_vs(DWORD crc, const DWORD *bc, DWORD len, int *out_tag)
{
    (void)bc;
    (void)len;
    if (!g_fix_a_armed || crc != B97_STDB0_VS_CRC)
        return NULL;
    if (out_tag)
        *out_tag = 1;
    return k_tree_stdb0_vs20_bytecode;
}

static void tree_hub_on_vs_created(void *handle, DWORD crc, const DWORD *orig_bc,
                                   DWORD orig_len, int replaced_tag)
{
    int i;
    (void)crc;
    (void)orig_bc;
    (void)orig_len;
    if (!handle)
        return;

    if (replaced_tag == 1) {
        for (i = 0; i < g_bb_handle_count; i++) {
            if (g_bb_handles[i] == handle)
                return;
        }
        if (g_bb_handle_count < B97_MAX_VS_HANDLES)
            g_bb_handles[g_bb_handle_count++] = handle;
        g_stat_vs_replaced++;
    } else {
        for (i = 0; i < g_bb_handle_count; i++) {
            if (g_bb_handles[i] == handle) {
                g_bb_handles[i] = g_bb_handles[--g_bb_handle_count];
                return;
            }
        }
    }
}

static void tree_hub_on_set_vs(void *rawdev, void *handle)
{
    int i;
    uint8_t is_bb = 0;
    if (handle && g_bb_handle_count > 0) {
        for (i = 0; i < g_bb_handle_count; i++) {
            if (g_bb_handles[i] == handle) {
                is_bb = 1;
                break;
            }
        }
    }
    if (is_bb && (!g_b97_vs_is_bb || g_c210_dev != rawdev))
        g_c210_valid = 0;
    g_b97_vs_is_bb = is_bb;
}

static void tree_hub_on_dev_created(void *ksg_dev, void *rawdev)
{
    (void)ksg_dev;
    (void)rawdev;
    g_bb_handle_count  = 0;
    g_b97_vs_is_bb     = 0;
    g_c210_valid       = 0;
    g_c210_dev         = NULL;
    memset(g_prim_cache, 0, sizeof(g_prim_cache));
    g_prim_cache_scene = NULL;
}

static void tree_hub_on_pre_reset(void *ksg_dev, int b_full)
{
    (void)ksg_dev;
    g_b97_vs_is_bb = 0;
    g_c210_valid   = 0;
    if (b_full) {
        g_bb_handle_count = 0;
        g_c210_dev        = NULL;
    }
}

static void tree_hub_on_post_reset(void *ksg_dev)
{
    (void)ksg_dev;
    /* D3D9 Reset clears VS constants (c210 -> 0) and bound VS while keeping rawdev */
    g_b97_vs_is_bb = 0;
    g_c210_valid   = 0;
}

/* ---- Fix A: Billboard PrimSet Classifier & Submit Hook ---- */
static void tree_classify_prim(b97_prim_cache_t *ent,
                               const uint8_t *p_prim_set,
                               const uint8_t *p_model)
{
    const uint8_t *vb_tbl, *decl_tbl, *slot_def, *vstream;
    uint32_t n_vb = 0u, grid_n, stream_idx, stride = 0u, bsz = 0u, nv = 0u;
    void *d3dvb = NULL;
    float max_bx = 0.0f, max_by = 0.0f;
    int got_vb = 0;

    ent->p_model       = p_model;
    ent->p_prim_set    = p_prim_set;
    ent->max_bx        = 0.0f;
    ent->max_by        = 0.0f;
    ent->n_vb          = 0u;
    ent->nv            = 0u;
    ent->used_fallback = 0u;
    ent->valid         = 1u;

    if (!sm5_is_valid_ptr(p_model) || !sm5_is_valid_ptr(p_prim_set))
        return;

    vb_tbl   = *(const uint8_t * const *)(p_model + 0x38u);
    decl_tbl = *(const uint8_t * const *)(p_model + 0x3Cu);
    if (!sm5_is_valid_ptr(vb_tbl) || !sm5_is_valid_ptr(decl_tbl))
        return;

    n_vb   = *(const uint32_t *)(vb_tbl + 0x00u);
    grid_n = *(const uint32_t *)(p_prim_set + 0x04u);
    if (n_vb == 0u || n_vb > 64u || grid_n > 256u)
        return;

    slot_def = *(const uint8_t * const *)(decl_tbl + 4u * grid_n + 4u);
    if (!sm5_is_valid_ptr(slot_def) || *(const int32_t *)(slot_def + 4u) <= 0)
        return;

    stream_idx = *(const uint32_t *)(slot_def + 8u);
    if (stream_idx >= n_vb)
        return;

    stride  = *(const uint32_t *)(vb_tbl + 8u * stream_idx + 4u);
    vstream = *(const uint8_t * const *)(vb_tbl + 8u * stream_idx + 8u);
    if (stride != 48u || !sm5_is_valid_ptr(vstream))
        return;

    d3dvb = *(void * const *)(vstream + 0x0Cu);
    bsz   = *(const uint32_t *)(vstream + 0x14u);
    nv    = bsz / 48u;
    ent->n_vb = n_vb;
    ent->nv   = nv;

    if (sm5_is_valid_ptr(d3dvb) && nv > 0u && nv <= 16384u && (bsz % 48u) == 0u) {
        void **vt = *(void ***)d3dvb;
        if (sm5_is_valid_ptr(vt)) {
            b97_vb_lock_t   fn_lock   = (b97_vb_lock_t)vt[B97_VB_VT_LOCK];
            b97_vb_unlock_t fn_unlock = (b97_vb_unlock_t)vt[B97_VB_VT_UNLOCK];
            void *p_data = NULL;
            if (sm5_is_valid_ptr((const void *)fn_lock) &&
                sm5_is_valid_ptr((const void *)fn_unlock) &&
                fn_lock(d3dvb, 0u, bsz, &p_data, B97_D3DLOCK_READONLY) == 0 && p_data) {
                const uint8_t *v = (const uint8_t *)p_data;
                uint32_t k;
                for (k = 0; k < nv; k++, v += 48) {
                    float bx = tree_absf(*(const float *)(v + 0x0Cu));
                    float by = tree_absf(*(const float *)(v + 0x10u));
                    if (isfinite(bx) && bx < 10000.0f && bx > max_bx) max_bx = bx;
                    if (isfinite(by) && by < 10000.0f && by > max_by) max_by = by;
                }
                fn_unlock(d3dvb);
                got_vb = 1;
            }
        }
    }

    if (!got_vb && n_vb == 1u && nv > 0u && nv <= 120u) {
        float dx = *(const float *)(p_model + 0x20u) - *(const float *)(p_model + 0x10u);
        float dz = *(const float *)(p_model + 0x28u) - *(const float *)(p_model + 0x18u);
        float span = (dx > dz) ? dx : dz;
        if (isfinite(span) && span >= 2200.0f) {
            max_bx = 750.0f;
            max_by = 600.0f;
            ent->used_fallback = 1u;
        }
    }

    ent->max_bx = max_bx;
    ent->max_by = max_by;
    if (n_vb == 1u && max_bx >= g_tree_bg_rad)
        g_stat_bg_models++;
    else
        g_stat_fine_models++;
}

static b97_prim_cache_t *tree_lookup_prim(const uint8_t *p_prim_set, const uint8_t *p_model)
{
    const void *cur_scene = g_va.gfx.dat_scene_ptr
                          ? *(const void * const *)g_va.gfx.dat_scene_ptr : NULL;
    uint32_t h, step;

    if (cur_scene != g_prim_cache_scene) {
        memset(g_prim_cache, 0, sizeof(g_prim_cache));
        g_prim_cache_scene = cur_scene;
    }

    h = (((uint32_t)(uintptr_t)p_prim_set >> 4) ^
         ((uint32_t)(uintptr_t)p_model >> 5)) & B97_MODEL_CACHE_MASK;

    for (step = 0; step < 16u; step++) {
        b97_prim_cache_t *ent = &g_prim_cache[(h + step) & B97_MODEL_CACHE_MASK];
        if (!ent->valid) {
            tree_classify_prim(ent, p_prim_set, p_model);
            return ent;
        }
        if (ent->p_prim_set == p_prim_set && ent->p_model == p_model)
            return ent;
    }

    tree_classify_prim(&g_prim_cache[h], p_prim_set, p_model);
    return &g_prim_cache[h];
}

static int __cdecl __attribute__((used, noinline, force_align_arg_pointer))
tree_on_submit_prim_c(const void *p_prim_set, const void *p_dx9_device, const void *p_model)
{
    b97_prim_cache_t *ent;
    int is_bg;
    float want_push;
    void *rawdev;

    if (!g_fix_a_armed || !g_b97_vs_is_bb)
        return 0;

    ent = tree_lookup_prim((const uint8_t *)p_prim_set, (const uint8_t *)p_model);
    is_bg = (ent->n_vb == 1u && ent->max_bx >= g_tree_bg_rad) ? 1 : 0;

    if (is_bg) {
        if (g_tree_bg_hide)
            return 1;
        want_push = g_tree_bg_push;
        if (want_push < 0.0f)    want_push = 0.0f;
        if (want_push > 5000.0f) want_push = 5000.0f;
    } else {
        want_push = 0.0f;
    }

    if (sm5_is_valid_ptr(p_dx9_device)) {
        rawdev = *(void * const *)((const uint8_t *)p_dx9_device + SM5_OFF_DX9DEV_ID3DDEV);
        if (sm5_is_valid_ptr(rawdev) &&
            (!g_c210_valid || g_c210_dev != rawdev || want_push != g_c210_last)) {
            void **vt = *(void ***)rawdev;
            if (sm5_is_valid_ptr(vt)) {
                /* Call through rawdev->vt[SetVSCF] so MSAA Z-Replay records c210 too */
                d3d_pfn_set_vscf_t fn_setvscf = (d3d_pfn_set_vscf_t)vt[D3D_VT_SET_VSCF];
                if (sm5_is_valid_ptr((const void *)fn_setvscf)) {
                    float v[4] = { want_push, 0.0f, 0.0f, 0.0f };
                    fn_setvscf(rawdev, B97_VS_REG_PUSH, v, 1u);
                    g_c210_valid = 1;
                    g_c210_dev   = rawdev;
                    g_c210_last  = want_push;
                    g_stat_c210_pushes++;
                }
            }
        }
    }
    return 0;
}

/* Fast path (non-STD-B0): 2 instructions, 0 spills, 0 XMM touched. */
static void __attribute__((naked)) stub_b97_submit_prim(void)
{
    __asm__ __volatile__(
        "cmp  byte ptr [%P[flag]], 0\n\t"
        "jz   1f\n\t"
        "pushad\n\t"
        "push dword ptr [esp+44]\n\t"
        "push dword ptr [esp+44]\n\t"
        "push dword ptr [esp+44]\n\t"
        "call %P[fn]\n\t"
        "add  esp, 12\n\t"
        "test eax, eax\n\t"
        "jnz  2f\n\t"
        "popad\n\t"
        "1:\n\t"
        "jmp  dword ptr [%P[tramp]]\n\t"
        "2:\n\t"
        "popad\n\t"
        "ret  12\n\t"
        : : [flag]"i"(&g_b97_vs_is_bb),
            [fn]"i"(tree_on_submit_prim_c),
            [tramp]"i"(&g_b97_submit_tramp)
    );
}

/* ---- Fix B: 3D World AABB + Foliage Billboard-Z Frustum Rescue ---- */
static int tree_obj_copl_info(const uint8_t *p_obj,
                              uint32_t *out_mk, uint32_t *out_has_sec, int *out_tier0)
{
    const uint8_t *copl, *tbl, *row;
    uint32_t mi, cnt;

    *out_mk      = 0u;
    *out_has_sec = 0u;
    *out_tier0   = 0;

    copl = g_va.gfx.dat_copl_ptr ? *(const uint8_t * const *)g_va.gfx.dat_copl_ptr : NULL;
    if (!sm5_is_valid_ptr(copl))
        return 0;
    cnt = *(const uint32_t *)(copl + 0x2Cu);
    tbl = *(const uint8_t * const *)(copl + 0x30u);
    mi  = *(const uint32_t *)(p_obj + 0x150u);
    if (!sm5_is_valid_ptr(tbl) || mi > cnt)
        return 0;

    row          = tbl + mi * 100u;
    *out_tier0   = *(const int32_t *)(row + 0x00u);
    *out_mk      = *(const uint32_t *)(row + 0x24u);
    *out_has_sec = *(const uint32_t *)(row + 0x50u);
    return 1;
}

static int tree_obj_has_renderable(const uint8_t *p_obj)
{
    void *const *zv = (void *const *)(p_obj + 0x140u);
    return (zv[0] != NULL || zv[1] != NULL || zv[2] != NULL) ? 1 : 0;
}

static int tree_obj_aabb_padded(const uint8_t *p_obj, int is_foliage,
                                float *cx, float *cy, float *cz,
                                float *hx, float *hy, float *hz)
{
    const float *bmin = (const float *)(p_obj + 0x60u);
    const float *bmax = (const float *)(p_obj + 0x70u);
    int i;

    for (i = 0; i < 3; i++) {
        if (!isfinite(bmin[i]) || !isfinite(bmax[i]) || bmin[i] > bmax[i])
            return 0;
    }
    *cx = 0.5f * (bmin[0] + bmax[0]);
    *cy = 0.5f * (bmin[1] + bmax[1]);
    *cz = 0.5f * (bmin[2] + bmax[2]);
    *hx = 0.5f * (bmax[0] - bmin[0]);
    *hy = 0.5f * (bmax[1] - bmin[1]);
    *hz = 0.5f * (bmax[2] - bmin[2]);

    if (is_foliage) {
        float span = (*hx > *hz) ? *hx : *hz;
        float pad  = span * 0.55f;
        if (span >= 100.0f && pad < 220.0f) pad = 220.0f;
        if (pad > 820.0f) pad = 820.0f;
        *hx += pad;
        *hz += pad;
        *hy += 120.0f;
    }
    return 1;
}

int gfx_tree_bb_cull_fix_active(void)
{
    return (g_fix_b_armed && g_tree_cull_fix) ? 1 : 0;
}

int gfx_tree_bb_gate2_rescue(const void *obj_p, const void *scene_p, uint32_t view)
{
    const uint8_t *p_obj   = (const uint8_t *)obj_p;
    const uint8_t *p_scene = (const uint8_t *)scene_p;
    const float *frust, *p4, *cam_eye;
    float dx, dy, dz, cap, cx, cy, cz, hx, hy, hz, d4, r4;
    uint32_t mk, has_sec;
    int tier0, is_foliage;

    if (!g_fix_b_armed || !g_tree_cull_fix || view > 1u)
        return 0;
    if (!sm5_is_valid_ptr(p_obj) || !sm5_is_valid_ptr(p_scene))
        return 0;
    if (!tree_obj_has_renderable(p_obj))
        return 0;

    cap = *(const float *)(p_scene + SM5_OFF_SCENE_DRAW_CAP);
    cam_eye = (const float *)(p_scene + SM5_OFF_SCENE_GRID + SM5_OFF_SCENE_GRID_EYE +
                              view * SM5_OFF_SCENE_GRID_CAM_STRIDE);
    dx = *(const float *)(p_obj + 0x80u) - cam_eye[0];
    dy = *(const float *)(p_obj + 0x84u) - cam_eye[1];
    dz = *(const float *)(p_obj + 0x88u) - cam_eye[2];
    if (dx * dx + dy * dy + dz * dz > cap * cap)
        return 0;

    frust = *(const float * const *)(p_scene + SM5_OFF_SCENE_FRUSTUM_PTR + view * 4u);
    if (!sm5_is_valid_ptr(frust))
        return 0;

    tree_obj_copl_info(p_obj, &mk, &has_sec, &tier0);
    is_foliage = (mk == 3u || has_sec != 0u) ? 1 : 0;
    if (!tree_obj_aabb_padded(p_obj, is_foliage, &cx, &cy, &cz, &hx, &hy, &hz))
        return 0;

    p4 = frust + 16;
    d4 = cx * p4[0] + cy * p4[1] + cz * p4[2] + p4[3];
    r4 = hx * tree_absf(p4[0]) + hy * tree_absf(p4[1]) + hz * tree_absf(p4[2]);
    if (d4 < -r4)
        return 0;

    g_stat_g2_rescue++;
    return 1;
}

int gfx_tree_bb_classify_rescue(uint32_t view, void *scene_p, void *obj_p,
                                const float *p_dist, uint32_t prev_cnt,
                                uint32_t after_cnt)
{
    uint8_t *p_scene = (uint8_t *)scene_p;
    uint8_t *p_obj   = (uint8_t *)obj_p;
    const float *frust;
    float dist, cap, cx, cy, cz, hx, hy, hz;
    uint32_t mk, has_sec;
    int tier0, is_foliage, p;

    if (!g_fix_b_armed || !g_tree_cull_fix || view > 1u)
        return 0;
    if (!sm5_is_valid_ptr(p_scene) || !sm5_is_valid_ptr(p_obj) || !p_dist)
        return 0;

    dist = *p_dist;
    cap  = *(const float *)(p_scene + SM5_OFF_SCENE_DRAW_CAP);
    if (!isfinite(dist) || dist > cap)
        return 0;
    if (!tree_obj_has_renderable(p_obj))
        return 0;

    tree_obj_copl_info(p_obj, &mk, &has_sec, &tier0);
    if (tier0 == 0 && dist < 2000.0f && !gfx_near_grass_is_active())
        return 0;

    frust = *(const float * const *)(p_scene + SM5_OFF_SCENE_FRUSTUM_PTR + view * 4u);
    if (!sm5_is_valid_ptr(frust))
        return 0;

    is_foliage = (mk == 3u || has_sec != 0u) ? 1 : 0;
    if (!tree_obj_aabb_padded(p_obj, is_foliage, &cx, &cy, &cz, &hx, &hy, &hz))
        return 0;

    for (p = 0; p < 5; p++) {
        const float *pl = frust + p * 4;
        float d = cx * pl[0] + cy * pl[1] + cz * pl[2] + pl[3];
        float r = hx * tree_absf(pl[0]) + hy * tree_absf(pl[1]) + hz * tree_absf(pl[2]);
        if (d < -r)
            return 0;
    }

    g_stat_g3_rescue++;

    if (after_cnt == prev_cnt + 1u) {
        void **objs = NULL;
        uint8_t *culls = NULL;
        uint32_t ref_cap = 0u;
        if (!gfx_slot_pools_get_ref_tables(view, &objs, &culls, &ref_cap)) {
            objs    = (void **)(p_scene + SM5_OFF_SCENE_REF_OBJ + view * 0x400u);
            culls   = (uint8_t *)(p_scene + SM5_OFF_SCENE_REF_CULL + view * 0x100u);
            ref_cap = 256u;
        }
        if (objs && culls && prev_cnt < ref_cap && objs[prev_cnt] == obj_p) {
            culls[prev_cnt] = 0u;
            g_stat_g3_uncull++;
        }
        return 1;
    }

    if (after_cnt == prev_cnt && p_scene[SM5_OFF_SCENE_HQ_SHADOW] != 0)
        return 2;
    return 1;
}

int gfx_tree_bb_install(void)
{
    static const uint8_t k_exp_submit[7] = { 0x51, 0x53, 0x55, 0x8B, 0x6C, 0x24, 0x18 };

    g_fix_a_armed = 0;
    /* Fix B installs 0 patches; always arm so TreeCullFix (SM5_APPLY_LIVE) works 0<->1. */
    g_fix_b_armed = 1;

    /* Always arm Fix A when d3d_hub is active (patched VS is bit-exact vanilla when
     * c210.x == 0.0) so TreeBgDepthPush and TreeBgHide (SM5_APPLY_LIVE) work 0<->N. */
    if (g_va.gfx.fn_submit_entry_prims && d3d_hub_is_active()) {
        if (sm5_hook_install_detour(g_va.gfx.fn_submit_entry_prims, k_exp_submit, NULL, 7u,
                                    (void *)stub_b97_submit_prim,
                                    &g_b97_submit_tramp, "gfx.b97_submit_prim")) {
            d3d_hub_shader_sub_t sh;
            d3d_hub_lifecycle_t  lc;
            memset(&sh, 0, sizeof(sh));
            sh.name          = "gfx_tree_bb";
            sh.want_slots    = D3D_SLOT_CREATE_VS | D3D_SLOT_SET_VS;
            sh.intercept_vs  = tree_hub_intercept_vs;
            sh.on_vs_created = tree_hub_on_vs_created;
            sh.on_set_vs     = tree_hub_on_set_vs;
            d3d_hub_reg_shader(&sh);

            memset(&lc, 0, sizeof(lc));
            lc.name              = "gfx_tree_bb";
            lc.on_device_created = tree_hub_on_dev_created;
            lc.on_pre_reset      = tree_hub_on_pre_reset;
            lc.on_post_reset     = tree_hub_on_post_reset;
            d3d_hub_reg_lifecycle(&lc);

            g_fix_a_armed = 1;
        }
    }

    SM5_LOGI("scene", "B97 tree billboard armed (FixA=%d offline-VS push=%.0f rad=%.0f | FixB=%d)",
             g_fix_a_armed, (double)g_tree_bg_push, (double)g_tree_bg_rad, g_tree_cull_fix);
    return 1;
}

void gfx_tree_bb_shutdown(void)
{
    if (!g_fix_a_armed && !g_fix_b_armed)
        return;
    SM5_LOGI("scene", "B97 shutdown stats: vs_rep=%d bg_mdl=%d fine_mdl=%d c210=%d g2=%d g3=%d uncull=%d",
             g_stat_vs_replaced, g_stat_bg_models, g_stat_fine_models,
             g_stat_c210_pushes, g_stat_g2_rescue, g_stat_g3_rescue, g_stat_g3_uncull);
}
