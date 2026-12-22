/* ============================================================================
 * fps_interp_cam.c - 1P/2P Camera Interpolation, 120Hz HUD Projection &
 *                    4-Site Frustum Culling FOV Padding
 * ============================================================================ */
#include "fps_internal.h"
#include "sm5_hook.h"
#include "sm5_log.h"

/* Camera & Scene invariant offsets (verified in TW & EN PC) */
#define CAM_SLOT_BASE      0x38u
#define CAM_SLOT_STRIDE    0x280u
#define CAM_SIZE           0x280u
#define CAM_OFF_EYE        0x04u
#define CAM_OFF_VIEW       0x74u
#define CAM_OFF_VIEW_PROJ  0xF4u
#define CAM_OFF_FOV        0x13Cu
#define CAM_OFF_DIST_PROJ  0x14Cu
#define CAM_OFF_INV_VIEW   0x158u
#define CAM_OFF_VP_MAT     0x198u
#define CAM_OFF_SCREEN_XF  0x1D8u

#define SCENE_OFF_FRUSTUM  0x2824Cu
#define FRUSTUM_BYTES      96u

typedef uint8_t (__thiscall *pfn_cam_commit_t)(void *cam, uint32_t b_view, uint32_t b_proj);
typedef void    (__cdecl    *pfn_mat4_inv_t)(float *out, const float *in);
typedef int     (__cdecl    *pfn_mat4_mul_t)(void *out, const void *a, const void *b);
typedef void    (__stdcall  *pfn_unit_frustum_t)(void *p_action_mgr);

/* Camera double-buffered snapshots */
static void   *g_snap_view_ctx = NULL;
static void   *g_snap_scene    = NULL;
static void   *g_snap_frustum_ptr[2] = { NULL, NULL };
static uint8_t g_cam_prev_raw[2][CAM_SIZE];
static uint8_t g_cam_cur_raw[2][CAM_SIZE];
static uint8_t g_frustum_cur_raw[2][FRUSTUM_BYTES];
static int     g_cam_prev_valid = 0;
static int     g_cam_cur_valid  = 0;
static int     g_cam_interp_ok[2] = { 0, 0 };
static int     g_cam_dirty = 0;

/* Dynamic function pointers for asm helpers (no hardcoded VAs) */
static uint32_t __attribute__((used)) g_va_fn_build_frustum = 0;
static uint32_t __attribute__((used)) g_va_fn_update_per_player = 0;

/* ---- Low-level register-ABI call helpers ---- */

/* GG_Matrix4_BuildFrustumPlanes_R11: void __userpurge(vp@eax, out@esi, norm@[esp+4]) ret 4 */
static void fps_call_build_frustum(const float *vp, float *out_frustum, uint32_t norm)
{
    uint32_t fn = g_va_fn_build_frustum;
    if (!fn) return;
    __asm__ __volatile__ (
        "push %[norm]\n"
        "call %[fn]\n"
        :
        : "a"(vp), "S"(out_frustum), [norm]"r"(norm), [fn]"r"(fn)
        : "ecx", "edx", "memory", "cc",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7"
    );
}

/* RG_PlayerView_UpdatePerPlayer_R126: void __usercall(eax=view_idx) */
static void fps_call_update_per_player(uint32_t view_idx)
{
    uint32_t fn = g_va_fn_update_per_player;
    if (!fn) return;
    __asm__ __volatile__ (
        "call %[fn]\n"
        :
        : "a"(view_idx), [fn]"r"(fn)
        : "ecx", "edx", "memory", "cc",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7"
    );
}

/* ---- Frustum FOV Padding Math ---- */

static inline float fps_calc_frustum_pad_scale(float fov_rad, float pad_deg)
{
    float half_orig, half_pad, t_orig, t_pad, k;
    if (pad_deg <= 0.05f) return 1.0f;
    if (!(fov_rad > 0.15f && fov_rad < 2.80f))
        fov_rad = 0.78539816f; /* fallback 45 deg */
    half_orig = 0.5f * fov_rad;
    half_pad  = half_orig + pad_deg * (FPS_PI_F / 180.0f);
    if (half_pad > 1.48f) half_pad = 1.48f; /* cap < 84.8 deg half-FOV */
    t_orig = tanf(half_orig);
    t_pad  = tanf(half_pad);
    if (t_pad <= 1e-4f) return 1.0f;
    k = t_orig / t_pad;
    if (k < 0.25f) k = 0.25f;
    if (k > 1.0f)  k = 1.0f;
    return k;
}

