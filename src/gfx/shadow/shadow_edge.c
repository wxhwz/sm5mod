/* ============================================================================
 * shadow_edge.c - Stage HQ Shadow Force, Alpha Floor & Edge Culling Rescue
 *
 * All pointer checks use 4GB-LAA-safe sm5_is_valid_ptr().
 * All game VAs are read from g_va (zero hardcoded addresses).
 * Wires tree_billboard.h Fix B, slot_pools.h ref tables, and shadow_coverage.h.
 * ============================================================================ */
#include "shadow_edge.h"
#include "shadow_coverage.h"
#include "slot_pools.h"
#include "tree_billboard.h"
#include "sm5_va.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"

#include <math.h>
#include <string.h>

/* Verified engine struct field offsets */
#define SHEDGE_OFF_MGR_PLANES      0x48u     /* RSG_CActionMgr.p_planes (6 x float4) */
#define SHEDGE_OFF_MGR_PL_XZDIST   0x58u     /* RSG_CActionMgr cam-player XZ dist[2] */
#define SHEDGE_NFADE_TRACK_CAP     16
#define SHEDGE_NFADE_TTL_FRAMES    12u

#define SHEDGE_OFF_GATE_D          0x2B56Du  /* b_hq_slot_and_shadow                 */
#define SHEDGE_OFF_GATE_E          0x2B56Eu  /* b_build_slot_b_c                     */
#define SHEDGE_OFF_REF_CNT         0x27FF4u  /* a_ref_count[2]                       */
#define SHEDGE_OFF_PRES_CNT        0x28244u  /* n_present_counter[2]                 */
#define SHEDGE_OFF_FRUSTUM         0x2824Cu  /* p_view_frustum[2]                    */
#define SHEDGE_OFF_GRID            0x282A4u  /* RSG_KsgGrid                          */
#define SHEDGE_OFF_OWNER_DIST      0x2B510u  /* f_owner_slot_distance                */
#define SHEDGE_OFF_REF_CAP         0x2B55Cu  /* n_ref_capacity                       */
#define SHEDGE_OFF_GRID_EYE        0x2FB4u   /* cam eye in grid (stride 0x158)       */
#define SHEDGE_STRIDE_GRID_CAM     0x158u
#define SHEDGE_OFF_ENV_A_ALPHA     0x0F0u    /* unit_a_04.sky_config+0xDC            */
#define SHEDGE_OFF_ENV_B_ALPHA     0x210u    /* unit_b_124.sky_config+0xDC           */
#define SHEDGE_OFF_ENV_LDIR        0x184u    /* unit_b_124 sun dir float3            */
#define SHEDGE_OFF_MAP_ACCTYPE     0x104u    /* mapper n_accum_type (1=dir)          */
#define SHEDGE_OFF_MAP_LDIR        0x108u    /* mapper directional light dir         */
#define SHEDGE_STAGE_MAX           34u       /* 0..22 vanilla + 23..34 extended maps */

/* Parameters (matched 1:1 to shipping defaults) */
static int   p_force_hq    = 1;
static float p_alpha_floor = 0.55f;
static int   p_edge_fix    = 1;

/* Runtime state */
static int g_force_installed    = 0;
static int g_stage_forced_hq0   = 0;
static int g_edge_installed     = 0;
static int g_edge_full_active   = 0; /* 1 if full EdgeFix, 0 if static Gate2/3 only for tree_bb */

typedef struct {
    const void *p_cloth;
    uint32_t    ttl;
} shedge_nfade_slot_t;

static shedge_nfade_slot_t g_nfade_track[SHEDGE_NFADE_TRACK_CAP];
static int                 g_nfade_cnt = 0;

/* Per-present-counter frame cache */
static uint32_t    g_cache_pres   = 0xFFFFFFFFu;
static const void *g_cache_scene  = NULL;
static int         g_cache_has_l  = 0;
static float       g_cache_lx     = 0.0f;
static float       g_cache_ly     = -1.0f;
static float       g_cache_lz     = 0.0f;
static float       g_cache_maxd   = 0.0f;
static float       g_cache_maxd2  = 0.0f;
static uint32_t    g_cache_cap[2] = { 0u, 0u };
static int         g_cache_1psh   = 0;

/* Asm-visible targets */
void *g_shedge_init_managers   = NULL;
void *g_shedge_gate2_grid_pass = NULL;
void *g_shedge_gate2_grid_drop = NULL;
void *g_shedge_gate2_lrga_pass = NULL;
void *g_shedge_gate2_lrga_drop = NULL;
void *g_shedge_orig_classify   = NULL;
void *g_shedge_append_ref      = NULL;
void *g_shedge_orig_visall     = NULL;
void *g_shedge_unit_vis_cont   = NULL;
void *g_shedge_orig_cloth_slot = NULL;

void shedge_before_managers(void *scene_p);
int  shedge_gate2_should_admit(const void *obj_p, const void *grid_p,
                               uint32_t view, float view_depth);
int  shedge_classify_wrap(uint32_t view, void *scene_p, void *obj_p, float *p_dist);
void shedge_normalize_act_planes(void *mgr_p, uint32_t view);
int  shedge_unit_edge_admit(const void *p_act, const void *p_pos_act,
                            const void *p_mgr, uint32_t view, float radius);
int  shedge_unit_keep_near_fade(const void *p_act, const void *p_pos_act,
                                const void *p_mgr, uint32_t view, float dist);
void shedge_fade_emit_shadow(void *p_cloth, uint32_t view, void *p_fade_coord);

extern void shedge_pre_managers_stub(void);
extern void shedge_gate2_grid_stub(void);
extern void shedge_gate2_lrga_stub(void);
extern void shedge_classify_stub(void);
extern void shedge_unit_visall_stub(void);
extern void shedge_unit_vis_stub(void);
extern void shedge_fade_slot_stub(void);
extern int  shedge_call_orig_classify(uint32_t view, void *scene_p, void *obj_p, float *p_dist);
extern int  shedge_call_append_ref(void *scene_p, uint32_t view, void *obj_p, uint32_t culled);

