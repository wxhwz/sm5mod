/* ============================================================================
 * aa_msaa.h - Hardware MSAA (2x/4x/8x), Alpha-To-Coverage (ATOC),
 *             oC0.w-Only Alpha PS Stripper & Zero-Overhead Z-Replay
 *
 * Integrates exclusively through d3d_hub (lifecycle/shader/tracker) and
 * d3d_scene_pipe (MSAA backend). Exposes a narrow HDR bridge for Phase 5G
 * (postfx_hdr) and external disable hook for Phase 5I (DLSS mutual exclusion).
 * ============================================================================ */
#ifndef SM5_GFX_AA_MSAA_H
#define SM5_GFX_AA_MSAA_H

#include "sm5_core.h"

/* Narrow FP16 HDR resolve bridge registered by Phase 5G (postfx_hdr). */
typedef struct gfx_msaa_hdr_bridge_s {
    int (*want_fp16)(void);
    int (*acquire_scene_rt)(void *rawdev, int w, int h, void **out_tex, void **out_surf);
    int (*blit_to_ldr)(void *rawdev, void *src_tex, int src_w, int src_h, const RECT *src_rc,
                       void *dst_surf, int dst_w, int dst_h, const RECT *dst_rc, int linear_filter);
    int (*run_postfx)(void *rawdev, void *src_tex, int src_w, int src_h,
                      void *dst_surf, int dst_w, int dst_h, int view_idx);
} gfx_msaa_hdr_bridge_t;

void gfx_msaa_register_params(void);

/* Register optional FP16 HDR resolve/postfx callbacks (Phase 5G). */
void gfx_msaa_set_hdr_bridge(const gfx_msaa_hdr_bridge_t *bridge);

/* External mutual-exclusion disable (e.g. Phase 5I DLSS/DLAA).
 * Must be called before gfx_msaa_install(). */
void gfx_msaa_set_external_disable(const char *reason);

int  gfx_msaa_install(void);
void gfx_msaa_shutdown(int proc_term);

int  gfx_msaa_is_active(void);

/* Trigger pending INTZ Z-Replay immediately (used by external depth consumers
 * such as Phase 5H reflective/refractive water before sampling RT[5]). */
void gfx_msaa_ensure_z_replayed(void);

#endif /* SM5_GFX_AA_MSAA_H */