static inline void fps_scale_vp_col01(float *dst, const float *src, float k)
{
    int r;
    for (r = 0; r < 4; r++) {
        dst[r * 4 + 0] = src[r * 4 + 0] * k;
        dst[r * 4 + 1] = src[r * 4 + 1] * k;
        dst[r * 4 + 2] = src[r * 4 + 2];
        dst[r * 4 + 3] = src[r * 4 + 3];
    }
}

/* ---- 4 Frustum Hook Handlers ---- */

static void __cdecl __attribute__((used, noinline, force_align_arg_pointer))
fps_on_build_frustum_padded(const float *vp, float *out_frustum, uint32_t normalize)
{
    if (g_fps_state.battle_active &&
        g_fps_cfg.interp_enable &&
        ((uint32_t)g_fps_cfg.interp_flags & FPS_IFLAG_FRUSTUM_PAD) &&
        g_fps_cfg.frustum_pad_deg > 0.05f &&
        vp != NULL && out_frustum != NULL) {
        float pad_vp[16];
        float fov = *(const float *)((const uint8_t *)vp + (CAM_OFF_FOV - CAM_OFF_VIEW_PROJ));
        float k = fps_calc_frustum_pad_scale(fov, g_fps_cfg.frustum_pad_deg);
        fps_scale_vp_col01(pad_vp, vp, k);
        fps_call_build_frustum(pad_vp, out_frustum, normalize);
        return;
    }
    fps_call_build_frustum(vp, out_frustum, normalize);
}

static void __attribute__((naked)) fps_stub_build_frustum(void)
{
    __asm__ __volatile__ (
        "mov  edx, [esp + 4]\n"
        "push edx\n"
        "push esi\n"
        "push eax\n"
        "call _fps_on_build_frustum_padded\n"
        "add  esp, 12\n"
        "ret  4\n"
    );
}

static void __stdcall __attribute__((noinline, force_align_arg_pointer))
fps_on_update_view_frustum(void *p_action_mgr)
{
    pfn_unit_frustum_t orig_fn = (pfn_unit_frustum_t)(uintptr_t)g_va.fps.fn_battle_update_frustum;

    if (g_fps_state.battle_active &&
        g_fps_cfg.interp_enable &&
        ((uint32_t)g_fps_cfg.interp_flags & FPS_IFLAG_FRUSTUM_PAD) &&
        g_fps_cfg.frustum_pad_deg > 0.05f &&
        g_va.fps.dat_view_ctx_ptr) {
        uint8_t *view_ctx = *(uint8_t * const *)(uintptr_t)g_va.fps.dat_view_ctx_ptr;
        if (sm5_is_valid_ptr(view_ctx)) {
            int nviews = fps_get_num_views();
            float saved_vp[2][16];
            int v;
            for (v = 0; v < nviews && v < 2; v++) {
                uint8_t *cam = view_ctx + CAM_SLOT_BASE + (uint32_t)v * CAM_SLOT_STRIDE;
                float *vp = (float *)(cam + CAM_OFF_VIEW_PROJ);
                float fov = *(const float *)(cam + CAM_OFF_FOV);
                float k = fps_calc_frustum_pad_scale(fov, g_fps_cfg.frustum_pad_deg);
                memcpy(saved_vp[v], vp, 64u);
                fps_scale_vp_col01(vp, vp, k);
            }
            orig_fn(p_action_mgr);
            for (v = 0; v < nviews && v < 2; v++) {
                uint8_t *cam = view_ctx + CAM_SLOT_BASE + (uint32_t)v * CAM_SLOT_STRIDE;
                memcpy(cam + CAM_OFF_VIEW_PROJ, saved_vp[v], 64u);
            }
            return;
        }
    }
    orig_fn(p_action_mgr);
}

/* ---- Snapshot / Apply / Restore / Invalidate ---- */

int fps_cam_is_dirty(void)
{
    return g_cam_dirty;
}