/* ---- Assembly Stubs ---- */
__asm__(
".globl _shedge_pre_managers_stub\n"
"_shedge_pre_managers_stub:\n"
"    pushad\n"
"    push dword ptr [esp+36]\n"
"    call _shedge_before_managers\n"
"    add  esp, 4\n"
"    popad\n"
"    jmp  dword ptr [_g_shedge_init_managers]\n"

".globl _shedge_gate2_grid_stub\n"
"_shedge_gate2_grid_stub:\n"
"    jbe  1f\n"
"    pushad\n"
     SM5_ASM_SAVE_XMM
"    sub  esp, 16\n"
"    mov  [esp+0], eax\n"
"    mov  [esp+4], esi\n"
"    mov  [esp+8], ebx\n"
"    movss dword ptr [esp+12], xmm0\n"
"    call _shedge_gate2_should_admit\n"
"    add  esp, 16\n"
"    test eax, eax\n"
"    jnz  2f\n"
     SM5_ASM_RESTORE_XMM
"    popad\n"
"    jmp  dword ptr [_g_shedge_gate2_grid_drop]\n"
"2:\n"
     SM5_ASM_RESTORE_XMM
"    popad\n"
"1:\n"
"    jmp  dword ptr [_g_shedge_gate2_grid_pass]\n"

".globl _shedge_gate2_lrga_stub\n"
"_shedge_gate2_lrga_stub:\n"
"    jbe  1f\n"
"    pushad\n"
     SM5_ASM_SAVE_XMM
"    sub  esp, 16\n"
"    mov  [esp+0], eax\n"
"    mov  [esp+4], edi\n"
"    mov  [esp+8], edx\n"
"    movss dword ptr [esp+12], xmm0\n"
"    call _shedge_gate2_should_admit\n"
"    add  esp, 16\n"
"    test eax, eax\n"
"    jnz  2f\n"
     SM5_ASM_RESTORE_XMM
"    popad\n"
"    jmp  dword ptr [_g_shedge_gate2_lrga_drop]\n"
"2:\n"
     SM5_ASM_RESTORE_XMM
"    popad\n"
"1:\n"
"    jmp  dword ptr [_g_shedge_gate2_lrga_pass]\n"

".globl _shedge_classify_stub\n"
"_shedge_classify_stub:\n"
"    push dword ptr [esp+12]\n"
"    push dword ptr [esp+12]\n"
"    push dword ptr [esp+12]\n"
"    push eax\n"
"    call _shedge_classify_wrap\n"
"    add  esp, 16\n"
"    ret  12\n"

".globl _shedge_call_orig_classify\n"
"_shedge_call_orig_classify:\n"
"    mov  eax, [esp+4]\n"
"    push dword ptr [esp+16]\n"
"    push dword ptr [esp+16]\n"
"    push dword ptr [esp+16]\n"
"    call dword ptr [_g_shedge_orig_classify]\n"
"    movzx eax, al\n"
"    ret\n"

".globl _shedge_call_append_ref\n"
"_shedge_call_append_ref:\n"
"    push esi\n"
"    push edi\n"
"    mov  esi, [esp+12]\n"
"    mov  edi, [esp+16]\n"
"    push dword ptr [esp+24]\n"
"    push dword ptr [esp+24]\n"
"    call dword ptr [_g_shedge_append_ref]\n"
"    pop  edi\n"
"    pop  esi\n"
"    ret\n"

".globl _shedge_unit_visall_stub\n"
"_shedge_unit_visall_stub:\n"
"    pushad\n"
"    push dword ptr [esp+36]\n"
"    push edi\n"
"    call _shedge_normalize_act_planes\n"
"    add  esp, 8\n"
"    popad\n"
"    jmp  dword ptr [_g_shedge_orig_visall]\n"

/* Slow paths preserve GPR + XMM0..XMM7; fast path (~95% units) has 0 spills. */
".globl _shedge_unit_vis_stub\n"
"_shedge_unit_vis_stub:\n"
"    test bl, bl\n"
"    jnz  1f\n"
"    pushad\n"
     SM5_ASM_SAVE_XMM
"    sub  esp, 20\n"
"    mov  [esp+0],  edi\n"
"    mov  [esp+4],  esi\n"
"    mov  [esp+8],  ecx\n"
"    mov  [esp+12], ebp\n"
"    movss dword ptr [esp+16], xmm4\n"
"    call _shedge_unit_edge_admit\n"
"    add  esp, 20\n"
"    test eax, eax\n"
"    jz   2f\n"
"    mov  byte ptr [esp+144], 1\n"
"2:\n"
     SM5_ASM_RESTORE_XMM
"    popad\n"
"1:\n"
"    cmp  byte ptr [esp+16], 0\n"
"    jz   3f\n"
"    pushad\n"
     SM5_ASM_SAVE_XMM
"    sub  esp, 20\n"
"    mov  [esp+0],  edi\n"
"    mov  [esp+4],  esi\n"
"    mov  [esp+8],  ecx\n"
"    mov  [esp+12], ebp\n"
"    mov  eax, dword ptr [esp+200]\n"
"    mov  [esp+16], eax\n"
"    call _shedge_unit_keep_near_fade\n"
"    add  esp, 20\n"
"    test eax, eax\n"
"    jnz  4f\n"
"    mov  byte ptr [esp+176], 0\n"
"4:\n"
     SM5_ASM_RESTORE_XMM
"    popad\n"
"    cmp  byte ptr [esp+16], 0\n"
"3:\n"
"    mov  byte ptr [esp+40], bl\n"
"    jmp  dword ptr [_g_shedge_unit_vis_cont]\n"

/* IDA XMM liveness: 0 XMM instructions after call at va_shedge_fade_slot_call. */
".globl _shedge_fade_slot_stub\n"
"_shedge_fade_slot_stub:\n"
"    push eax\n"
"    push edi\n"
"    push dword ptr [esp+12]\n"
"    push dword ptr [esp+20]\n"
"    push dword ptr [esp+20]\n"
"    call dword ptr [_g_shedge_orig_cloth_slot]\n"
"    pushad\n"
"    push dword ptr [esp+32]\n"
"    push dword ptr [esp+40]\n"
"    push dword ptr [esp+48]\n"
"    call _shedge_fade_emit_shadow\n"
"    add  esp, 12\n"
"    popad\n"
"    add  esp, 12\n"
"    ret  8\n"
);

/* ---- Stage HQ Shadow Force & Alpha Floor ---- */
static inline float shedge_absf(float x)
{
    return x < 0.0f ? -x : x;
}

