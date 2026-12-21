/* ============================================================================
 * d3d_scene_pipe.h - Unified 3-Mode Scene Pipeline Orchestrator
 *
 * Single owner of:
 *   - va_pipe_draw_view_1p/2p (TW: 0x40BF67 / 0x40BCAC -> 0x40B3C0):
 *       RG_BattleFrame_DrawPlayerView_R112 wrappers
 *   - fn_stretch_rect (TW: 0x6297D0):
 *       GG_KsgDX9Device_StretchRect_R70 dispatcher
 *   - va_pipe_opaque_split (TW: 0x40B45B -> 0x492080, lazy):
 *       RG_Scene_DrawPostOpaqueWaterAndFadePasses_S265 opaque/transparent split
 *   - va_pipe_pre_postfx_1p/2p (TW: 0x40BF4E / 0x40BC94 -> 0x58FC30, lazy):
 *       RG_PostFx_BuildPlayerCameraAttachment_R118 pre-PostFX hook
 *
 * Coordinates Native, Hardware MSAA, and DLSS/DLAA backends cleanly with
 * HDR/PostFX, GTAO/Contact-Shadows, PBR, and Water passes.
 * ============================================================================ */
#ifndef D3D_SCENE_PIPE_H
#define D3D_SCENE_PIPE_H

#include "sm5_core.h"

typedef enum d3d_pipe_mode_e {
    D3D_PIPE_MODE_NATIVE = 0,
    D3D_PIPE_MODE_MSAA   = 1,
    D3D_PIPE_MODE_DLSS   = 2
} d3d_pipe_mode_t;

typedef char (__stdcall *d3d_pfn_draw_view_t)(int view_idx);

/* Backend descriptor for MSAA or DLSS */
typedef struct d3d_pipe_backend_s {
    const char *name;
    /* Returns non-zero if this backend handles the current view. */
    int  (*should_run)(int view_idx, int is_2p);
    /* Wraps fn_orig_draw(view_idx). */
    char (*draw_view)(int view_idx, d3d_pfn_draw_view_t fn_orig_draw);
    /* Optional scoped StretchRect_R70 override (0x6297D0).
     * Return non-zero if handled and write return value to *out_ret;
     * return 0 to fall through to vanilla StretchRect_R70. */
    int  (*stretch_rect)(void *ksg_dev, int idx, const RECT *src_rect,
                         void *dst_wrap, const RECT *dst_rect, int *out_ret);
} d3d_pipe_backend_t;

/* Unified HDR/PostFX hook (Native view wrapper + StretchRect fallback) */
typedef struct d3d_pipe_hdr_hooks_s {
    const char *name;
    char (*wrap_native_view)(int view_idx, d3d_pfn_draw_view_t fn_orig_draw);
    int  (*stretch_rect_fallback)(void *ksg_dev, int idx, const RECT *src_rect,
                                  void *dst_wrap, const RECT *dst_rect, int *out_ret);
} d3d_pipe_hdr_hooks_t;

/* Opaque/transparent split callback before DrawPostOpaqueWaterAndFadePasses_S265 */
typedef void (*d3d_pipe_opaque_split_fn)(int view_idx, d3d_pipe_mode_t mode);

/* Frame-boundary pre-PostFX callback before BuildPlayerCameraAttachment_R118 */
typedef void (*d3d_pipe_pre_postfx_fn)(void *p_postfx_ctrl, int view_idx);

/* View-entry/exit callback (is_begin: 1=enter view, 0=exit view) */
typedef void (*d3d_pipe_view_cb_fn)(int view_idx, int is_begin);

/* ---- Boot, Shutdown & Registration API ---- */
int             d3d_scene_pipe_install(void);
void            d3d_scene_pipe_shutdown(int proc_term);
int             d3d_scene_pipe_is_active(void);

int             d3d_scene_pipe_reg_dlss(const d3d_pipe_backend_t *be);
int             d3d_scene_pipe_reg_msaa(const d3d_pipe_backend_t *be);
int             d3d_scene_pipe_reg_hdr(const d3d_pipe_hdr_hooks_t *hdr);
int             d3d_scene_pipe_reg_opaque_split(d3d_pipe_opaque_split_fn cb);
int             d3d_scene_pipe_reg_pre_postfx(d3d_pipe_pre_postfx_fn cb);
int             d3d_scene_pipe_reg_view_cb(d3d_pipe_view_cb_fn cb);

d3d_pipe_mode_t d3d_scene_pipe_cur_mode(void);
int             d3d_scene_pipe_in_view(void);

#endif /* D3D_SCENE_PIPE_H */