void fps_cam_restore_live(void)
{
    if (!g_cam_dirty || !g_cam_cur_valid)
        return;

    if (g_va.fps.dat_view_ctx_ptr) {
        uint8_t *view_ctx = *(uint8_t * const *)(uintptr_t)g_va.fps.dat_view_ctx_ptr;
        uint8_t *scene = g_va.fps.dat_scene_ptr
            ? *(uint8_t * const *)(uintptr_t)g_va.fps.dat_scene_ptr : NULL;
        if (view_ctx && view_ctx == (uint8_t *)g_snap_view_ctx) {
            int v;
            for (v = 0; v < g_fps_state.cam_num_views && v < 2; v++) {
                memcpy(view_ctx + CAM_SLOT_BASE + (uint32_t)v * CAM_SLOT_STRIDE,
                       g_cam_cur_raw[v], CAM_SIZE);
                if (scene && scene == (uint8_t *)g_snap_scene && g_snap_frustum_ptr[v]) {
                    void *live_fr = *(void * const *)(scene + SCENE_OFF_FRUSTUM + (uint32_t)v * 4u);
                    if (live_fr == g_snap_frustum_ptr[v])
                        memcpy(live_fr, g_frustum_cur_raw[v], FRUSTUM_BYTES);
                }
            }
        }
    }
    g_cam_dirty = 0;
}

void fps_cam_invalidate(int restore_live)
{
    if (restore_live && g_cam_dirty)
        fps_cam_restore_live();
    g_cam_prev_valid = 0;
    g_cam_cur_valid  = 0;
    g_cam_interp_ok[0] = 0;
    g_cam_interp_ok[1] = 0;
    g_cam_dirty = 0;
    g_snap_view_ctx = NULL;
    g_snap_scene = NULL;
    g_snap_frustum_ptr[0] = NULL;
    g_snap_frustum_ptr[1] = NULL;
}

void fps_cam_capture_after_sim(int sim_ticks, int nviews)
{
    uint8_t *view_ctx = g_va.fps.dat_view_ctx_ptr
        ? *(uint8_t * const *)(uintptr_t)g_va.fps.dat_view_ctx_ptr : NULL;
    uint8_t *scene = g_va.fps.dat_scene_ptr
        ? *(uint8_t * const *)(uintptr_t)g_va.fps.dat_scene_ptr : NULL;
    int v;

    if (sim_ticks == 1 && g_cam_cur_valid &&
        view_ctx == (uint8_t *)g_snap_view_ctx &&
        nviews == g_fps_state.cam_num_views) {
        memcpy(g_cam_prev_raw, g_cam_cur_raw, sizeof(g_cam_prev_raw));
        g_cam_prev_valid = 1;
    } else {
        g_cam_prev_valid = 0;
    }

    g_snap_view_ctx = view_ctx;
    g_snap_scene = scene;
    g_fps_state.cam_num_views = nviews;
    g_cam_cur_valid = 0;
    g_cam_interp_ok[0] = 0;
    g_cam_interp_ok[1] = 0;
    g_snap_frustum_ptr[0] = NULL;
    g_snap_frustum_ptr[1] = NULL;

    if (!sm5_is_valid_ptr(view_ctx))
        return;

    for (v = 0; v < nviews && v < 2; v++) {
        uint8_t *cam = view_ctx + CAM_SLOT_BASE + (uint32_t)v * CAM_SLOT_STRIDE;
        memcpy(g_cam_cur_raw[v], cam, CAM_SIZE);

        if (sm5_is_valid_ptr(scene)) {
            void *fr = *(void * const *)(scene + SCENE_OFF_FRUSTUM + (uint32_t)v * 4u);
            if (sm5_is_valid_ptr(fr)) {
                g_snap_frustum_ptr[v] = fr;
                memcpy(g_frustum_cur_raw[v], fr, FRUSTUM_BYTES);
            }
        }

        /* Shot-cut guard: disallow lerp across camera teleports, cuts, or sudden snaps */
        if (g_cam_prev_valid) {
            const float *p = (const float *)g_cam_prev_raw[v];
            const float *c = (const float *)g_cam_cur_raw[v];
            float dex = c[1] - p[1], dey = c[2] - p[2], dez = c[3] - p[3];
            float dtx = c[5] - p[5], dty = c[6] - p[6], dtz = c[7] - p[7];
            float dist_eye_sq = dex * dex + dey * dey + dez * dez;
            float dist_tgt_sq = dtx * dtx + dty * dty + dtz * dtz;
            float dfov = fabsf(c[79] - p[79]);
            float dasp = fabsf(c[80] - p[80]);
            int32_t p_dp = *(const int32_t *)(g_cam_prev_raw[v] + CAM_OFF_DIST_PROJ);
            int32_t c_dp = *(const int32_t *)(g_cam_cur_raw[v] + CAM_OFF_DIST_PROJ);
            if (dist_eye_sq <= (300.0f * 300.0f) && dist_tgt_sq <= (300.0f * 300.0f) &&
                dfov <= 0.25f && dasp <= 0.01f && p_dp == c_dp) {
                float pfx = p[5] - p[1], pfy = p[6] - p[2], pfz = p[7] - p[3];
                float cfx = c[5] - c[1], cfy = c[6] - c[2], cfz = c[7] - c[3];
                float plen_sq = pfx * pfx + pfy * pfy + pfz * pfz;
                float clen_sq = cfx * cfx + cfy * cfy + cfz * cfz;
                int ang_ok = 1;
                if (plen_sq > 1e-4f && clen_sq > 1e-4f) {
                    float dot = pfx * cfx + pfy * cfy + pfz * cfz;
                    if (dot <= 0.0f || (dot * dot) < 0.25f * plen_sq * clen_sq)
                        ang_ok = 0;
                }
                if (ang_ok)
                    g_cam_interp_ok[v] = 1;
            }
        }
    }
    g_cam_cur_valid = 1;
}