static int shedge_apply_alpha_floor(void)
{
    char *env;
    float *pa, *pb;
    float a0, b0, floor_v;
    int changed = 0;

    floor_v = p_alpha_floor;
    if (!(floor_v > 0.0f) || !g_va.gfx.dat_stage_env_ptr)
        return 0;
    if (floor_v > 1.0f)
        floor_v = 1.0f;

    env = *(char *const *)(uintptr_t)g_va.gfx.dat_stage_env_ptr;
    if (!sm5_is_valid_ptr(env))
        return 0;

    pa = (float *)(env + SHEDGE_OFF_ENV_A_ALPHA);
    pb = (float *)(env + SHEDGE_OFF_ENV_B_ALPHA);
    a0 = *pa;
    b0 = *pb;

    if (isfinite(a0) && a0 >= 0.0f && a0 < floor_v) {
        *pa = floor_v;
        changed = 1;
    }
    if (isfinite(b0) && b0 >= 0.0f && b0 < floor_v) {
        *pb = floor_v;
        changed = 1;
    }
    return changed;
}

void gfx_shadow_edge_maintain_alpha(void)
{
    if (!g_force_installed || !g_stage_forced_hq0)
        return;
    if (!(p_alpha_floor > 0.0f))
        return;
    (void)shedge_apply_alpha_floor();
}

void __attribute__((used, noinline, force_align_arg_pointer))
shedge_before_managers(void *scene_p)
{
    uint32_t stage, flags;
    uint8_t *p_scene;
    int hq;

    g_stage_forced_hq0 = 0;

    if (!g_force_installed)
        return;
    if (!g_va.gfx.dat_stage_map_id || !g_va.gfx.dat_stage_rt_state)
        return;

    stage = *(const uint32_t *)(uintptr_t)g_va.gfx.dat_stage_map_id;
    if (stage > SHEDGE_STAGE_MAX)
        return;

    flags = *(const uint32_t *)(uintptr_t)g_va.gfx.dat_stage_rt_state;
    if (flags & 1u)
        return; /* 1P only */

    p_scene = (uint8_t *)scene_p;
    if (!sm5_is_valid_ptr(p_scene)) {
        p_scene = g_va.gfx.dat_scene_ptr
                ? *(uint8_t *const *)(uintptr_t)g_va.gfx.dat_scene_ptr
                : NULL;
        if (!sm5_is_valid_ptr(p_scene))
            return;
    }

    if (stage < 23u && g_va.gfx.dat_stage_hq_flag_23) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)g_va.gfx.dat_stage_hq_flag_23;
        hq = p[stage];
    } else if (stage >= 23u) {
        static const uint8_t k_hq_ext_23_34[12] = {
            1, 0, 0, 1, 1, 1, 0, 0, 1, 1, 0, 0
        };
        hq = k_hq_ext_23_34[stage - 23u];
    } else {
        hq = 1;
    }

    p_scene[SHEDGE_OFF_GATE_D] = 1u;
    p_scene[SHEDGE_OFF_GATE_E] = 1u;

    if (hq == 0) {
        g_stage_forced_hq0 = 1;
        (void)shedge_apply_alpha_floor();
    }
}

/* ---- Edge / Behind-Camera Shadow & Unit Rescue ---- */
static int shedge_is_1p_shadow(const uint8_t *p_scene)
{
    uint32_t rt;

    if (!sm5_is_valid_ptr(p_scene))
        return 0;
    if (p_scene[SHEDGE_OFF_GATE_D] == 0u)
        return 0;
    if (!g_va.gfx.dat_stage_rt_state)
        return 0;
    rt = *(const uint32_t *)(uintptr_t)g_va.gfx.dat_stage_rt_state;
    if (rt & 1u)
        return 0;
    return 1;
}

static float shedge_max_dist(const uint8_t *p_scene)
{
    float d = *(const float *)(p_scene + SHEDGE_OFF_OWNER_DIST);
    float cov_ref = gfx_shadow_cov_get_ref_dist();
    if (cov_ref > d)
        d = cov_ref;
    return d;
}

static int shedge_obj_is_shadow_caster(const uint8_t *p_obj)
{
    const uint8_t *copl, *tbl, *row;
    uint32_t mi, cnt, mk;
    int tier0;
    void *const *zv;

    if (!g_va.gfx.dat_copl_ptr)
        return 0;
    mi   = *(const uint32_t *)(p_obj + 0x150u);
    copl = *(const uint8_t *const *)(uintptr_t)g_va.gfx.dat_copl_ptr;
    if (!sm5_is_valid_ptr(copl))
        return 0;
    cnt = *(const uint32_t *)(copl + 0x2Cu);
    tbl = *(const uint8_t *const *)(copl + 0x30u);
    if (!sm5_is_valid_ptr(tbl) || mi > cnt)
        return 0;

    row   = tbl + mi * 100u;
    tier0 = *(const int *)(row + 0x00u);
    mk    = *(const uint32_t *)(row + 0x24u);
    if (tier0 == 0 || mk == 0u)
        return 0;

    zv = (void *const *)(p_obj + 0x140u);
    if (mk == 3u && zv[2] != NULL)
        return 1;
    if ((mk == 2u || mk == 3u) && zv[1] != NULL)
        return 1;
    return (zv[0] != NULL) ? 1 : 0;
}

static int shedge_get_light_dir(float *lx, float *ly, float *lz)
{
    const char *sub_alt = g_va.fps.dat_subobj_alt_ptr
                        ? *(const char *const *)(uintptr_t)g_va.fps.dat_subobj_alt_ptr
                        : NULL;
    const float *ld = NULL;
    double x, y, z, len;

    if (sm5_is_valid_ptr(sub_alt)) {
        const char *mapper = *(const char *const *)(sub_alt + 0x14u);
        if (sm5_is_valid_ptr(mapper) &&
            *(const uint32_t *)(mapper + SHEDGE_OFF_MAP_ACCTYPE) == 1u) {
            ld = (const float *)(mapper + SHEDGE_OFF_MAP_LDIR);
        }
    }
    if (!ld && g_va.gfx.dat_stage_env_ptr) {
        const char *env = *(const char *const *)(uintptr_t)g_va.gfx.dat_stage_env_ptr;
        if (sm5_is_valid_ptr(env))
            ld = (const float *)(env + SHEDGE_OFF_ENV_LDIR);
    }
    if (!ld)
        return 0;

    x = (double)ld[0];
    y = (double)ld[1];
    z = (double)ld[2];
    if (!isfinite(x) || !isfinite(y) || !isfinite(z))
        return 0;
    len = sqrt(x * x + y * y + z * z);
    if (len < 1e-4)
        return 0;

    *lx = (float)(x / len);
    *ly = (float)(y / len);
    *lz = (float)(z / len);
    return 1;
}

