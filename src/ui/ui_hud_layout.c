/* ============================================================================
 * ui_hud_layout.c - 4K 3D-Projected 2D Overlay Fixes (F1-F6) &
 *                   Ultrawide Battle HUD / Briefing / Frontend UI Layout (U1-U6)
 *
 * Zero hardcoded VAs: all engine functions, HUD panel globals & 16 routine
 * vtable pointers are resolved through `g_va.ui.*`.
 * ============================================================================ */
#include "ui_hud_layout.h"
#include "ui_resolution.h"
#include "platform/win_window.h"
#include "vfs/vfs_dispatch.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_exe_detect.h"
#include "sm5_offsets.h"
#include <stdio.h>
#include <string.h>

#define HDR_NONE             0xFFFFFFFFu

/* Per-EXE UI Routine object sizes populated from active profile in ui_hud_install()
 * (0 = unverified on this EXE -> safe skip in classification helpers). */
static sm5_ui_routine_sizes_t g_ui_sizes;

/* Expected bytes (masked where absolute addresses vary across EXEs) */
static const uint8_t k_exp_notice_flag[6] = { 0x81, 0xCF, 0x00, 0x00, 0x00, 0x10 };
static const uint8_t k_pat_notice_flag[6] = { 0x81, 0xCF, 0x00, 0x00, 0x00, 0x20 };
static const uint8_t k_exp_edge_flag[6]   = { 0x81, 0xCB, 0x00, 0x00, 0x00, 0x10 };
static const uint8_t k_pat_edge_flag[6]   = { 0x81, 0xCB, 0x00, 0x00, 0x00, 0x20 };
static const uint8_t k_exp_build_quada[6] = { 0x83, 0xEC, 0x4C, 0x56, 0x8B, 0xF0 };
static const uint8_t k_exp_name_glyphs[8] = { 0x83, 0xEC, 0x28, 0xA1, 0x00, 0x00, 0x00, 0x00 };
static const uint8_t k_msk_name_glyphs[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
static const uint8_t k_exp_name_en[8]     = { 0x83, 0xEC, 0x20, 0x53, 0x8B, 0x5C, 0x24, 0x28 };
static const uint8_t k_exp_pbox_rect[8]   = { 0xF2, 0x0F, 0x10, 0x0D, 0x00, 0x00, 0x00, 0x00 };
static const uint8_t k_msk_pbox_rect[8]   = { 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
static const uint8_t k_exp_subobj_loop[5] = { 0x3B, 0x45, 0x04, 0x74, 0x10 };
static const uint8_t k_exp_build_full[6]  = { 0x83, 0xEC, 0x44, 0x56, 0x8B, 0xF0 };
static const uint8_t k_exp_build_corn[6]  = { 0x83, 0xEC, 0x28, 0x56, 0x8B, 0xF0 };
static const uint8_t k_exp_emit_scaled[6] = { 0x83, 0xEC, 0x44, 0x56, 0x8B, 0xF0 };
static const uint8_t k_exp_scissor_draw[6]= { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8 };
static const uint8_t k_exp_project_camp[6]= { 0x81, 0xEC, 0x98, 0x00, 0x00, 0x00 };

/* ---- Parameters ---- */
static const char *const k_ui_mode_names[]   = { "stretch", "center_16_9", "edge_anchored" };
static const char *const k_menu_mode_names[] = { "stretch", "center_16_9", "edge_anchored", "follow_hud" };

static struct {
    int ui_mode;        /* 0=stretch, 1=16:9 center, 2=edge-anchored */
    int menu_mode;      /* 0=stretch, 1=16:9 center, 2=edge-anchored, 3=follow ui_mode */
    int frontend_adapt; /* 1=adapt all 16 frontend IRoutines + Loading + Movie + ChallengePause */
    int log_ranges;     /* 1=log first-seen frontend ranges (debug) */
} g_hud_cfg = { 2, 3, 1, 0 };

/* ---- Cached scale & active draw transform ---- */
static int          g_cur_w          = 1280;
static int          g_cur_h          = 720;
static int          g_res_ready      = 0;
static float        g_canvas_sx      = 1.0f;
static float        g_canvas_sy      = 1.0f;
static float        g_ui_s           = 1.0f;
static float        g_scale_x        = 1.0f;
static float        g_scale_y        = 1.0f;
static volatile int g_ui_active      = 0;
static float        g_ui_cx_c        = 0.0f;
static float        g_ui_cx_r        = 0.0f;
static float        g_ui_cy_c        = 0.0f;
static float        g_ui_cy_b        = 0.0f;
static float        g_hdr_ax         = 1.0f;
static float        g_hdr_bx         = 0.0f;

static float        g_draw_xs        = 1.0f;
static float        g_draw_ys        = 1.0f;
static float        g_draw_cx        = 0.0f;
static float        g_draw_cy        = 0.0f;
static int          g_draw_fullw     = 0;
static uintptr_t    g_draw_hdr_base  = 0u;

static uintptr_t    g_f6_pbox_done_va = 0u;
static uintptr_t    g_subobj_cont_va  = 0u;
static uintptr_t    g_subobj_skip_va  = 0u;
static void        *g_tramp_proj_camp = NULL;

static int effective_menu_mode(void)
{
    if (g_hud_cfg.menu_mode >= 0 && g_hud_cfg.menu_mode <= 2)
        return g_hud_cfg.menu_mode;
    return g_hud_cfg.ui_mode;
}

static void refresh_scale_cache(void)
{
    int w = g_cur_w > 0 ? g_cur_w : 1280;
    int h = g_cur_h > 0 ? g_cur_h : 720;
    float csx = (float)((double)w / 1280.0);
    float csy = (float)((double)h / 720.0);
    float s   = (csx < csy) ? csx : csy;

    g_canvas_sx = csx;
    g_canvas_sy = csy;
    g_ui_s      = s;

    if (g_hud_cfg.ui_mode != 0) {
        g_scale_x = s;
        g_scale_y = s;
    } else {
        g_scale_x = csx;
        g_scale_y = csy;
    }

    g_ui_cx_c = 0.5f * ((float)w - 1280.0f * s);
    g_ui_cx_r = (float)w - 1280.0f * s;
    g_ui_cy_c = 0.5f * ((float)h - 720.0f * s);
    g_ui_cy_b = (float)h - 720.0f * s;

    {
        float l2 = 224.0f * s;
        float r2 = 1088.0f * s + g_ui_cx_r;
        g_hdr_ax = (r2 - l2) * (1.0f / 864.0f);
        g_hdr_bx = l2 - 224.0f * g_hdr_ax;
    }

    g_draw_xs       = csx;
    g_draw_ys       = csy;
    g_draw_cx       = 0.0f;
    g_draw_cy       = 0.0f;
    g_draw_fullw    = 0;
    g_draw_hdr_base = 0u;

    __asm__ __volatile__("" ::: "memory");
    g_ui_active = ((g_hud_cfg.ui_mode != 0 || effective_menu_mode() != 0) &&
                   (int64_t)w * 9 != (int64_t)h * 16) ? 1 : 0;

    /* Sync RVG_fCamAspect_R184 (.rdata float) + live briefing camera aspect */
    if (g_res_ready && h > 0 && g_va.ui.dat_cam_aspect) {
        float aspect = (g_hud_cfg.ui_mode != 0 || effective_menu_mode() != 0)
                     ? (float)((double)w / (double)h)
                     : (float)(16.0 / 9.0);
        float *p_const = (float *)g_va.ui.dat_cam_aspect;
        DWORD old;
        if (VirtualProtect(p_const, 4, PAGE_READWRITE, &old)) {
            *p_const = aspect;
            VirtualProtect(p_const, 4, old, &old);
        }
        if (g_va.ui.dat_fe_scene_coord) {
            char *sc = *(char * const *)g_va.ui.dat_fe_scene_coord;
            if (sm5_is_valid_ptr(sc))
                *(float *)(sc + SM5_OFF_FESC_CAM_ASPECT) = aspect;
        }
    }
}

static void on_hud_param_changed(const sm5_param_t *p)
{
    (void)p;
    refresh_scale_cache();
}

static const sm5_param_t k_hud_params[] = {
    { "HUD", "UltrawideMode", "SM5RES_UI", "Battle HUD Aspect Mode",
      "stretch (stock) / center_16_9 safe-zone / edge_anchored (recommended)",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hud_cfg.ui_mode,
      0, 2, 0, 2, 1, NULL, k_ui_mode_names, 3, NULL, NULL, on_hud_param_changed },
    { "HUD", "MenuMode", "SM5RES_MENU", "Briefing & Menu Aspect Mode",
      "follow_hud (default) or override independently from battle HUD",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hud_cfg.menu_mode,
      0, 3, 0, 3, 1, NULL, k_menu_mode_names, 4, NULL, NULL, on_hud_param_changed },
    { "HUD", "FrontendAdapt", "SM5RES_RT", "Adapt Frontend & Loading Screens",
      "Adapt all 16 frontend menus, loading screens, challenge pause & movie subtitles",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hud_cfg.frontend_adapt,
      0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "HUD", "LogRanges", "SM5RES_RTLOG", "Log Frontend Range Hits",
      "Debug: log first-seen (routine_type, offset) UI ranges",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hud_cfg.log_ranges,
      0, 0, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
};

void ui_hud_register_params(void)
{
    sm5_param_register_list(k_hud_params, SM5_ARRAY_LEN(k_hud_params));
}

void ui_hud_on_resolution_changed(int w, int h, int list_ready)
{
    g_cur_w     = w > 0 ? w : 1280;
    g_cur_h     = h > 0 ? h : 720;
    g_res_ready = list_ready;
    refresh_scale_cache();
}

/* ---- Engine 2D Quad Emission Helpers ---- */
typedef struct emit_quad_args_s {
    float   *xy;
    void    *dev;
    float   *uvq;
    uint32_t color;
    float    depth;
    uintptr_t fn;
} emit_quad_args_t;

static int call_emit_tex_quad(float *xy, void *dev, float *uvq, uint32_t color, float depth)
{
    emit_quad_args_t a;
    emit_quad_args_t *ap = &a;
    int ret;

    a.xy    = xy;
    a.dev   = dev;
    a.uvq   = uvq;
    a.color = color;
    a.depth = depth;
    a.fn    = g_va.ui.fn_emit_tex_quad;

    __asm__ __volatile__(
        "push esi\n\t"
        "push dword ptr [ecx+16]\n\t"
        "push dword ptr [ecx+12]\n\t"
        "push dword ptr [ecx+8]\n\t"
        "mov  eax, [ecx+0]\n\t"
        "mov  esi, [ecx+4]\n\t"
        "mov  edx, [ecx+20]\n\t"
        "call edx\n\t"
        "pop  esi\n\t"
        : "=a"(ret), "+c"(ap)
        : "m"(a)
        : "edx", "memory", "cc",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7"
    );
    return ret;
}

typedef struct emit_squad_args_s {
    float       *xy8;
    void        *dev;
    const float *uv8;
    const void  *colors16;
    float        depth;
    uintptr_t    fn;
} emit_squad_args_t;

static void call_emit_screen_quad(float *xy8, void *dev, const float *uv8,
                                  const void *colors16, float depth)
{
    emit_squad_args_t a;
    emit_squad_args_t *ap = &a;

    a.xy8      = xy8;
    a.dev      = dev;
    a.uv8      = uv8;
    a.colors16 = colors16;
    a.depth    = depth;
    a.fn       = g_va.ui.fn_emit_screen_quad;

    __asm__ __volatile__(
        "push esi\n\t"
        "push dword ptr [ecx+16]\n\t"
        "push dword ptr [ecx+8]\n\t"
        "mov  eax, [ecx+12]\n\t"
        "mov  esi, [ecx+4]\n\t"
        "mov  edx, [ecx+20]\n\t"
        "mov  ecx, [ecx+0]\n\t"
        "call edx\n\t"
        "pop  esi\n\t"
        : "+c"(ap)
        : "m"(a)
        : "eax", "edx", "memory", "cc",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7"
    );
}

/* ---- F3: RG_CPrimSprt_BuildQuadAnchorScale_R183 (0x566DE0) ---- */
static int __attribute__((stdcall, used, noinline))
build_quad_anchor_impl(const float *rect, const float *uv, void *dev,
                       uint32_t color, float depth)
{
    float xy[8], uvq[8];
    uint32_t flags = *(const uint32_t *)((const uint8_t *)uv - 8);
    float x0 = rect[0], y0 = rect[1], x1, y1;

    if (flags & 0x20000000u) {
        x1 = rect[2];
        y1 = rect[3];
    } else {
        x1 = x0 + (rect[2] - x0) * g_scale_x;
        y1 = y0 + (rect[3] - y0) * g_scale_y;
    }

    xy[0] = x0; xy[1] = y0;
    xy[2] = x1; xy[3] = y0;
    xy[4] = x0; xy[5] = y1;
    xy[6] = x1; xy[7] = y1;

    uvq[0] = uv[0]; uvq[1] = uv[1];
    uvq[2] = uv[2]; uvq[3] = uv[1];
    uvq[4] = uv[0]; uvq[5] = uv[3];
    uvq[6] = uv[2]; uvq[7] = uv[3];

    return call_emit_tex_quad(xy, dev, uvq, color, depth);
}

static void __attribute__((naked)) hook_build_quad_anchor(void)
{
    __asm__ __volatile__(
        "push dword ptr [esp+12]\n\t"
        "push dword ptr [esp+12]\n\t"
        "push dword ptr [esp+12]\n\t"
        "push edi\n\t"
        "push eax\n\t"
        "call %P0\n\t"
        "ret\n\t"
        : : "i"(build_quad_anchor_impl)
    );
}

/* ---- F4: RG_HudPanelD5E0_BuildHealthBar_R181 (0x563C40) ---- */
static uint32_t __attribute__((stdcall, used, noinline))
build_health_bar_impl(const float *anchor, const char *entity,
                      int *view_ctx, int color_row)
{
    uint32_t *cnt_ptr = (uint32_t *)((char *)view_ctx + g_ui_sizes.hud_bar_count_off);
    uint32_t idx = *cnt_ptr;
    float max_w, cur_w, ax, ay, az, f_x, bx0, by0;
    float *s0, *s1, *s2;
    uint32_t color;

    if (idx >= 150u)
        return idx;

    max_w = (float)(int)(*(const float *)(entity + 0x100)) * 0.2f;
    cur_w = (float)(int)(*(const float *)(entity + 0x104)) * 0.2f;

    ax = anchor[0];
    ay = anchor[1];
    az = anchor[2];
    if (az == 1.0f)
        az = (float)((double)az - 0.0001);

    /* Center overhead health bar on anchor.x (the 3D-projected head center) with
     * symmetrical 1*scale borders across all languages, resolutions & aspect ratios. */
    f_x = ax - (max_w * 0.5f) * g_scale_x;
    bx0 = f_x - 1.0f * g_scale_x;
    by0 = ay  - 1.0f * g_scale_y;

    s0 = (float *)&view_ctx[39 * idx + 1];
    s1 = s0 + 13;
    s2 = s0 + 26;

    s0[8]  = bx0;  s0[9]  = by0;  s0[10] = bx0 + max_w + 2.0f; s0[11] = by0 + 5.0f; s0[12] = az;
    s1[8]  = f_x;  s1[9]  = ay;   s1[10] = f_x + max_w;        s1[11] = ay + 3.0f;  s1[12] = az;
    s2[8]  = f_x;  s2[9]  = ay;   s2[10] = f_x + cur_w;        s2[11] = ay + 3.0f;  s2[12] = az;

    color = ((const uint32_t *)g_va.ui.dat_bar_colors)[color_row];
    ((uint32_t *)s2)[7] = color;

    *cnt_ptr = idx + 1u;
    return color;
}

/* Proven LTCG requirement: original 0x563C40 leaves XMM7 untouched and caller
 * RG_HudPanelD5E0_UpdateOverlays_R181 (0x563062) keeps XMM7 == 0.0f across loop. */
static void __attribute__((naked)) hook_build_health_bar(void)
{
    __asm__ __volatile__(
        "sub  esp, 16\n\t"
        "movups [esp], xmm7\n\t"
        "push dword ptr [esp+20]\n\t"
        "push esi\n\t"
        "push ecx\n\t"
        "push edx\n\t"
        "call %P0\n\t"
        "movups xmm7, [esp]\n\t"
        "add  esp, 16\n\t"
        "ret  4\n\t"
        : : "i"(build_health_bar_impl)
    );
}

/* ---- F5: RG_HudPanelD5E0_BuildNameGlyphs_R181 (0x563E60) ---- */
static uint32_t __attribute__((stdcall, used, noinline))
hook_build_name_glyphs(char *panel, const float *anchor, uint32_t str_idx,
                       int color_row, uint32_t alpha)
{
    const char *tex_ctx = *(const char * const *)g_va.ui.dat_uitex_ctx_ptr;
    int n_glyphs = (int)*(const uint8_t *)(tex_ctx + str_idx + 0xCA6u);
    uint32_t color = (((const uint32_t *)g_va.ui.dat_name_colors)[color_row] & 0x00FFFFFFu) |
                     ((alpha & 0xFFu) << 24);
    float fx, fy, az, step_x;
    uint32_t last = color;
    int i;

    if (n_glyphs <= 0)
        return color;

    step_x = 28.0f * g_scale_x;
    fx = anchor[0] - (float)n_glyphs * (14.0f * g_scale_x);
    fy = anchor[1] - 29.0f * g_scale_y;
    az = anchor[2];
    if (az == 1.0f)
        az = (float)((double)az - 0.0001);

    for (i = 0; i < n_glyphs; i++) {
        uint32_t slot = *(uint32_t *)(panel + 0xD5BCu);
        float *g;
        uint32_t code;
        float u0, v0;

        if (slot >= 0x258u)
            break;
        g = (float *)(panel + 0x5B6Cu + slot * 52u);
        code = *(const uint16_t *)(tex_ctx + 2u * ((uint32_t)i + 4u * str_idx) + 86u);
        u0 = (float)(code & 0x3Fu) * 0.015625f;
        v0 = (float)(code >> 6) * 0.015625f;

        g[3]  = u0;
        g[4]  = v0;
        g[5]  = u0 + 0.015625f;
        g[6]  = v0 + 0.015625f;
        ((uint32_t *)g)[7] = color;
        g[8]  = fx;
        g[9]  = fy;
        g[10] = fx + 28.0f;
        g[11] = fy + 28.0f;
        g[12] = az;

        last = (((uint32_t *)g)[1] & 0x0FFFFFFFu) | 0x10000000u;
        ((uint32_t *)g)[1] = last;
        *(uint32_t *)(panel + 0xD5BCu) = slot + 1u;
        fx += step_x;
    }
    return last;
}

/* ---- F5-EN: EN single-sprite BuildName (0x00563320) ----
 * Stock EN draws pre-rendered left-aligned name_e.lzp sprites (200x32 in tex[0..4]
 * for str_idx <= 0x14B, 256x32 in tex[5] for 0x14C..0x18B) starting at anchor.x
 * and computes pos_y = anchor.y - 32.0 * (H / 720.0) - 1.0. Because every name is
 * left-aligned inside a wide fixed cell (ink width 61..251 px), naively drawing at
 * anchor.x shifts officer names far right of their heads, while subtracting half the
 * cell width would shift short names far left.
 *
 * We scan the loaded LINKDATA name atlas once via a VFS post-load observer (supporting
 * both vanilla LZP2-compressed GT1G DXT5 and any future translated/modded/HD G1T) to
 * measure each str_idx's exact ink center g_en_name_cx[str_idx] in 720p virtual px.
 * Per-frame cost is a single array lookup: pos_x = anchor.x - cx * g_scale_x. */
#define EN_NAME_MAX_IDX       396u /* 0x14C (332) + 64 cells in tex[5] */
#define EN_NAME_LZP2_MAGIC    0x32505A4Cu /* "LZP2" */
#define EN_NAME_GT1G_MAGIC    0x47315447u /* "GT1G" */
#define EN_NAME_ALPHA_THRESH  16u
#define EN_NAME_MAX_BUF       (64u * 1024u * 1024u)

static float         g_en_name_cx[EN_NAME_MAX_IDX];
static volatile LONG g_en_name_cx_ready = 0;

static int en_name_lzp2_decompress(uint8_t *dst, uint32_t dst_cap,
                                   const uint8_t *src, uint32_t src_len,
                                   uint32_t *out_written)
{
    const uint8_t *p, *src_end;
    uint8_t *d = dst;
    uint8_t *d_end = dst + dst_cap;

    if (src_len <= 16u)
        return 0;

    p = src + 16u;
    src_end = src + src_len;

    while (p < src_end) {
        uint8_t ctrl = *p++;
        if (ctrl == 0u)
            break;
        if (ctrl & 0x80u) {
            uint32_t lo, dist, cnt;
            const uint8_t *s;
            if (p >= src_end)
                return 0;
            lo   = (uint32_t)*p++;
            dist = (lo | (((uint32_t)(ctrl & 7u)) << 8)) + 1u;
            cnt  = (((uint32_t)ctrl >> 3) & 0xFu) + 3u;
            if ((uint32_t)(d - dst) < dist || (uint32_t)(d_end - d) < cnt)
                return 0;
            s = d - dist;
            if (dist >= cnt) {
                memcpy(d, s, cnt);
                d += cnt;
            } else {
                while (cnt--)
                    *d++ = *s++;
            }
        } else if (ctrl & 0x40u) {
            uint32_t lo, run;
            uint8_t fill;
            if ((uint32_t)(src_end - p) < 2u)
                return 0;
            lo   = (uint32_t)p[0];
            fill = p[1];
            p   += 2;
            run  = (((uint32_t)(ctrl & 0x3Fu)) << 8) + lo + 4u;
            if ((uint32_t)(d_end - d) < run)
                return 0;
            memset(d, fill, run);
            d += run;
        } else {
            uint32_t cnt = (uint32_t)ctrl;
            if ((uint32_t)(src_end - p) < cnt || (uint32_t)(d_end - d) < cnt)
                return 0;
            memcpy(d, p, cnt);
            p += cnt;
            d += cnt;
        }
    }
    if (out_written)
        *out_written = (uint32_t)(d - dst);
    return 1;
}

static void en_name_scan_dxt5_cell(const uint8_t *tex_data, uint32_t w, uint32_t h,
                                   uint32_t x0, uint32_t y0, uint32_t cw, uint32_t ch,
                                   uint32_t *out_min_x, uint32_t *out_max_x)
{
    uint32_t bw = w >> 2;
    uint32_t bx0 = x0 >> 2;
    uint32_t bx1 = (x0 + cw + 3u) >> 2;
    uint32_t by0 = y0 >> 2;
    uint32_t by1 = (y0 + ch + 3u) >> 2;
    uint32_t min_x = cw, max_x = 0u;
    int found = 0;
    uint32_t bx, by;

    if (bx1 > bw) bx1 = bw;
    if (by1 > (h >> 2)) by1 = h >> 2;

    for (by = by0; by < by1; by++) {
        for (bx = bx0; bx < bx1; bx++) {
            const uint8_t *blk = tex_data + (by * bw + bx) * 16u;
            uint8_t a0 = blk[0], a1 = blk[1];
            uint64_t bits;
            uint8_t lut[8];
            uint32_t py, px;

            bits = (uint64_t)blk[2]        | ((uint64_t)blk[3] << 8)  |
                   ((uint64_t)blk[4] << 16) | ((uint64_t)blk[5] << 24) |
                   ((uint64_t)blk[6] << 32) | ((uint64_t)blk[7] << 40);
            if (a0 == 0u && a1 == 0u && bits == 0u)
                continue;

            lut[0] = a0;
            lut[1] = a1;
            if (a0 > a1) {
                lut[2] = (uint8_t)((6u * a0 + 1u * a1) / 7u);
                lut[3] = (uint8_t)((5u * a0 + 2u * a1) / 7u);
                lut[4] = (uint8_t)((4u * a0 + 3u * a1) / 7u);
                lut[5] = (uint8_t)((3u * a0 + 4u * a1) / 7u);
                lut[6] = (uint8_t)((2u * a0 + 5u * a1) / 7u);
                lut[7] = (uint8_t)((1u * a0 + 6u * a1) / 7u);
            } else {
                lut[2] = (uint8_t)((4u * a0 + 1u * a1) / 5u);
                lut[3] = (uint8_t)((3u * a0 + 2u * a1) / 5u);
                lut[4] = (uint8_t)((2u * a0 + 3u * a1) / 5u);
                lut[5] = (uint8_t)((1u * a0 + 4u * a1) / 5u);
                lut[6] = 0u;
                lut[7] = 255u;
            }

            for (py = 0u; py < 4u; py++) {
                uint32_t gy = (by << 2) + py;
                int y_in = (gy >= y0 && gy < y0 + ch);
                for (px = 0u; px < 4u; px++) {
                    uint8_t alpha = lut[bits & 7u];
                    bits >>= 3;
                    if (y_in && alpha > EN_NAME_ALPHA_THRESH) {
                        uint32_t gx = (bx << 2) + px;
                        if (gx >= x0 && gx < x0 + cw) {
                            uint32_t lx = gx - x0;
                            if (!found || lx < min_x) min_x = lx;
                            if (!found || lx > max_x) max_x = lx;
                            found = 1;
                        }
                    }
                }
            }
        }
    }

    *out_min_x = found ? min_x : cw;
    *out_max_x = found ? max_x : 0u;
}

static void en_name_scan_rgba_cell(const uint8_t *tex_data, uint32_t w,
                                   uint32_t x0, uint32_t y0, uint32_t cw, uint32_t ch,
                                   uint32_t *out_min_x, uint32_t *out_max_x)
{
    uint32_t min_x = cw, max_x = 0u;
    int found = 0;
    uint32_t y, x;

    for (y = 0u; y < ch; y++) {
        const uint8_t *row = tex_data + ((y0 + y) * w + x0) * 4u;
        for (x = 0u; x < cw; x++) {
            if (row[x * 4u + 3u] > EN_NAME_ALPHA_THRESH) {
                if (!found || x < min_x) min_x = x;
                if (!found || x > max_x) max_x = x;
                found = 1;
            }
        }
    }
    *out_min_x = found ? min_x : cw;
    *out_max_x = found ? max_x : 0u;
}

static void en_name_parse_g1t(const uint8_t *g1t, uint32_t g1t_len)
{
    uint32_t magic, tbl_off, num_tex, t, s;
    uint32_t measured = 0u;
    float cx_tmp[EN_NAME_MAX_IDX];

    if (g1t_len < 0x20u)
        return;
    memcpy(&magic, g1t, 4u);
    if (magic != EN_NAME_GT1G_MAGIC)
        return;
    memcpy(&tbl_off, g1t + 12u, 4u);
    memcpy(&num_tex, g1t + 16u, 4u);
    if (num_tex < 6u || tbl_off >= g1t_len || num_tex > (g1t_len - tbl_off) / 4u)
        return;

    for (s = 0u; s < EN_NAME_MAX_IDX; s++)
        cx_tmp[s] = (s <= 0x14Bu) ? 100.0f : 128.0f;

    for (t = 0u; t < 6u; t++) {
        uint32_t rel_off, base, data_off, w, h, needed;
        uint8_t fmt, wh;
        uint32_t cols, rows, cell_w_virt, cell_w_tex, cell_h_tex;
        uint32_t r, c;
        float to_virt;

        memcpy(&rel_off, g1t + tbl_off + t * 4u, 4u);
        if (rel_off > g1t_len - tbl_off || (g1t_len - tbl_off - rel_off) < 8u)
            continue;
        base = tbl_off + rel_off;
        fmt  = g1t[base + 1u];
        wh   = g1t[base + 2u];
        if ((wh & 0xFu) > 13u || (wh >> 4) > 13u)
            continue;
        w = 1u << (wh & 0xFu);
        h = 1u << (wh >> 4);
        if (w < 64u || h < 64u)
            continue;
        data_off = base + 8u;

        if (fmt == 0x08u) {
            needed = (w >> 2) * (h >> 2) * 16u;
        } else if (fmt == 0x01u || fmt == 0x02u) {
            needed = w * h * 4u;
        } else {
            continue;
        }
        if (needed > g1t_len - data_off)
            continue;

        cols        = (t < 5u) ? 5u : 4u;
        rows        = 16u;
        cell_w_virt = (t < 5u) ? 200u : 256u;
        cell_w_tex  = (cell_w_virt * w) / 1024u;
        cell_h_tex  = (32u * h) / 512u;
        to_virt     = 1024.0f / (float)w;

        for (r = 0u; r < rows; r++) {
            for (c = 0u; c < cols; c++) {
                uint32_t idx = (t < 5u) ? (t * 80u + r * 5u + c)
                                        : (0x14Cu + r * 4u + c);
                uint32_t min_x = cell_w_tex, max_x = 0u;
                if (idx >= EN_NAME_MAX_IDX)
                    continue;
                if (fmt == 0x08u) {
                    en_name_scan_dxt5_cell(g1t + data_off, w, h,
                                           c * cell_w_tex, r * cell_h_tex,
                                           cell_w_tex, cell_h_tex,
                                           &min_x, &max_x);
                } else {
                    en_name_scan_rgba_cell(g1t + data_off, w,
                                           c * cell_w_tex, r * cell_h_tex,
                                           cell_w_tex, cell_h_tex,
                                           &min_x, &max_x);
                }
                if (min_x <= max_x && max_x < cell_w_tex) {
                    cx_tmp[idx] = 0.5f * (float)(min_x + max_x) * to_virt;
                    measured++;
                }
            }
        }
    }

    if (measured > 0u) {
        memcpy(g_en_name_cx, cx_tmp, sizeof(g_en_name_cx));
        __atomic_store_n(&g_en_name_cx_ready, 1, __ATOMIC_RELEASE);
        SM5_LOGI("hud", "EN name atlas metrics scanned (%u/%u glyphs, entry=%u)",
                 measured, EN_NAME_MAX_IDX, g_ui_sizes.hud_name_entry_id);
    }
}

static int en_name_is_readable(const void *ptr, uint32_t len)
{
    uintptr_t cur = (uintptr_t)ptr;
    uint32_t rem = len;

    if (!sm5_is_valid_ptr(ptr) || len == 0u)
        return 0;

    while (rem > 0u) {
        MEMORY_BASIC_INFORMATION mbi;
        uintptr_t base, avail;
        DWORD prot;

        if (VirtualQuery((LPCVOID)cur, &mbi, sizeof(mbi)) != sizeof(mbi))
            return 0;
        prot = mbi.Protect & 0xFFu;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD) ||
            prot == PAGE_NOACCESS)
            return 0;
        base = (uintptr_t)mbi.BaseAddress;
        if (cur < base || (cur - base) >= (uintptr_t)mbi.RegionSize)
            return 0;
        avail = (uintptr_t)mbi.RegionSize - (cur - base);
        if (avail >= (uintptr_t)rem)
            return 1;
        cur += avail;
        rem -= (uint32_t)avail;
    }
    return 1;
}

static void en_name_vfs_post_load(void *p_result, int entry_id)
{
    const uint8_t *buf;
    uint32_t magic;

    if (!p_result || g_ui_sizes.hud_name_entry_id == 0u ||
        (uint32_t)entry_id != g_ui_sizes.hud_name_entry_id)
        return;
    if (__atomic_load_n(&g_en_name_cx_ready, __ATOMIC_ACQUIRE))
        return;
    if (!en_name_is_readable(p_result, 16u))
        return;

    buf = (const uint8_t *)p_result;
    memcpy(&magic, buf, 4u);

    if (magic == EN_NAME_LZP2_MAGIC) {
        uint32_t uncomp_size = 0u, comp_size = 0u, written = 0u;
        uint8_t *tmp;
        memcpy(&uncomp_size, buf + 8u, 4u);
        memcpy(&comp_size,   buf + 12u, 4u);
        if (uncomp_size < 0x40u || uncomp_size > EN_NAME_MAX_BUF ||
            comp_size == 0u || comp_size > EN_NAME_MAX_BUF)
            return;
        if (!en_name_is_readable(buf, 16u + comp_size))
            return;
        tmp = (uint8_t *)HeapAlloc(GetProcessHeap(), 0u, uncomp_size);
        if (!tmp)
            return;
        if (en_name_lzp2_decompress(tmp, uncomp_size, buf, 16u + comp_size, &written))
            en_name_parse_g1t(tmp, written);
        HeapFree(GetProcessHeap(), 0u, tmp);
    } else if (magic == EN_NAME_GT1G_MAGIC) {
        uint32_t file_size = 0u;
        memcpy(&file_size, buf + 8u, 4u);
        if (file_size >= 0x40u && file_size <= EN_NAME_MAX_BUF &&
            en_name_is_readable(buf, file_size))
            en_name_parse_g1t(buf, file_size);
    }
}

typedef struct build_name_sprite_args_s {
    void        *tex_ctx;
    const float *pos_xy;
    const float *size_xy;
    uint32_t     color_idx;
    uint32_t     alpha;
    uint32_t     flag_nibble;
    uint32_t     az_bits;
    uint32_t     str_idx;
    void        *slot;
    uintptr_t    fn;
} build_name_sprite_args_t;

static void __attribute__((stdcall, used, noinline))
build_name_en_impl(char *panel, const float *anchor, uint32_t str_idx,
                   uint32_t color_row, uint32_t alpha)
{
    uint32_t *cnt_ptr = (uint32_t *)(panel + g_ui_sizes.hud_bar_count_off + 4u);
    uint32_t idx = *cnt_ptr;
    float pos_xy[2];
    float size_xy[2];
    float cx;
    build_name_sprite_args_t a;
    build_name_sprite_args_t *ap = &a;

    if (idx >= 150u)
        return;

    size_xy[0] = (str_idx <= 0x14Bu) ? 200.0f : 256.0f;
    size_xy[1] = 32.0f;
    if (__atomic_load_n(&g_en_name_cx_ready, __ATOMIC_ACQUIRE) && str_idx < EN_NAME_MAX_IDX)
        cx = g_en_name_cx[str_idx];
    else
        cx = size_xy[0] * 0.5f;
    pos_xy[0]  = anchor[0] - cx * g_scale_x;
    pos_xy[1]  = anchor[1] - 33.0f * g_scale_y;

    a.tex_ctx     = *(void * const *)g_va.ui.dat_uitex_ctx_ptr;
    if (!a.tex_ctx)
        return;
    a.pos_xy      = pos_xy;
    a.size_xy     = size_xy;
    a.color_idx   = (color_row < 3u) ? (9u + color_row) : 9u;
    a.alpha       = alpha;
    a.flag_nibble = 1u;
    memcpy(&a.az_bits, &anchor[2], 4u);
    a.str_idx     = str_idx;
    a.slot        = panel + 0x5B6Cu + idx * 0x34u;
    a.fn          = g_va.ui.fn_build_name_sprite;

    __asm__ __volatile__(
        "push dword ptr [edx+24]\n\t"
        "push dword ptr [edx+20]\n\t"
        "push dword ptr [edx+16]\n\t"
        "push dword ptr [edx+12]\n\t"
        "push dword ptr [edx+8]\n\t"
        "push dword ptr [edx+4]\n\t"
        "push dword ptr [edx+0]\n\t"
        "mov  eax, dword ptr [edx+28]\n\t"
        "mov  ecx, dword ptr [edx+32]\n\t"
        "call dword ptr [edx+36]\n\t"
        : "+d"(ap)
        : "m"(a)
        : "eax", "ecx", "memory", "cc",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7"
    );

    *cnt_ptr = idx + 1u;
}

/* Proven liveness: sole caller EN 0x562531 immediately executes `xorps xmm7, xmm7`
 * at 0x562536 and xmm0..6 are dead; 0 XMM save/restore required. */
static void __attribute__((naked)) hook_build_name_en(void)
{
    __asm__ __volatile__(
        "push dword ptr [esp+12]\n\t"
        "push dword ptr [esp+12]\n\t"
        "push dword ptr [esp+12]\n\t"
        "push edi\n\t"
        "push esi\n\t"
        "call %P0\n\t"
        "ret  12\n\t"
        : : "i"(build_name_en_impl)
    );
}

/* ---- F6: RG_ProjectPlayerToScreenBox_R129 (0x564613 -> 0x564686) ---- */
static void __attribute__((stdcall, used, noinline))
pbox_rect_impl(float *box, float ax, float ay, float az)
{
    float x0 = ax - 44.0f * g_scale_x;
    float y0 = ay - 44.0f * g_scale_y;
    box[8]  = x0;
    box[9]  = y0;
    box[10] = x0 + 88.0f;
    box[11] = y0 + 88.0f;
    if (az == 1.0f)
        az = (float)((double)az - 0.0001);
    box[12] = az;
}

/* 0x564686 immediately stores CL and returns (`retn 4`); XMM0-7 are dead after here. */
static void __attribute__((naked)) hook_pbox_rect(void)
{
    __asm__ __volatile__(
        "push ecx\n\t"
        "sub  esp, 12\n\t"
        "movss dword ptr [esp+8], xmm0\n\t"
        "movss dword ptr [esp+4], xmm3\n\t"
        "movss dword ptr [esp+0], xmm2\n\t"
        "push ebx\n\t"
        "call %P[fn]\n\t"
        "pop  ecx\n\t"
        "jmp  dword ptr [%P[done]]\n\t"
        : : [fn]"i"(pbox_rect_impl),
            [done]"i"(&g_f6_pbox_done_va)
    );
}

/* ---- U1-U6: Ultrawide Battle HUD, Briefing & All-Frontend Layout ---- */
enum { UI_ANCHOR_LEFT = 0, UI_ANCHOR_CENTER = 1, UI_ANCHOR_RIGHT = 2 };
enum { UI_VANCHOR_TOP = 0, UI_VANCHOR_CENTER = 1, UI_VANCHOR_BOTTOM = 2 };

static inline void set_ui_transform(int h_anchor, int v_anchor, int stretch_fullw)
{
    if (g_hud_cfg.ui_mode == 0) {
        g_draw_xs       = g_canvas_sx;
        g_draw_ys       = g_canvas_sy;
        g_draw_cx       = 0.0f;
        g_draw_cy       = 0.0f;
        g_draw_fullw    = 0;
        g_draw_hdr_base = 0u;
        return;
    }
    if (g_hud_cfg.ui_mode == 1) {
        h_anchor = UI_ANCHOR_CENTER;
        v_anchor = UI_VANCHOR_CENTER;
    } else if (v_anchor == UI_VANCHOR_BOTTOM && g_va.ui.dat_hud_status &&
               ((const uint32_t *)g_va.ui.dat_hud_status)[1] != 0u) {
        v_anchor = UI_VANCHOR_CENTER;
    }

    g_draw_xs       = g_ui_s;
    g_draw_ys       = g_ui_s;
    g_draw_cx       = (h_anchor == UI_ANCHOR_LEFT)   ? 0.0f :
                      (h_anchor == UI_ANCHOR_CENTER) ? g_ui_cx_c : g_ui_cx_r;
    g_draw_cy       = (v_anchor == UI_VANCHOR_TOP)    ? 0.0f :
                      (v_anchor == UI_VANCHOR_CENTER) ? g_ui_cy_c : g_ui_cy_b;
    g_draw_fullw    = stretch_fullw;
    g_draw_hdr_base = 0u;
}

static inline void set_menu_transform(int h_anchor, int v_anchor, int stretch_fullw)
{
    if (effective_menu_mode() == 1) {
        h_anchor = UI_ANCHOR_CENTER;
        v_anchor = UI_VANCHOR_CENTER;
    }
    g_draw_xs       = g_ui_s;
    g_draw_ys       = g_ui_s;
    g_draw_cx       = (h_anchor == UI_ANCHOR_LEFT)   ? 0.0f :
                      (h_anchor == UI_ANCHOR_CENTER) ? g_ui_cx_c : g_ui_cx_r;
    g_draw_cy       = (v_anchor == UI_VANCHOR_TOP)    ? 0.0f :
                      (v_anchor == UI_VANCHOR_CENTER) ? g_ui_cy_c : g_ui_cy_b;
    g_draw_fullw    = stretch_fullw;
    g_draw_hdr_base = 0u;
}

static inline void set_canvas_transform(void)
{
    g_draw_xs       = g_canvas_sx;
    g_draw_ys       = g_canvas_sy;
    g_draw_cx       = 0.0f;
    g_draw_cy       = 0.0f;
    g_draw_fullw    = 0;
    g_draw_hdr_base = 0u;
}

static inline void resolve_header_prim(uintptr_t prim, float *xs, float *ys,
                                       float *cx, float *cy)
{
    uintptr_t off = prim - g_draw_hdr_base;
    *ys = g_ui_s;
    *cy = 0.0f;
    if (off < 0xF4u) {
        *xs = g_ui_s;
        *cx = 0.0f;
    } else if (off < 0x128u) {
        *xs = g_hdr_ax;
        *cx = g_hdr_bx;
    } else {
        *xs = g_ui_s;
        *cx = g_ui_cx_r;
    }
}

static inline int classify_menu_header(uintptr_t off, uintptr_t base, uint32_t hdr_off)
{
    uintptr_t rel = off - hdr_off;
    if (g_ui_sizes.menu_header == 0u || rel >= g_ui_sizes.menu_header)
        return 0;
    if (rel < 0x1BCu) {
        set_menu_transform(UI_ANCHOR_LEFT, UI_VANCHOR_TOP, 0);
        if (effective_menu_mode() == 2)
            g_draw_hdr_base = base + hdr_off;
    } else if (rel < 0x258u) {
        set_menu_transform(UI_ANCHOR_LEFT, UI_VANCHOR_TOP, 0);
    } else {
        set_menu_transform(UI_ANCHOR_RIGHT, UI_VANCHOR_TOP, 0);
    }
    return 1;
}

static int classify_briefing_range(uintptr_t begin, uintptr_t sched)
{
    uintptr_t off = begin - sched;
    if (g_ui_sizes.briefing_mgr == 0u || off >= g_ui_sizes.briefing_mgr)
        return 0;
    if (effective_menu_mode() == 0) {
        set_canvas_transform();
        return 1;
    }
    if (off < 0x0A7Cu) {
        if (classify_menu_header(off, sched, 0x02A4u))
            return 1;
        set_canvas_transform();
        return 1;
    }
    if (off < 0x24CCu)  { set_menu_transform(UI_ANCHOR_LEFT,   UI_VANCHOR_TOP,    1); return 1; }
    if (off < 0x4338u)  { set_menu_transform(UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0); return 1; }
    if (off < 0x71D4u)  { set_canvas_transform(); return 1; }
    if (off < 0x7C60u)  { set_menu_transform(UI_ANCHOR_RIGHT,  UI_VANCHOR_CENTER, 0); return 1; }
    if (off < 0x9944u)  { set_menu_transform(UI_ANCHOR_RIGHT,  UI_VANCHOR_CENTER, 0); return 1; }
    if (off < 0x123E8u) { set_menu_transform(UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0); return 1; }
    if (off < 0x1EB9Cu) { set_menu_transform(UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0); return 1; }
    if (off < 0x27E00u) { set_menu_transform(UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0); return 1; }
    if (off < 0x2D5ECu) {
        set_menu_transform((off < 0x2BBBCu) ? UI_ANCHOR_LEFT : UI_ANCHOR_RIGHT,
                           UI_VANCHOR_CENTER, 0);
        return 1;
    }
    set_menu_transform(UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0);
    return 1;
}

enum { RT_KIND_PLAIN = 0, RT_KIND_CANVAS, RT_KIND_OPT_CMD };

typedef struct rt_range_s {
    uint32_t off_end;
    uint8_t  kind;
    uint8_t  ha;
    uint8_t  va;
    uint8_t  fullw;
} rt_range_t;

typedef struct rt_desc_s {
    uint32_t          size;
    uint32_t          hdr_off;
    uint8_t           n_ranges;
    const rt_range_t *ranges;
} rt_desc_t;

static const rt_range_t k_rt_title[] = {
    { 0x0310u, RT_KIND_CANVAS, 0,                0,                 0 },
    { 0x03E8u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 1 },
    { 0x1790u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
};
static const rt_range_t k_rt_camsel[] = {
    { 0x3744u, RT_KIND_CANVAS, 0,                0,                 0 },
    { 0x6180u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
};
static const rt_range_t k_rt_charasel[] = {
    { 0x6618u, RT_KIND_CANVAS, 0,                0,                 0 },
    { 0x6690u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
    { 0x7A74u, RT_KIND_PLAIN,  UI_ANCHOR_RIGHT,  UI_VANCHOR_CENTER, 0 },
    { 0x83B0u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
};
static const rt_range_t k_rt_snsel[] = {
    { 0x3888u, RT_KIND_CANVAS, 0,                0,                 0 },
    { 0x708Cu, RT_KIND_PLAIN,  UI_ANCHOR_RIGHT,  UI_VANCHOR_CENTER, 0 },
    { 0xD2B0u, RT_KIND_PLAIN,  UI_ANCHOR_LEFT,   UI_VANCHOR_CENTER, 0 },
    { 0xDB70u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
};
static const rt_range_t k_rt_narration[] = {
    { 0x08B0u, RT_KIND_CANVAS, 0,                0,                 0 },
    { 0x1364u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 1 },
    { 0x4164u, RT_KIND_CANVAS, 0,                0,                 0 },
    { 0x59D0u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_BOTTOM, 0 },
    { 0x5D70u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
};
static const rt_range_t k_rt_center_only[] = {
    { 0x0070u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
};
static const rt_range_t k_rt_camend[] = {
    { 0x3748u, RT_KIND_CANVAS, 0,                0,                 0 },
    { 0x5B00u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
};
static const rt_range_t k_rt_saveload[] = {
    { 0x3744u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
    { 0x6DE0u, RT_KIND_CANVAS, 0,                0,                 0 },
};
static const rt_range_t k_rt_option[] = {
    { 0x1C90u, RT_KIND_PLAIN,   UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
    { 0x5C44u, RT_KIND_OPT_CMD, UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 1 },
    { 0x5D20u, RT_KIND_CANVAS,  0,                0,                 0 },
    { 0x29430u,RT_KIND_PLAIN,   UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
};
static const rt_range_t k_rt_result[] = {
    { 0x20AECu, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
    { 0x20BF0u, RT_KIND_CANVAS, 0,                0,                 0 },
};
static const rt_range_t k_rt_coursesel[] = {
    { 0x2EACu,  RT_KIND_CANVAS, 0,                0,                 0 },
    { 0x2EF0u,  RT_KIND_PLAIN,  UI_ANCHOR_LEFT,   UI_VANCHOR_CENTER, 0 },
    { 0x31D8u,  RT_KIND_PLAIN,  UI_ANCHOR_RIGHT,  UI_VANCHOR_CENTER, 0 },
    { 0x3894u,  RT_KIND_PLAIN,  UI_ANCHOR_LEFT,   UI_VANCHOR_CENTER, 0 },
    { 0x3EE0u,  RT_KIND_PLAIN,  UI_ANCHOR_RIGHT,  UI_VANCHOR_CENTER, 0 },
    { 0x1D4A0u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
};
static const rt_range_t k_rt_camp[] = {
    { 0x14FCu,  RT_KIND_PLAIN,  UI_ANCHOR_RIGHT,  UI_VANCHOR_CENTER, 0 },
    { 0x11DCCu, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
    { 0x13FF4u, RT_KIND_PLAIN,  UI_ANCHOR_LEFT,   UI_VANCHOR_TOP,    1 },
    { 0x18A44u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
    { 0x18AECu, RT_KIND_CANVAS, 0,                0,                 0 },
    { 0x1A980u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
};
static const rt_range_t k_rt_dict[] = {
    { 0x1A6Cu,  RT_KIND_PLAIN,  UI_ANCHOR_LEFT,   UI_VANCHOR_TOP,    1 },
    { 0x15370u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
    { 0x153E0u, RT_KIND_CANVAS, 0,                0,                 0 },
    { 0x26C20u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
};
static const rt_range_t k_rt_chalres[] = {
    { 0x00B8u,  RT_KIND_CANVAS, 0,                0,                 0 },
    { 0x1A528u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
    { 0x1C024u, RT_KIND_PLAIN,  UI_ANCHOR_LEFT,   UI_VANCHOR_TOP,    1 },
    { 0x1C6F0u, RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
};
static const rt_range_t k_rt_staff[] = {
    { 0x0FF4u,  RT_KIND_CANVAS, 0,                0,                 0 },
    { 0x10C0u,  RT_KIND_PLAIN,  UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0 },
};

#define RT_ARR(a) (uint8_t)SM5_ARRAY_LEN(a), (a)
static const rt_desc_t k_rt_descs[20] = {
    /*  0 CSimpleMovieRoutine     */ { 0,        HDR_NONE, 0, NULL },
    /*  1 CTitleRoutine           */ { 0x01790u, HDR_NONE, RT_ARR(k_rt_title) },
    /*  2 CCamSelRoutine          */ { 0x06180u, 0x000D4u, RT_ARR(k_rt_camsel) },
    /*  3 CCharaSelRoutine        */ { 0x083B0u, 0x00144u, RT_ARR(k_rt_charasel) },
    /*  4 CSnSelRoutine           */ { 0x0DB70u, 0x00218u, RT_ARR(k_rt_snsel) },
    /*  5 CNarrationRoutine       */ { 0x05D70u, 0x00084u, RT_ARR(k_rt_narration) },
    /*  6 CImsMovieRoutine        */ { 0,        HDR_NONE, 0, NULL },
    /*  7 CGameoverRoutine        */ { 0x00070u, HDR_NONE, RT_ARR(k_rt_center_only) },
    /*  8 CCamEndRoutine          */ { 0x05B00u, 0x0000Cu, RT_ARR(k_rt_camend) },
    /*  9 CMusouSaveLoadRoutine   */ { 0x06DE0u, 0x03744u, RT_ARR(k_rt_saveload) },
    /* 10 COptionRoutine          */ { 0x29430u, 0x05D20u, RT_ARR(k_rt_option) },
    /* 11 CResultRoutine          */ { 0x20BF0u, 0x1E4A8u, RT_ARR(k_rt_result) },
    /* 12 CMainRoutine (battle)   */ { 0,        HDR_NONE, 0, NULL },
    /* 13 CSysUtilRoutine         */ { 0,        HDR_NONE, 0, NULL },
    /* 14 CCourseSelRoutine       */ { 0x1D4A0u, 0x03EE0u, RT_ARR(k_rt_coursesel) },
    /* 15 CCampRoutine            */ { 0x1A980u, 0x11DCCu, RT_ARR(k_rt_camp) },
    /* 16 CDictionaryRoutine      */ { 0x26C20u, 0x1541Cu, RT_ARR(k_rt_dict) },
    /* 17 CChallengeResultRoutine */ { 0x1C6F0u, 0x000B8u, RT_ARR(k_rt_chalres) },
    /* 18 CStaffRoutine           */ { 0x010C0u, HDR_NONE, RT_ARR(k_rt_staff) },
    /* 19 CDisplayBgRoutine       */ { 0x00070u, HDR_NONE, RT_ARR(k_rt_center_only) },
};
#undef RT_ARR

/* Runtime-populated multi-EXE vtable addresses matching k_rt_descs[0..19]. */
static uintptr_t g_rt_vfts[20];

static void init_rt_vfts(void)
{
    memset(g_rt_vfts, 0, sizeof(g_rt_vfts));
    g_rt_vfts[1]  = g_va.ui.vft_title;
    g_rt_vfts[2]  = g_va.ui.vft_camsel;
    g_rt_vfts[3]  = g_va.ui.vft_charasel;
    g_rt_vfts[4]  = g_va.ui.vft_snsel;
    g_rt_vfts[5]  = g_va.ui.vft_narration;
    g_rt_vfts[7]  = g_va.ui.vft_gameover;
    g_rt_vfts[8]  = g_va.ui.vft_camend;
    g_rt_vfts[9]  = g_va.ui.vft_saveload;
    g_rt_vfts[10] = g_va.ui.vft_option;
    g_rt_vfts[11] = g_va.ui.vft_result;
    g_rt_vfts[14] = g_va.ui.vft_coursesel;
    g_rt_vfts[15] = g_va.ui.vft_camp;
    g_rt_vfts[16] = g_va.ui.vft_dict;
    g_rt_vfts[17] = g_va.ui.vft_chalres;
    g_rt_vfts[18] = g_va.ui.vft_staff;
    g_rt_vfts[19] = g_va.ui.vft_displaybg;
}

static uint32_t g_rtlog_seen[128];
static int      g_rtlog_count = 0;

static void __attribute__((noinline))
rt_log_once(uint32_t type, uint32_t off, const char *tag)
{
    uint32_t key = (type << 24) | (off & 0x00FFFFFFu);
    int i;
    for (i = 0; i < g_rtlog_count; i++) {
        if (g_rtlog_seen[i] == key)
            return;
    }
    if (g_rtlog_count < 128)
        g_rtlog_seen[g_rtlog_count++] = key;
    SM5_LOGD("hud", "rt: type=%u off=0x%05X -> %s", type, off, tag);
}

static int __attribute__((noinline))
classify_nested_staff(uintptr_t begin)
{
    static const uint32_t k_offs[2] = { 0x0FF4u, 0x1064u };
    MEMORY_BASIC_INFORMATION mbi;
    int i;

    if (!g_va.ui.vft_staff || !sm5_is_user_ptr(begin) || begin < 0x1064u)
        return 0;
    if (VirtualQuery((LPCVOID)(begin - 0x1064u), &mbi, sizeof(mbi)) == 0 ||
        mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) == 0)
        return 0;
    for (i = 0; i < 2; i++) {
        uintptr_t cand = begin - k_offs[i];
        if (cand >= (uintptr_t)mbi.BaseAddress &&
            *(const uintptr_t *)cand == g_va.ui.vft_staff) {
            set_menu_transform(UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0);
            if (SM5_UNLIKELY(g_hud_cfg.log_ranges != 0))
                rt_log_once(18u, k_offs[i], "C/C (nested staff)");
            return 1;
        }
    }
    return 0;
}

static int classify_routine_range(uintptr_t begin)
{
    uintptr_t base;
    uint32_t type;
    const rt_desc_t *d;
    uintptr_t off;
    int i;

    if (!g_va.ui.dat_active_routine)
        return 0;
    base = *(const uintptr_t *)g_va.ui.dat_active_routine;
    if (!sm5_is_user_ptr(base))
        return 0;
    type = *(const uint32_t *)(base + 8u);
    if (type >= 20u || g_rt_vfts[type] == 0u)
        return 0;
    if (*(const uintptr_t *)base != g_rt_vfts[type])
        return 0;

    d   = &k_rt_descs[type];
    off = begin - base;
    if (off >= d->size) {
        if (type == 10u && effective_menu_mode() != 0)
            return classify_nested_staff(begin);
        return 0;
    }

    if (effective_menu_mode() == 0) {
        set_canvas_transform();
        return 1;
    }

    if (d->hdr_off != HDR_NONE && classify_menu_header(off, base, d->hdr_off)) {
        if (SM5_UNLIKELY(g_hud_cfg.log_ranges != 0))
            rt_log_once(type, (uint32_t)off, "HEADER");
        return 1;
    }

    for (i = 0; i < (int)d->n_ranges; i++) {
        const rt_range_t *r = &d->ranges[i];
        if (off < r->off_end) {
            if (r->kind == RT_KIND_CANVAS) {
                set_canvas_transform();
                if (SM5_UNLIKELY(g_hud_cfg.log_ranges != 0))
                    rt_log_once(type, (uint32_t)off, "CANVAS");
            } else if (r->kind == RT_KIND_OPT_CMD) {
                if (*(const uint32_t *)(base + 0x0Cu) == 7u)
                    set_menu_transform(UI_ANCHOR_LEFT, UI_VANCHOR_TOP, 1);
                else
                    set_menu_transform(UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 1);
            } else {
                set_menu_transform(r->ha, r->va, r->fullw);
            }
            return 1;
        }
    }

    set_canvas_transform();
    return 1;
}

static int classify_challenge_pause_range(uintptr_t begin, uintptr_t base)
{
    uintptr_t off = begin - base;
    if (g_ui_sizes.challenge_pause == 0u || off >= g_ui_sizes.challenge_pause)
        return 0;
    if (effective_menu_mode() == 0) {
        set_canvas_transform();
        return 1;
    }
    if (classify_menu_header(off, base, 0x003Cu))
        return 1;
    if (off < 0x2264u)
        set_menu_transform(UI_ANCHOR_LEFT, UI_VANCHOR_TOP, 1);
    else if (off < 0x50FCu)
        set_canvas_transform();
    else
        set_menu_transform(UI_ANCHOR_RIGHT, UI_VANCHOR_CENTER, 0);
    return 1;
}

static inline int in_panel_slot2(uintptr_t begin, uintptr_t global_addr, uint32_t size, uintptr_t *off_out)
{
    const uintptr_t *slots;
    uintptr_t b0, b1;
    if (!global_addr)
        return 0;
    slots = (const uintptr_t *)global_addr;
    b0 = slots[0];
    if (b0 && begin >= b0 && begin < b0 + size) {
        if (off_out) *off_out = begin - b0;
        return 1;
    }
    b1 = slots[1];
    if (b1 && begin >= b1 && begin < b1 + size) {
        if (off_out) *off_out = begin - b1;
        return 1;
    }
    return 0;
}

static void __attribute__((cdecl, used, noinline))
classify_subobj_range(uintptr_t begin)
{
    uintptr_t off, base;

    /* 0a. Briefing / in-battle pause menu */
    if (g_va.ui.dat_briefing_mgr) {
        base = *(const uintptr_t *)g_va.ui.dat_briefing_mgr;
        if (base && classify_briefing_range(begin, base))
            return;
    }

    /* 0b. Common bottom key guide bar & modal dialog */
    if (effective_menu_mode() != 0) {
        if (g_va.ui.dat_key_guide && g_ui_sizes.key_guide != 0u) {
            base = *(const uintptr_t *)g_va.ui.dat_key_guide;
            if (base && (begin - base) < g_ui_sizes.key_guide) {
                set_menu_transform(UI_ANCHOR_RIGHT, UI_VANCHOR_BOTTOM, 0);
                return;
            }
        }
        if (g_va.ui.dat_modal_dialog && g_ui_sizes.modal_dialog != 0u) {
            base = *(const uintptr_t *)g_va.ui.dat_modal_dialog;
            if (base && (begin - base) < g_ui_sizes.modal_dialog) {
                set_menu_transform(UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0);
                return;
            }
        }
    }

    /* 0c. Frontend IRoutines + ChallengePause + LoadingScreen + MovieOverlay */
    if (g_hud_cfg.frontend_adapt) {
        if (classify_routine_range(begin))
            return;
        if (g_va.ui.dat_stage_menu) {
            base = *(const uintptr_t *)g_va.ui.dat_stage_menu;
            if (base && classify_challenge_pause_range(begin, base))
                return;
        }
        if (effective_menu_mode() != 0) {
            if (g_va.ui.dat_loading_screen && g_ui_sizes.loading_screen != 0u) {
                base = *(const uintptr_t *)g_va.ui.dat_loading_screen;
                if (base && (begin - base) < g_ui_sizes.loading_screen) {
                    set_menu_transform(UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 1);
                    return;
                }
            }
            if (g_va.ui.dat_movie_overlay && g_ui_sizes.movie_overlay != 0u) {
                base = *(const uintptr_t *)g_va.ui.dat_movie_overlay;
                if (base && (begin - base) < g_ui_sizes.movie_overlay) {
                    off = begin - base;
                    set_menu_transform(UI_ANCHOR_CENTER,
                                       (off < 0x02D8u) ? UI_VANCHOR_CENTER : UI_VANCHOR_BOTTOM, 0);
                    return;
                }
            }
        }
    }

    /* 1-13: Battle HUD panels */
    if (in_panel_slot2(begin, g_va.ui.dat_hud_status, 0x820u, NULL)) {
        set_ui_transform(UI_ANCHOR_LEFT, UI_VANCHOR_BOTTOM, 0);
        return;
    }
    if (g_va.ui.dat_hud_minimap) {
        base = *(const uintptr_t *)g_va.ui.dat_hud_minimap;
        if (base) {
            uintptr_t e0 = *(const uintptr_t *)(base + 0x10u);
            uintptr_t e1 = *(const uintptr_t *)(base + 0x14u);
            if ((e0 && begin >= e0 && begin < e0 + 0x4970u) ||
                (e1 && begin >= e1 && begin < e1 + 0x4970u)) {
                set_ui_transform(UI_ANCHOR_RIGHT, UI_VANCHOR_TOP, 0);
                return;
            }
        }
    }
    if (g_va.ui.dat_hud_banner) {
        base = *(const uintptr_t *)g_va.ui.dat_hud_banner;
        if (base && begin >= base && begin < base + 0xBD0u) {
            int is_dialogue = (*(const uint8_t *)(base + 0x0Cu)) != 0u;
            set_ui_transform(is_dialogue ? UI_ANCHOR_LEFT : UI_ANCHOR_CENTER,
                             UI_VANCHOR_BOTTOM, 0);
            return;
        }
    }
    if (in_panel_slot2(begin, g_va.ui.dat_hud_ko_count, 0x700u, &off)) {
        set_ui_transform((off < 888u) ? UI_ANCHOR_RIGHT : UI_ANCHOR_CENTER,
                         (off < 888u) ? UI_VANCHOR_BOTTOM : UI_VANCHOR_CENTER, 0);
        return;
    }
    if (in_panel_slot2(begin, g_va.ui.dat_hud_panel7a0, 0x7A0u, &off)) {
        set_ui_transform((off < 936u) ? UI_ANCHOR_CENTER : UI_ANCHOR_LEFT,
                         UI_VANCHOR_TOP, 0);
        return;
    }
    if (in_panel_slot2(begin, g_va.ui.dat_hud_morale, 0x200u, NULL)) {
        set_ui_transform(UI_ANCHOR_RIGHT, UI_VANCHOR_TOP, 0);
        return;
    }
    if (in_panel_slot2(begin, g_va.ui.dat_hud_panel244, 0x400u, NULL)) {
        set_ui_transform(UI_ANCHOR_LEFT, UI_VANCHOR_TOP, 0);
        return;
    }
    if (in_panel_slot2(begin, g_va.ui.dat_hud_combo, 0x200u, NULL)) {
        set_ui_transform(UI_ANCHOR_LEFT, UI_VANCHOR_BOTTOM, 0);
        return;
    }
    if (in_panel_slot2(begin, g_va.ui.dat_hud_timer_disp, 0x1D0u, NULL)) {
        set_ui_transform(UI_ANCHOR_RIGHT, UI_VANCHOR_TOP, 0);
        return;
    }
    if (in_panel_slot2(begin, g_va.ui.dat_hud_panel200a, 0x210u, NULL)) {
        set_ui_transform(UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0);
        return;
    }
    if (in_panel_slot2(begin, g_va.ui.dat_hud_center_banner, 0x1D0u, NULL)) {
        set_ui_transform(UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 1);
        return;
    }
    if (g_va.ui.dat_hud_panel5e0) {
        base = *(const uintptr_t *)g_va.ui.dat_hud_panel5e0;
        if (base && begin >= base && begin < base + 0x5F0u) {
            set_ui_transform(UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0);
            return;
        }
    }
    if (g_va.ui.dat_hud_title_hint) {
        base = *(const uintptr_t *)g_va.ui.dat_hud_title_hint;
        if (base && begin >= base && begin < base + 0x720u) {
            set_ui_transform(UI_ANCHOR_CENTER, UI_VANCHOR_CENTER, 0);
            return;
        }
    }

    set_canvas_transform();
}

/* U1: RG_SubObjList_DrawAndFlush_R182 (TW: 0x553F50)
 * Hot path: pure-integer draw loop calling virtual primitive Draw(); 0 live XMM locally or in callers. */
static void __attribute__((naked)) hook_subobj_range(void)
{
    __asm__ __volatile__(
        "cmp  eax, [ebp+4]\n\t"
        "jz   2f\n\t"
        "cmp  dword ptr [%P[active]], 0\n\t"
        "jz   1f\n\t"
        "push eax\n\t"
        "push ecx\n\t"
        "push edx\n\t"
        "push eax\n\t"
        "call %P[fn]\n\t"
        "add  esp, 4\n\t"
        "pop  edx\n\t"
        "pop  ecx\n\t"
        "pop  eax\n\t"
        "1:\n\t"
        "jmp  dword ptr [%P[cont]]\n\t"
        "2:\n\t"
        "jmp  dword ptr [%P[skip]]\n\t"
        : : [active]"i"(&g_ui_active),
            [fn]"i"(classify_subobj_range),
            [cont]"i"(&g_subobj_cont_va),
            [skip]"i"(&g_subobj_skip_va)
    );
}

/* U2: RG_CPrimSprt_BuildQuadFullScale_R183 (0x566F10) */
static int __attribute__((stdcall, used, noinline))
build_quad_full_impl(const float *uv, const float *rect, void *dev,
                     uint32_t color, float depth)
{
    float xy[8], uvq[8];
    float xs = g_draw_xs, ys = g_draw_ys, cx = g_draw_cx, cy = g_draw_cy;
    float x0, y0, x1, y1;

    if (SM5_UNLIKELY(g_draw_hdr_base != 0u)) {
        resolve_header_prim((uintptr_t)uv - 0x0Cu, &xs, &ys, &cx, &cy);
    } else if (g_draw_fullw && rect[0] <= 1.0f && rect[2] >= 1279.0f) {
        xs = g_canvas_sx;
        cx = 0.0f;
    }

    x0 = rect[0] * xs + cx;
    x1 = rect[2] * xs + cx;
    y0 = rect[1] * ys + cy;
    y1 = rect[3] * ys + cy;

    xy[0] = x0; xy[1] = y0;
    xy[2] = x1; xy[3] = y0;
    xy[4] = x0; xy[5] = y1;
    xy[6] = x1; xy[7] = y1;

    uvq[0] = uv[0]; uvq[1] = uv[1];
    uvq[2] = uv[2]; uvq[3] = uv[1];
    uvq[4] = uv[0]; uvq[5] = uv[3];
    uvq[6] = uv[2]; uvq[7] = uv[3];

    return call_emit_tex_quad(xy, dev, uvq, color, depth);
}

static void __attribute__((naked)) hook_build_quad_full(void)
{
    __asm__ __volatile__(
        "push dword ptr [esp+12]\n\t"
        "push dword ptr [esp+12]\n\t"
        "push dword ptr [esp+12]\n\t"
        "push edi\n\t"
        "push eax\n\t"
        "call %P0\n\t"
        "ret\n\t"
        : : "i"(build_quad_full_impl)
    );
}

/* U3: RG_CPrimQuad_EmitCornersScaled_R183 (0x567040) */
static void __attribute__((stdcall, used, noinline))
build_quad_corner_impl(const float *corners, void *dev, const float *uv8,
                       const void *colors16, float depth)
{
    float xy[8];
    float xs = g_draw_xs, ys = g_draw_ys, cx = g_draw_cx, cy = g_draw_cy;

    if (SM5_UNLIKELY(g_draw_hdr_base != 0u))
        resolve_header_prim((uintptr_t)uv8 - 0x0Cu, &xs, &ys, &cx, &cy);

    xy[0] = corners[0] * xs + cx;
    xy[1] = corners[1] * ys + cy;
    xy[2] = corners[2] * xs + cx;
    xy[3] = corners[3] * ys + cy;
    xy[4] = corners[4] * xs + cx;
    xy[5] = corners[5] * ys + cy;
    xy[6] = corners[6] * xs + cx;
    xy[7] = corners[7] * ys + cy;

    call_emit_screen_quad(xy, dev, uv8, colors16, depth);
}

static void __attribute__((naked)) hook_build_quad_corner(void)
{
    __asm__ __volatile__(
        "push dword ptr [esp+16]\n\t"
        "push dword ptr [esp+16]\n\t"
        "push dword ptr [esp+16]\n\t"
        "push dword ptr [esp+16]\n\t"
        "push eax\n\t"
        "call %P0\n\t"
        "ret\n\t"
        : : "i"(build_quad_corner_impl)
    );
}

/* U4: RG_CPrim_EmitScreenQuadScaled_R183 (0x5498F0, Sun/Moon circularity) */
static int __attribute__((stdcall, used, noinline))
emit_scaled_impl(const float *uv, const int *rect, void *dev,
                 uint32_t color, float depth)
{
    float xy[8], uvq[8];
    float cx = 0.5f * (float)(rect[0] + rect[2]) * g_canvas_sx;
    float cy = 0.5f * (float)(rect[1] + rect[3]) * g_canvas_sy;
    float hw = 0.5f * (float)(rect[2] - rect[0]) * g_scale_x;
    float hh = 0.5f * (float)(rect[3] - rect[1]) * g_scale_y;
    float x0 = cx - hw, x1 = cx + hw;
    float y0 = cy - hh, y1 = cy + hh;

    xy[0] = x0; xy[1] = y0;
    xy[2] = x1; xy[3] = y0;
    xy[4] = x0; xy[5] = y1;
    xy[6] = x1; xy[7] = y1;

    uvq[0] = uv[0]; uvq[1] = uv[1];
    uvq[2] = uv[2]; uvq[3] = uv[1];
    uvq[4] = uv[0]; uvq[5] = uv[3];
    uvq[6] = uv[2]; uvq[7] = uv[3];

    return call_emit_tex_quad(xy, dev, uvq, color, depth);
}

static void __attribute__((naked)) hook_emit_scaled(void)
{
    __asm__ __volatile__(
        "push dword ptr [esp+12]\n\t"
        "push dword ptr [esp+12]\n\t"
        "push dword ptr [esp+12]\n\t"
        "push edi\n\t"
        "push eax\n\t"
        "call %P0\n\t"
        "ret\n\t"
        : : "i"(emit_scaled_impl)
    );
}

/* U5: RG_CPrimScissor_Draw_S184 (0x5683F0) */
typedef int (__attribute__((thiscall)) *pfn_set_scissor_en_t)(void *dev, int enable);
typedef int (__attribute__((thiscall)) *pfn_set_scissor_rc_t)(void *dev, int *rect_xywh);

static void * __attribute__((stdcall, used, noinline))
scissor_draw_impl(char *prim, void *dev, void *subobj_list)
{
    (void)subobj_list;
    if (*(const int8_t *)(prim + 4) < 0)
        return prim + 0x1C;

    if (*(const int *)(prim + 8) == 0) {
        ((pfn_set_scissor_en_t)g_va.ui.fn_set_scissor_en)(dev, 0);
        return prim + 0x1C;
    }

    ((pfn_set_scissor_en_t)g_va.ui.fn_set_scissor_en)(dev, 1);

    {
        char *gs = (char *)win_get_global_state();
        int vp_x = gs ? *(const int *)(gs + SM5_OFF_GS_VP_X) : 0;
        int vp_y = gs ? *(const int *)(gs + SM5_OFF_GS_VP_Y) : 0;
        int rx = *(const int *)(prim + 0x0C);
        int ry = *(const int *)(prim + 0x10);
        int rw = *(const int *)(prim + 0x14);
        int rh = *(const int *)(prim + 0x18);
        int q[4];
        int max_x = vp_x + g_cur_w;
        int max_y = vp_y + g_cur_h;

        q[0] = (int)((float)rx * g_draw_xs + g_draw_cx) + vp_x;
        q[1] = (int)((float)ry * g_draw_ys + g_draw_cy) + vp_y;
        q[2] = (int)((float)rw * g_draw_xs);
        q[3] = (int)((float)rh * g_draw_ys);

        if (q[0] < vp_x) { q[2] += q[0] - vp_x; q[0] = vp_x; }
        if (q[1] < vp_y) { q[3] += q[1] - vp_y; q[1] = vp_y; }
        if (q[2] < 0) q[2] = 0;
        if (q[3] < 0) q[3] = 0;
        if (q[0] + q[2] > max_x) { q[2] = max_x - q[0]; if (q[2] < 0) q[2] = 0; }
        if (q[1] + q[3] > max_y) { q[3] = max_y - q[1]; if (q[3] < 0) q[3] = 0; }

        ((pfn_set_scissor_rc_t)g_va.ui.fn_set_scissor_rc)(dev, q);
    }
    return prim + 0x1C;
}

static void __attribute__((naked)) hook_scissor_draw(void)
{
    __asm__ __volatile__(
        "push dword ptr [esp+8]\n\t"
        "push dword ptr [esp+8]\n\t"
        "push ecx\n\t"
        "call %P0\n\t"
        "ret  8\n\t"
        : : "i"(scissor_draw_impl)
    );
}

/* U6: RG_BriefingMap_ProjectPoint_S184 (0x5F4C10) */
static void __attribute__((stdcall, used, noinline))
project_camp_fixup(float *out_xy)
{
    if (g_ui_active && effective_menu_mode() != 0 && g_ui_s > 0.0f) {
        out_xy[0] = (out_xy[0] * g_canvas_sx - g_ui_cx_c) / g_ui_s;
        out_xy[1] = (out_xy[1] * g_canvas_sy - g_ui_cy_c) / g_ui_s;
    }
}

/* Original 0x5F4C10 writes all XMM0..7 on every path and returns void via [edi]; 0 live XMM in callers. */
static void __attribute__((naked)) hook_project_camp(void)
{
    __asm__ __volatile__(
        "push dword ptr [esp+8]\n\t"
        "push dword ptr [esp+8]\n\t"
        "call dword ptr [%P[tramp]]\n\t"
        "push eax\n\t"
        "push edi\n\t"
        "call %P[fixup]\n\t"
        "pop  eax\n\t"
        "ret  8\n\t"
        : : [tramp]"i"(&g_tramp_proj_camp),
            [fixup]"i"(project_camp_fixup)
    );
}

int ui_hud_install(void)
{
    int ok = 0;
    const sm5_exe_info_t *exe = sm5_exe_get_info();

    memset(&g_ui_sizes, 0, sizeof(g_ui_sizes));
    if (exe && exe->profile)
        g_ui_sizes = exe->profile->ui_sizes;

    init_rt_vfts();
    refresh_scale_cache();

    /* F1-F6: 4K 3D-projected 2D overlay fixes */
    if (g_va.ui.va_f1_notice_flag)
        ok += sm5_hook_patch_masked(g_va.ui.va_f1_notice_flag, k_exp_notice_flag, NULL,
                                    k_pat_notice_flag, 6u, "F1 NoticeRawFlag");
    if (g_va.ui.va_f2_edge_flag)
        ok += sm5_hook_patch_masked(g_va.ui.va_f2_edge_flag, k_exp_edge_flag, NULL,
                                    k_pat_edge_flag, 6u, "F2 EdgeRawFlag");
    if (g_va.ui.fn_build_quad_anchor && g_va.ui.fn_emit_tex_quad)
        ok += sm5_hook_install_replace(g_va.ui.fn_build_quad_anchor, k_exp_build_quada, NULL, 6u,
                                       (void *)hook_build_quad_anchor, "F3 BuildQuadAnchorScale");
    if (g_va.ui.fn_build_health_bar && g_va.ui.dat_bar_colors &&
        g_ui_sizes.hud_bar_count_off != 0u &&
        (g_ui_sizes.hud_bar_count_off & 3u) == 0u) {
        uint8_t exp_hb[6] = { 0x8B, 0x86, 0, 0, 0, 0 };
        memcpy(exp_hb + 2u, &g_ui_sizes.hud_bar_count_off, 4u);
        ok += sm5_hook_install_replace(g_va.ui.fn_build_health_bar, exp_hb, NULL, 6u,
                                       (void *)hook_build_health_bar, "F4 BuildHealthBar");
    }
    if (g_va.ui.fn_build_name_glyphs && g_va.ui.dat_uitex_ctx_ptr && g_va.ui.dat_name_colors) {
        if (sm5_hook_verify_abs32_operand(g_va.ui.fn_build_name_glyphs, 4u, g_va.ui.dat_uitex_ctx_ptr)) {
            ok += sm5_hook_install_replace(g_va.ui.fn_build_name_glyphs,
                                           k_exp_name_glyphs, k_msk_name_glyphs, 8u,
                                           (void *)hook_build_name_glyphs, "F5 BuildNameGlyphs");
        }
    }
    if (g_va.ui.fn_build_name_en && g_va.ui.fn_build_name_sprite &&
        g_va.ui.dat_uitex_ctx_ptr &&
        g_ui_sizes.hud_bar_count_off != 0u &&
        (g_ui_sizes.hud_bar_count_off & 3u) == 0u) {
        if (sm5_hook_verify_abs32_operand(g_va.ui.fn_build_name_en, 17u, g_va.ui.dat_uitex_ctx_ptr)) {
            int f5_en_ok = sm5_hook_install_replace(g_va.ui.fn_build_name_en,
                                                    k_exp_name_en, NULL, 8u,
                                                    (void *)hook_build_name_en, "F5 BuildNameEN");
            ok += f5_en_ok;
            if (f5_en_ok && g_ui_sizes.hud_name_entry_id != 0u)
                vfs_dispatch_add_post_load(en_name_vfs_post_load);
        }
    }
    if (g_va.ui.va_f6_pbox_rect && g_va.ui.va_f6_pbox_done) {
        g_f6_pbox_done_va = g_va.ui.va_f6_pbox_done;
        ok += sm5_hook_install_replace(g_va.ui.va_f6_pbox_rect,
                                       k_exp_pbox_rect, k_msk_pbox_rect, 8u,
                                       (void *)hook_pbox_rect, "F6 PlayerBoxCenter");
    }

    /* U1-U6: Ultrawide battle HUD, briefing & all-frontend layout */
    if (g_va.ui.va_u1_subobj_loop && g_va.ui.va_u1_subobj_cont && g_va.ui.va_u1_subobj_skip) {
        g_subobj_cont_va = g_va.ui.va_u1_subobj_cont;
        g_subobj_skip_va = g_va.ui.va_u1_subobj_skip;
        ok += sm5_hook_install_replace(g_va.ui.va_u1_subobj_loop, k_exp_subobj_loop, NULL, 5u,
                                       (void *)hook_subobj_range, "U1 SubObjRangeAnchor");
    }
    if (g_va.ui.fn_build_quad_full && g_va.ui.fn_emit_tex_quad)
        ok += sm5_hook_install_replace(g_va.ui.fn_build_quad_full, k_exp_build_full, NULL, 6u,
                                       (void *)hook_build_quad_full, "U2 BuildQuadFullScale");
    if (g_va.ui.fn_build_quad_corners && g_va.ui.fn_emit_screen_quad)
        ok += sm5_hook_install_replace(g_va.ui.fn_build_quad_corners, k_exp_build_corn, NULL, 6u,
                                       (void *)hook_build_quad_corner, "U3 BuildQuadCornerScale");
    if (g_va.ui.fn_emit_quad_scaled && g_va.ui.fn_emit_tex_quad)
        ok += sm5_hook_install_replace(g_va.ui.fn_emit_quad_scaled, k_exp_emit_scaled, NULL, 6u,
                                       (void *)hook_emit_scaled, "U4 EmitScreenQuadScaled");
    if (g_va.ui.fn_scissor_draw && g_va.ui.fn_set_scissor_en && g_va.ui.fn_set_scissor_rc)
        ok += sm5_hook_install_replace(g_va.ui.fn_scissor_draw, k_exp_scissor_draw, NULL, 6u,
                                       (void *)hook_scissor_draw, "U5 CPrimScissorDraw");
    if (g_va.ui.fn_project_camp_pt)
        ok += sm5_hook_install_detour(g_va.ui.fn_project_camp_pt, k_exp_project_camp, NULL, 6u,
                                      (void *)hook_project_camp, &g_tramp_proj_camp,
                                      "U6 BriefingProjectPoint");

    {
        int expected_hooks = 11 + (g_va.ui.fn_build_name_glyphs ? 1 : 0)
                                + (g_va.ui.fn_build_name_en ? 1 : 0);
        SM5_LOGI("hud", "HUD layout active (%d/%d hooks, ui=%s menu=%s rt=%d)",
                 ok, expected_hooks,
                 ((unsigned)g_hud_cfg.ui_mode < 3u)   ? k_ui_mode_names[g_hud_cfg.ui_mode]     : "?",
                 ((unsigned)g_hud_cfg.menu_mode < 4u) ? k_menu_mode_names[g_hud_cfg.menu_mode] : "?",
                 g_hud_cfg.frontend_adapt);
    }
    return ok;
}