int fps_cam_get_eye_xz(int view_idx, float *out_x, float *out_z)
{
    if (!g_cam_cur_valid || view_idx < 0 || view_idx >= g_fps_state.cam_num_views || view_idx >= 2)
        return 0;
    {
        const float *eye = (const float *)(g_cam_cur_raw[view_idx] + CAM_OFF_EYE);
        *out_x = eye[0];
        *out_z = eye[2];
    }
    return 1;
}

int fps_cam_apply_before_draw(float alpha, uint32_t flags)
{
    int did_any = 0;

    if ((flags & FPS_IFLAG_CAM) && g_cam_cur_valid) {
        uint8_t *view_ctx = g_va.fps.dat_view_ctx_ptr
            ? *(uint8_t * const *)(uintptr_t)g_va.fps.dat_view_ctx_ptr : NULL;
        uint8_t *scene = g_va.fps.dat_scene_ptr
            ? *(uint8_t * const *)(uintptr_t)g_va.fps.dat_scene_ptr : NULL;
        if (view_ctx && view_ctx == (uint8_t *)g_snap_view_ctx) {
            int v;
            for (v = 0; v < g_fps_state.cam_num_views && v < 2; v++) {
                uint8_t *cam = view_ctx + CAM_SLOT_BASE + (uint32_t)v * CAM_SLOT_STRIDE;
                if (!g_cam_interp_ok[v]) {
                    if (g_cam_dirty)
                        memcpy(cam, g_cam_cur_raw[v], CAM_SIZE);
                    continue;
                }
                {
                    const float *p = (const float *)g_cam_prev_raw[v];
                    const float *c = (const float *)g_cam_cur_raw[v];
                    float *d = (float *)cam;
                    float ux, uy, uz, ulen_sq;

                    /* eye (+0x04..+0x0F) */
                    d[1] = p[1] + (c[1] - p[1]) * alpha;
                    d[2] = p[2] + (c[2] - p[2]) * alpha;
                    d[3] = p[3] + (c[3] - p[3]) * alpha;
                    d[4] = c[4];

                    /* target (+0x14..+0x1F) */
                    d[5] = p[5] + (c[5] - p[5]) * alpha;
                    d[6] = p[6] + (c[6] - p[6]) * alpha;
                    d[7] = p[7] + (c[7] - p[7]) * alpha;
                    d[8] = c[8];

                    /* up (+0x24..+0x2F), renormalized */
                    ux = p[9]  + (c[9]  - p[9])  * alpha;
                    uy = p[10] + (c[10] - p[10]) * alpha;
                    uz = p[11] + (c[11] - p[11]) * alpha;
                    ulen_sq = ux * ux + uy * uy + uz * uz;
                    if (ulen_sq > 1e-6f) {
                        float inv = 1.0f / sqrtf(ulen_sq);
                        d[9]  = ux * inv;
                        d[10] = uy * inv;
                        d[11] = uz * inv;
                    } else {
                        d[9] = c[9]; d[10] = c[10]; d[11] = c[11];
                    }
                    d[12] = c[12];

                    /* near (+0x134), far (+0x138), fov (+0x13C), roll (+0x144) */
                    d[77] = p[77] + (c[77] - p[77]) * alpha;
                    d[78] = p[78] + (c[78] - p[78]) * alpha;
                    d[79] = p[79] + (c[79] - p[79]) * alpha;
                    d[81] = fps_lerp_angle(p[81], c[81], alpha);

                    /* Rebuild view, proj, view_proj via RG_ksg2_CCamera_Commit_R188 */
                    if (g_va.fps.fn_cam_commit)
                        ((pfn_cam_commit_t)(uintptr_t)g_va.fps.fn_cam_commit)(cam, 1u, 1u);

                    /* Rebuild inv_view (+0x158) */
                    if (g_va.fps.fn_mat4_inverse)
                        ((pfn_mat4_inv_t)(uintptr_t)g_va.fps.fn_mat4_inverse)(
                            (float *)(cam + CAM_OFF_INV_VIEW),
                            (const float *)(cam + CAM_OFF_VIEW));

                    /* Rebuild screen_xform (+0x1D8) = vp_mat * view_proj */
                    if (g_va.fixes.fn_mat4_multiply)
                        ((pfn_mat4_mul_t)(uintptr_t)g_va.fixes.fn_mat4_multiply)(
                            cam + CAM_OFF_SCREEN_XF,
                            cam + CAM_OFF_VP_MAT,
                            cam + CAM_OFF_VIEW_PROJ);

                    /* Sync scene frustum planes to interpolated view_proj (with pad if active) */
                    if (scene && scene == (uint8_t *)g_snap_scene && g_snap_frustum_ptr[v]) {
                        void *live_fr = *(void * const *)(scene + SCENE_OFF_FRUSTUM + (uint32_t)v * 4u);
                        if (live_fr == g_snap_frustum_ptr[v]) {
                            const float *vp = (const float *)(cam + CAM_OFF_VIEW_PROJ);
                            if ((flags & FPS_IFLAG_FRUSTUM_PAD) && g_fps_cfg.frustum_pad_deg > 0.05f) {
                                float pad_vp[16];
                                float k = fps_calc_frustum_pad_scale(d[79], g_fps_cfg.frustum_pad_deg);
                                fps_scale_vp_col01(pad_vp, vp, k);
                                fps_call_build_frustum(pad_vp, (float *)live_fr, 1u);
                            } else {
                                fps_call_build_frustum(vp, (float *)live_fr, 1u);
                            }
                        }
                    }

                    g_cam_dirty = 1;
                    did_any = 1;
                }
            }
        }
    } else if (g_cam_dirty) {
        fps_cam_restore_live();
    }

    return did_any;
}