static int shedge_obj_aabb_ok(const uint8_t *p_obj,
                              float *cx, float *cy, float *cz,
                              float *hx, float *hy, float *hz,
                              float *ay0, float *ay1)
{
    const float *bmin = (const float *)(p_obj + 0x60u);
    const float *bmax = (const float *)(p_obj + 0x70u);
    int i;

    for (i = 0; i < 3; i++) {
        if (!isfinite(bmin[i]) || !isfinite(bmax[i]) || bmin[i] > bmax[i])
            return 0;
    }
    *cx  = 0.5f * (bmin[0] + bmax[0]);
    *cy  = 0.5f * (bmin[1] + bmax[1]);
    *cz  = 0.5f * (bmin[2] + bmax[2]);
    *hx  = 0.5f * (bmax[0] - bmin[0]);
    *hy  = 0.5f * (bmax[1] - bmin[1]);
    *hz  = 0.5f * (bmax[2] - bmin[2]);
    *ay0 = bmin[1];
    *ay1 = bmax[1];
    return 1;
}

static float shedge_shadow_sweep_t_max(float ay0, float ay1, float cam_y, float ly)
{
    float dy = (ay1 - ay0) + 3000.0f;
    float denom;

    if (ay1 > cam_y) {
        float drop = (ay1 - cam_y) + 1500.0f;
        if (drop > dy)
            dy = drop;
    }
    denom = -ly;
    if (denom < 0.15f)
        denom = 0.15f;
    return dy / denom;
}

static uint32_t shedge_ref_safe_cap(const uint8_t *p_scene, uint32_t view)
{
    void **objs = NULL;
    uint8_t *culls = NULL;
    uint32_t cap = 0u;
    uint32_t reserve;

    if (gfx_slot_pools_get_ref_tables(view, &objs, &culls, &cap) && cap > 0u) {
        reserve = (cap > 256u) ? 256u : 32u;
        return cap - reserve;
    }
    cap = *(const uint32_t *)(p_scene + SHEDGE_OFF_REF_CAP);
    if (g_va.gfx.dat_stage_rt_state &&
        (*(const uint32_t *)(uintptr_t)g_va.gfx.dat_stage_rt_state & 0x200000u) == 0u)
        cap >>= 1;
    return (cap > 32u) ? (cap - 32u) : 0u;
}

static inline void shedge_refresh_frame_cache(const uint8_t *p_scene)
{
    uint32_t cur_pres;
    if (!sm5_is_valid_ptr(p_scene))
        return;
    cur_pres = *(const uint32_t *)(p_scene + SHEDGE_OFF_PRES_CNT);
    if (cur_pres == g_cache_pres && p_scene == g_cache_scene)
        return;
    g_cache_pres   = cur_pres;
    g_cache_scene  = p_scene;
    g_cache_1psh   = shedge_is_1p_shadow(p_scene);
    g_cache_maxd   = shedge_max_dist(p_scene);
    g_cache_maxd2  = g_cache_maxd * g_cache_maxd;
    g_cache_has_l  = shedge_get_light_dir(&g_cache_lx, &g_cache_ly, &g_cache_lz);
    g_cache_cap[0] = shedge_ref_safe_cap(p_scene, 0u);
    g_cache_cap[1] = shedge_ref_safe_cap(p_scene, 1u);
}

int __attribute__((used, noinline, force_align_arg_pointer))
shedge_gate2_should_admit(const void *obj_p, const void *grid_p,
                          uint32_t view, float view_depth)
{
    const uint8_t *p_obj  = (const uint8_t *)obj_p;
    const uint8_t *p_grid = (const uint8_t *)grid_p;
    const uint8_t *p_scene;
    const float *cam_eye, *frust, *p4;
    float dx, dy, dz;
    float cx, cy, cz, hx, hy, hz, ay0, ay1;
    float lx, ly, lz, ndotl, t_max, r_aabb;

    if (view > 1u || !sm5_is_valid_ptr(p_obj) || !sm5_is_valid_ptr(p_grid))
        return 0;

    p_scene = g_va.gfx.dat_scene_ptr
            ? *(const uint8_t *const *)(uintptr_t)g_va.gfx.dat_scene_ptr
            : NULL;

    /* Tree billboard Fix B: rescue objects whose 3D AABB crosses near plane P4 */
    if (gfx_tree_bb_gate2_rescue(obj_p, p_scene, view))
        return 1;

    if (!g_edge_full_active)
        return 0;

    shedge_refresh_frame_cache(p_scene);
    if (!g_cache_1psh || !g_cache_has_l)
        return 0;

    cam_eye = (const float *)(p_grid + SHEDGE_OFF_GRID_EYE + view * SHEDGE_STRIDE_GRID_CAM);
    dx = *(const float *)(p_obj + 0x80u) - cam_eye[0];
    dy = *(const float *)(p_obj + 0x84u) - cam_eye[1];
    dz = *(const float *)(p_obj + 0x88u) - cam_eye[2];
    if (dx * dx + dy * dy + dz * dz > g_cache_maxd2)
        return 0;

    if (!shedge_obj_is_shadow_caster(p_obj))
        return 0;

    lx = g_cache_lx;
    ly = g_cache_ly;
    lz = g_cache_lz;

    frust = *(const float *const *)(p_scene + SHEDGE_OFF_FRUSTUM + view * 4u);
    if (!sm5_is_valid_ptr(frust))
        return 0;
    p4    = frust + 4 * 4;
    ndotl = p4[0] * lx + p4[1] * ly + p4[2] * lz;
    if (ndotl <= 0.0f)
        return 0;

    if (!shedge_obj_aabb_ok(p_obj, &cx, &cy, &cz, &hx, &hy, &hz, &ay0, &ay1))
        return 0;

    t_max  = shedge_shadow_sweep_t_max(ay0, ay1, cam_eye[1], ly);
    r_aabb = hx * shedge_absf(p4[0]) + hy * shedge_absf(p4[1]) + hz * shedge_absf(p4[2]);
    if (view_depth < -(r_aabb + t_max * ndotl))
        return 0;

    return 1;
}

static int shedge_shadow_frust_hit(const uint8_t *p_scene, uint32_t view,
                                   const uint8_t *p_obj)
{
    const float *frust, *cam_eye;
    float cx, cy, cz, hx, hy, hz, ay0, ay1;
    float lx, ly, lz, t_max;
    int has_light, p;

    frust = *(const float *const *)(p_scene + SHEDGE_OFF_FRUSTUM + view * 4u);
    if (!sm5_is_valid_ptr(frust))
        return 0;
    if (!shedge_obj_aabb_ok(p_obj, &cx, &cy, &cz, &hx, &hy, &hz, &ay0, &ay1))
        return 0;

    cam_eye = (const float *)(p_scene + SHEDGE_OFF_GRID + SHEDGE_OFF_GRID_EYE +
                              view * SHEDGE_STRIDE_GRID_CAM);
    has_light = g_cache_has_l;
    lx = g_cache_lx;
    ly = g_cache_ly;
    lz = g_cache_lz;
    t_max = has_light ? shedge_shadow_sweep_t_max(ay0, ay1, cam_eye[1], ly) : 0.0f;

    for (p = 0; p < 5; p++) {
        const float *pl = frust + p * 4;
        float d = cx * pl[0] + cy * pl[1] + cz * pl[2] + pl[3];
        float r = hx * shedge_absf(pl[0]) + hy * shedge_absf(pl[1]) + hz * shedge_absf(pl[2]);

        if (has_light) {
            float ndotl = pl[0] * lx + pl[1] * ly + pl[2] * lz;
            if (ndotl > 0.0f)
                r += t_max * ndotl;
        } else {
            r += 4000.0f;
        }
        if (d < -r)
            return 0;
    }
    return 1;
}

int __attribute__((used, noinline, force_align_arg_pointer))
shedge_classify_wrap(uint32_t view, void *scene_p, void *obj_p, float *p_dist)
{
    uint8_t *p_scene = (uint8_t *)scene_p;
    uint8_t *p_obj   = (uint8_t *)obj_p;
    uint32_t prev_cnt, after_cnt;
    int orig_ret;

    if (!sm5_is_valid_ptr(p_scene) || view > 1u)
        return shedge_call_orig_classify(view, scene_p, obj_p, p_dist);

    prev_cnt  = *(const uint32_t *)(p_scene + SHEDGE_OFF_REF_CNT + view * 4u);
    orig_ret  = shedge_call_orig_classify(view, scene_p, obj_p, p_dist);
    after_cnt = *(const uint32_t *)(p_scene + SHEDGE_OFF_REF_CNT + view * 4u);

    /* Tree billboard Fix B (slow path only) */
    if (!orig_ret) {
        int bb_r = gfx_tree_bb_classify_rescue(view, scene_p, obj_p, p_dist,
                                               prev_cnt, after_cnt);
        if (bb_r > 0) {
            if (bb_r == 2 && p_dist) {
                shedge_refresh_frame_cache(p_scene);
                if (g_cache_1psh && *p_dist <= g_cache_maxd &&
                    after_cnt < g_cache_cap[view] &&
                    shedge_obj_is_shadow_caster(p_obj)) {
                    (void)shedge_call_append_ref(scene_p, view, obj_p, 0u);
                }
            }
            return 1;
        }
    }

    if (!g_edge_full_active)
        return orig_ret;

    if (after_cnt != prev_cnt)
        return orig_ret;

    shedge_refresh_frame_cache(p_scene);
    if (!g_cache_1psh)
        return orig_ret;

    if (!sm5_is_valid_ptr(p_obj) || !p_dist)
        return orig_ret;
    if (*p_dist > g_cache_maxd)
        return orig_ret;
    if (!shedge_obj_is_shadow_caster(p_obj))
        return orig_ret;
    if (after_cnt >= g_cache_cap[view])
        return orig_ret;
    if (!shedge_shadow_frust_hit(p_scene, view, p_obj))
        return orig_ret;

    (void)shedge_call_append_ref(scene_p, view, obj_p, 1u);
    return orig_ret;
}

/* ---- Unit Gates U1..U4 ---- */
static void shedge_nfade_tick_ttl(void)
{
    int i, w = 0;

    for (i = 0; i < g_nfade_cnt; i++) {
        if (g_nfade_track[i].ttl > 1u) {
            g_nfade_track[w].p_cloth = g_nfade_track[i].p_cloth;
            g_nfade_track[w].ttl     = g_nfade_track[i].ttl - 1u;
            w++;
        }
    }
    g_nfade_cnt = w;
}

static void shedge_nfade_mark_entry(const void *p_cloth)
{
    int i;

    if (!sm5_is_valid_ptr(p_cloth))
        return;
    for (i = 0; i < g_nfade_cnt; i++) {
        if (g_nfade_track[i].p_cloth == p_cloth) {
            g_nfade_track[i].ttl = SHEDGE_NFADE_TTL_FRAMES;
            return;
        }
    }
    if (g_nfade_cnt < SHEDGE_NFADE_TRACK_CAP) {
        g_nfade_track[g_nfade_cnt].p_cloth = p_cloth;
        g_nfade_track[g_nfade_cnt].ttl     = SHEDGE_NFADE_TTL_FRAMES;
        g_nfade_cnt++;
    }
}

static int shedge_nfade_is_tracked(const void *p_cloth)
{
    int i;

    for (i = 0; i < g_nfade_cnt; i++) {
        if (g_nfade_track[i].p_cloth == p_cloth)
            return 1;
    }
    return 0;
}

void __attribute__((used, noinline, force_align_arg_pointer))
shedge_normalize_act_planes(void *mgr_p, uint32_t view)
{
    float *planes;
    int p;

    if (!g_edge_full_active || !sm5_is_valid_ptr(mgr_p))
        return;

    if (view == 0u && g_va.gfx.dat_action_mgr_ptr &&
        mgr_p == *(const void *const *)(uintptr_t)g_va.gfx.dat_action_mgr_ptr)
        shedge_nfade_tick_ttl();

    planes = *(float **)((uint8_t *)mgr_p + SHEDGE_OFF_MGR_PLANES);
    if (!sm5_is_valid_ptr(planes))
        return;

    for (p = 0; p < 5; p++) {
        float *pl = planes + p * 4;
        double a = (double)pl[0];
        double b = (double)pl[1];
        double c = (double)pl[2];
        double d = (double)pl[3];
        double len;

        if (!isfinite(a) || !isfinite(b) || !isfinite(c) || !isfinite(d))
            continue;
        len = sqrt(a * a + b * b + c * c);
        if (len > 1e-4) {
            double inv = 1.0 / len;
            pl[0] = (float)(a * inv);
            pl[1] = (float)(b * inv);
            pl[2] = (float)(c * inv);
            pl[3] = (float)(d * inv);
        }
    }
}