void fps_cam_reproject_hud(int nviews)
{
    int v;
    for (v = 0; v < nviews && v < 2; v++)
        fps_call_update_per_player((uint32_t)v);
}

/* ---- Install ---- */

int fps_cam_install(void)
{
    int hooks_ok = 0;

    g_va_fn_build_frustum     = (uint32_t)g_va.fps.fn_build_frustum_planes;
    g_va_fn_update_per_player = (uint32_t)g_va.fps.fn_update_per_player;

    if (g_va.fps.va_frustum_build_1 && g_va.fps.fn_build_frustum_planes &&
        sm5_hook_patch_rel_call(g_va.fps.va_frustum_build_1,
                                (void *)fps_stub_build_frustum,
                                g_va.fps.fn_build_frustum_planes, NULL,
                                "fps.frustum_build_1"))
        hooks_ok++;
    if (g_va.fps.va_frustum_build_2 && g_va.fps.fn_build_frustum_planes &&
        sm5_hook_patch_rel_call(g_va.fps.va_frustum_build_2,
                                (void *)fps_stub_build_frustum,
                                g_va.fps.fn_build_frustum_planes, NULL,
                                "fps.frustum_build_2"))
        hooks_ok++;
    if (g_va.fps.va_frustum_build_3 && g_va.fps.fn_build_frustum_planes &&
        sm5_hook_patch_rel_call(g_va.fps.va_frustum_build_3,
                                (void *)fps_stub_build_frustum,
                                g_va.fps.fn_build_frustum_planes, NULL,
                                "fps.frustum_build_3"))
        hooks_ok++;
    if (g_va.fps.va_frustum_battle_call && g_va.fps.fn_battle_update_frustum &&
        sm5_hook_patch_rel_call(g_va.fps.va_frustum_battle_call,
                                (void *)fps_on_update_view_frustum,
                                g_va.fps.fn_battle_update_frustum, NULL,
                                "fps.frustum_battle"))
        hooks_ok++;

    SM5_LOGI("fps", "Camera/Frustum module armed (%d frustum hooks)", hooks_ok);
    return 1;
}