int __attribute__((used, noinline, force_align_arg_pointer))
shedge_unit_edge_admit(const void *p_act, const void *p_pos_act,
                       const void *p_mgr, uint32_t view, float radius)
{
    const float *planes;
    const uint8_t *pos_p = (const uint8_t *)p_pos_act;
    const uint8_t *p_scene;
    float px, py, pz;
    float y0, y1, h_u, cx, cy, cz, r_xz, hy;
    float lx = 0.0f, ly = -1.0f, lz = 0.0f, t_max = 0.0f;
    int use_shadow = 0;
    int p;

    (void)p_act;
    if (!g_edge_full_active || view > 1u)
        return 0;
    if (!sm5_is_valid_ptr(pos_p) || !sm5_is_valid_ptr(p_mgr))
        return 0;

    planes = *(const float *const *)((const uint8_t *)p_mgr + SHEDGE_OFF_MGR_PLANES);
    if (!sm5_is_valid_ptr(planes))
        return 0;

    px = *(const float *)(pos_p + 0x14u);
    py = *(const float *)(pos_p + 0x18u);
    pz = *(const float *)(pos_p + 0x1Cu);
    if (!isfinite(px) || !isfinite(py) || !isfinite(pz))
        return 0;

    if (!isfinite(radius) || radius < 0.0f)
        radius = 160.0f;
    y0  = py - 20.0f;
    h_u = radius * 1.8f;
    if (h_u < 300.0f)
        h_u = 300.0f;
    y1   = py + h_u;
    cx   = px;
    cy   = 0.5f * (y0 + y1);
    cz   = pz;
    r_xz = ((radius > 200.0f) ? radius : 90.0f) + 100.0f;
    hy   = 0.5f * (y1 - y0) + 50.0f;

    p_scene = g_va.gfx.dat_scene_ptr
            ? *(const uint8_t *const *)(uintptr_t)g_va.gfx.dat_scene_ptr
            : NULL;
    if (shedge_is_1p_shadow(p_scene) && shedge_get_light_dir(&lx, &ly, &lz)) {
        const float *cam_eye = (const float *)(p_scene + SHEDGE_OFF_GRID +
                                               SHEDGE_OFF_GRID_EYE +
                                               view * SHEDGE_STRIDE_GRID_CAM);
        float cam_y = cam_eye[1];
        float dy = (y1 - y0) + 150.0f;
        float denom;

        if (isfinite(cam_y) && y1 > cam_y) {
            float drop = (y1 - cam_y) + 300.0f;
            if (drop > dy)
                dy = drop;
        }
        if (dy > 2000.0f)
            dy = 2000.0f;
        denom = -ly;
        if (denom < 0.20f)
            denom = 0.20f;
        t_max      = dy / denom;
        use_shadow = 1;
    }

    for (p = 0; p < 5; p++) {
        const float *pl = planes + p * 4;
        float d = cx * pl[0] + cy * pl[1] + cz * pl[2] + pl[3];
        float r_eff = r_xz * shedge_absf(pl[0]) +
                      hy   * shedge_absf(pl[1]) +
                      r_xz * shedge_absf(pl[2]);

        if (use_shadow) {
            float ndotl = pl[0] * lx + pl[1] * ly + pl[2] * lz;
            if (ndotl > 0.0f)
                r_eff += t_max * ndotl;
        }
        if (d < -r_eff)
            return 0;
    }

    return 1;
}

int __attribute__((used, noinline, force_align_arg_pointer))
shedge_unit_keep_near_fade(const void *p_act, const void *p_pos_act,
                           const void *p_mgr, uint32_t view, float dist)
{
    const uint8_t *act_p = (const uint8_t *)p_act;
    const uint8_t *mgr_p = (const uint8_t *)p_mgr;
    const uint8_t *act_list;
    const float *cview, *cam, *pl, *up;
    uint32_t b490;
    int is_flag_bearer;
    float vx, vy, vz, len, inv_l, ux, uy, uz;
    float fy, rx, ry, rz, t, ex, ey, ez, corr_r;
    float dy, eff, mgr_f58;

    (void)p_pos_act;
    if (!g_edge_full_active || view > 1u)
        return 1;
    if (!sm5_is_valid_ptr(act_p) || !sm5_is_valid_ptr(mgr_p))
        return 1;
    if (!g_va.gfx.dat_action_mgr_ptr ||
        p_mgr != *(const void *const *)(uintptr_t)g_va.gfx.dat_action_mgr_ptr)
        return 1;

    cview    = g_va.fps.dat_view_ctx_ptr
             ? *(const float *const *)(uintptr_t)g_va.fps.dat_view_ctx_ptr
             : NULL;
    act_list = *(const uint8_t *const *)(mgr_p + 8u);
    if (!sm5_is_valid_ptr(cview) || !sm5_is_valid_ptr(act_list))
        return 1;

    cam = cview + view * 160u + 15u;
    pl  = (const float *)(act_list + 3632u + view * 752u + 0x14u);
    up  = (const float *)(act_p + 0x14u);
    if (!isfinite(cam[0]) || !isfinite(cam[1]) || !isfinite(cam[2]) ||
        !isfinite(pl[0])  || !isfinite(pl[1])  || !isfinite(pl[2])  ||
        !isfinite(up[0])  || !isfinite(up[1])  || !isfinite(up[2]))
        return 1;

    b490           = act_p[0x1EAu];
    is_flag_bearer = ((b490 / 3u) == 54u);

    vx  = pl[0] - cam[0];
    vy  = (pl[1] + 110.0f) - cam[1];
    vz  = pl[2] - cam[2];
    len = (float)sqrt((double)vx * (double)vx +
                      (double)vy * (double)vy +
                      (double)vz * (double)vz);
    if (!isfinite(len) || len < 120.0f || len > 5000.0f)
        return 0;

    inv_l = 1.0f / len;
    ux = vx * inv_l;
    uy = vy * inv_l;
    uz = vz * inv_l;

    fy     = up[1] + (is_flag_bearer ? 200.0f : 150.0f);
    corr_r = is_flag_bearer ? 75.0f : 110.0f;
    rx = up[0] - cam[0];
    ry = fy    - cam[1];
    rz = up[2] - cam[2];
    t  = rx * ux + ry * uy + rz * uz;

    if (t <= 40.0f || t >= len - 80.0f)
        return 0;
    ex = rx - t * ux;
    ey = ry - t * uy;
    ez = rz - t * uz;
    if (ex * ex + ey * ey + ez * ez > corr_r * corr_r)
        return 0;

    dy      = cam[1] - up[1];
    eff     = dist - dy * 0.5f;
    mgr_f58 = *(const float *)(mgr_p + SHEDGE_OFF_MGR_PL_XZDIST + view * 4u);
    if (eff < mgr_f58 || eff < 400.0f) {
        int i;
        for (i = 0; i < 2; i++) {
            const uint8_t *wpn = *(const uint8_t *const *)(act_p + 0x264u + (uint32_t)i * 4u);
            if (sm5_is_valid_ptr(wpn))
                shedge_nfade_mark_entry(*(const void *const *)(wpn + 0x34u));
        }
        if (!is_flag_bearer) {
            const uint8_t *mnt;
            shedge_nfade_mark_entry(*(const void *const *)(act_p + 0x34u));
            mnt = *(const uint8_t *const *)(act_p + 0x26Cu);
            if (sm5_is_valid_ptr(mnt))
                shedge_nfade_mark_entry(*(const void *const *)(mnt + 0x34u));
        }
    }

    return 1;
}

typedef int (__stdcall *shedge_emit_bind_fn)(
    void *p_coord, void *p_slot_state, uint32_t n_fade_byte,
    int active, int mode_b, int mode_a, void *p_uv_params);

void __attribute__((used, noinline, force_align_arg_pointer))
shedge_fade_emit_shadow(void *p_cloth, uint32_t view, void *p_fade_coord)
{
    const uint8_t *cloth_p = (const uint8_t *)p_cloth;
    const uint8_t *p_scene;
    uint16_t flags_564;
    void *p_shadow_cloth;
    uint32_t fade_byte;

    if (!g_edge_full_active || view > 1u || g_nfade_cnt <= 0)
        return;
    if (!g_va.gfx.fn_coord_emit_bind_elem)
        return;
    if (!sm5_is_valid_ptr(cloth_p) || !sm5_is_valid_ptr(p_fade_coord))
        return;
    if (!shedge_nfade_is_tracked(cloth_p))
        return;

    p_scene = g_va.gfx.dat_scene_ptr
            ? *(const uint8_t *const *)(uintptr_t)g_va.gfx.dat_scene_ptr
            : NULL;
    if (!shedge_is_1p_shadow(p_scene))
        return;

    flags_564 = *(const uint16_t *)(cloth_p + 0x564u);
    if ((flags_564 & 0x800u) == 0u)
        return;
    if (*(const void *const *)(cloth_p + 0x3Cu) == NULL)
        return;

    p_shadow_cloth = (uint8_t *)p_fade_coord + (view ? 0x96Cu : 0x970u);
    fade_byte      = cloth_p[0x562u + view];
    ((shedge_emit_bind_fn)(uintptr_t)g_va.gfx.fn_coord_emit_bind_elem)(
        p_shadow_cloth, (uint8_t *)p_cloth + 0x30u,
        fade_byte, 0, 1, 0, NULL);
}

/* ---- Install Helpers ---- */
static int shedge_verify_ja6(uintptr_t va, uintptr_t expected_target)
{
    const uint8_t *p = (const uint8_t *)va;
    int32_t rel;

    if (!va || !expected_target)
        return 0;
    if (p[0] != 0x0Fu || p[1] != 0x87u)
        return 0;
    memcpy(&rel, p + 2, 4);
    return (va + 6u + (uintptr_t)(intptr_t)rel) == expected_target;
}

static int shedge_patch_jmp_nop(uintptr_t va, const uint8_t *exp, const uint8_t *mask,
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

static int shedge_install_edge(void)
{
    static const uint8_t exp_ja6[6]      = { 0x0F, 0x87, 0, 0, 0, 0 };
    static const uint8_t mask_ja6[6]     = { 0xFF, 0xFF, 0, 0, 0, 0 };
    static const uint8_t exp_unit_vis[9] = { 0x80, 0x7C, 0x24, 0x10, 0x00, 0x88, 0x5C, 0x24, 0x28 };
    uint32_t mark;
    int need_full = p_edge_fix ? 1 : 0;
    int need_bb   = gfx_tree_bb_cull_fix_active();

    if (!need_full && !need_bb) {
        SM5_LOGI("shedge", "edge fix disabled");
        return 0;
    }

    if (!g_va.gfx.va_shedge_g2_grid || !g_va.gfx.va_shedge_g2_grid_drop ||
        !g_va.gfx.va_shedge_g2_lrga || !g_va.gfx.va_shedge_g2_lrga_drop ||
        !g_va.gfx.va_shedge_classify_call || !g_va.gfx.fn_sceneobj_classify_vis ||
        !g_va.gfx.fn_scene_append_obj_ref) {
        SM5_LOGW("shedge", "required static Gate2/3 VAs unavailable; skipped");
        return 0;
    }

    if (!shedge_verify_ja6(g_va.gfx.va_shedge_g2_grid, g_va.gfx.va_shedge_g2_grid_drop) ||
        !shedge_verify_ja6(g_va.gfx.va_shedge_g2_lrga, g_va.gfx.va_shedge_g2_lrga_drop) ||
        !sm5_hook_verify_rel32_target(g_va.gfx.va_shedge_classify_call, 0xE8u,
                                      g_va.gfx.fn_sceneobj_classify_vis)) {
        SM5_LOGW("shedge", "static Gate2/3 pre-flight mismatch; skipped");
        return 0;
    }

    int unit_ready = 0;
    if (need_full) {
        if (!g_va.gfx.va_shedge_visall_call || !g_va.gfx.fn_cact_update_view_vis_all ||
            !g_va.gfx.va_shedge_unit_vis_gate || !g_va.gfx.va_shedge_fade_slot_call ||
            !g_va.gfx.fn_cloth_update_coord_slot || !g_va.gfx.fn_coord_emit_bind_elem) {
            SM5_LOGW("shedge", "unit gate VAs unavailable; continuing with static Gate2/3 only");
        } else if (!sm5_hook_verify_rel32_target(g_va.gfx.va_shedge_visall_call, 0xE8u,
                                                 g_va.gfx.fn_cact_update_view_vis_all) ||
                   !sm5_hook_verify_masked(g_va.gfx.va_shedge_unit_vis_gate, exp_unit_vis, NULL, 9) ||
                   !sm5_hook_verify_rel32_target(g_va.gfx.va_shedge_fade_slot_call, 0xE8u,
                                                 g_va.gfx.fn_cloth_update_coord_slot)) {
            SM5_LOGW("shedge", "unit gate pre-flight mismatch; continuing with static Gate2/3 only");
        } else {
            unit_ready = 1;
        }
    }

    g_shedge_gate2_grid_pass = (void *)(uintptr_t)(g_va.gfx.va_shedge_g2_grid + 6u);
    g_shedge_gate2_grid_drop = (void *)(uintptr_t)g_va.gfx.va_shedge_g2_grid_drop;
    g_shedge_gate2_lrga_pass = (void *)(uintptr_t)(g_va.gfx.va_shedge_g2_lrga + 6u);
    g_shedge_gate2_lrga_drop = (void *)(uintptr_t)g_va.gfx.va_shedge_g2_lrga_drop;
    g_shedge_orig_classify   = (void *)(uintptr_t)g_va.gfx.fn_sceneobj_classify_vis;
    g_shedge_append_ref      = (void *)(uintptr_t)g_va.gfx.fn_scene_append_obj_ref;
    g_shedge_orig_visall     = (void *)(uintptr_t)g_va.gfx.fn_cact_update_view_vis_all;
    g_shedge_unit_vis_cont   = (void *)(uintptr_t)(g_va.gfx.va_shedge_unit_vis_gate + 9u);
    g_shedge_orig_cloth_slot = (void *)(uintptr_t)g_va.gfx.fn_cloth_update_coord_slot;

    mark = sm5_hook_region_mark();
    if (!shedge_patch_jmp_nop(g_va.gfx.va_shedge_g2_grid, exp_ja6, mask_ja6, 6,
                              (void *)shedge_gate2_grid_stub, "shedge_g2_grid") ||
        !shedge_patch_jmp_nop(g_va.gfx.va_shedge_g2_lrga, exp_ja6, mask_ja6, 6,
                              (void *)shedge_gate2_lrga_stub, "shedge_g2_lrga") ||
        !sm5_hook_patch_rel_call(g_va.gfx.va_shedge_classify_call, (void *)shedge_classify_stub,
                                 g_va.gfx.fn_sceneobj_classify_vis, NULL, "shedge_g3_classify")) {
        sm5_hook_rollback_regions(mark);
        SM5_LOGW("shedge", "static Gate2/3 install failed; rolled back");
        return 0;
    }

    if (unit_ready) {
        if (!sm5_hook_patch_rel_call(g_va.gfx.va_shedge_visall_call, (void *)shedge_unit_visall_stub,
                                     g_va.gfx.fn_cact_update_view_vis_all, NULL, "shedge_u1_visall") ||
            !shedge_patch_jmp_nop(g_va.gfx.va_shedge_unit_vis_gate, exp_unit_vis, NULL, 9,
                                  (void *)shedge_unit_vis_stub, "shedge_u2u3_visgate") ||
            !sm5_hook_patch_rel_call(g_va.gfx.va_shedge_fade_slot_call, (void *)shedge_fade_slot_stub,
                                     g_va.gfx.fn_cloth_update_coord_slot, NULL, "shedge_u4_fade_shadow")) {
            sm5_hook_rollback_regions(mark);
            SM5_LOGW("shedge", "unit gate install failed; rolled back");
            return 0;
        }
        g_edge_full_active = 1;
    }

    g_edge_installed = 1;
    SM5_LOGI("shedge", "edge rescue active (full=%d tree_bb_fixB=%d)",
             g_edge_full_active, need_bb);
    return 1;
}

int gfx_shadow_edge_is_active(void)
{
    return (g_force_installed || g_edge_installed) ? 1 : 0;
}

static void shedge_on_alpha_change(const sm5_param_t *p)
{
    (void)p;
    gfx_shadow_edge_maintain_alpha();
}

/* ---- Parameters ---- */
static const sm5_param_t k_shedge_params[] = {
    { "Shadow", "ForceStageHQ", "SM5GFX_SHADOW_FORCE",
      "Force HQ Shadows All Stages", "Force HQ shadow pipeline on low-shadow stages (1P only)",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE,
      &p_force_hq, 0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Shadow", "ForceAlphaFloor", "SM5GFX_SHADOW_FORCE_ALPHA",
      "Forced Stage Shadow Alpha Floor", "Minimum ground-shadow alpha on forced low-alpha stages (0=off)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE,
      &p_alpha_floor, 0, 0.55, 0.0, 1.0, 0.05, NULL, NULL, 0,
      "Shadow.ForceStageHQ", NULL, shedge_on_alpha_change },
    { "Shadow", "EdgeFix", "SM5GFX_SHADOW_EDGE_FIX",
      "Camera-Edge Shadow Rescue", "Prevent camera-edge and behind-camera shadow & unit pop-out",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE,
      &p_edge_fix, 0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
};

void gfx_shadow_edge_register_params(void)
{
    sm5_param_register_list(k_shedge_params, SM5_ARRAY_LEN(k_shedge_params));
}

int gfx_shadow_edge_install(void)
{
    int force_ok = 0;
    int edge_ok;

    if (p_force_hq) {
        if (g_va.gfx.va_shedge_init_mgr_call && g_va.gfx.fn_stage_init_managers) {
            g_shedge_init_managers = (void *)(uintptr_t)g_va.gfx.fn_stage_init_managers;
            if (sm5_hook_patch_rel_call(g_va.gfx.va_shedge_init_mgr_call,
                                        (void *)shedge_pre_managers_stub,
                                        g_va.gfx.fn_stage_init_managers,
                                        NULL, "shedge_force_hq")) {
                g_force_installed = 1;
                force_ok = 1;
                SM5_LOGI("shedge", "ForceStageHQ active (alpha_floor=%.2f)",
                         (double)p_alpha_floor);
            } else {
                SM5_LOGW("shedge", "ForceStageHQ hook failed");
            }
        } else {
            SM5_LOGW("shedge", "ForceStageHQ VAs unavailable");
        }
    }

    edge_ok = shedge_install_edge();
    return (force_ok || edge_ok) ? 1 : 0;
}

void gfx_shadow_edge_shutdown(void)
{
    g_force_installed  = 0;
    g_stage_forced_hq0 = 0;
    g_edge_installed   = 0;
    g_edge_full_active = 0;
    g_nfade_cnt        = 0;
}
