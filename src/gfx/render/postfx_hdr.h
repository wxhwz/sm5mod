/* ============================================================================
 * postfx_hdr.h - Unified D3D9Ex FP16 HDR + Physical Bloom + Tonemap + CAS
 *
 * Shared across all 3 rendering modes (Native, MSAA, DLSS/DLAA):
 *   - 1x FP16 scene render target (D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT)
 *   - 6-level half-res Jimenez/Karis physical FP16 Bloom mip chain
 *   - Single-pass fused Final PostFX: FidelityFX CAS + Bloom + Tonemap
 *     (Bypass / GT7 / AgX / ACES / Neutral) + Color Grading + sRGB OETF + IGN
 *   - Vanilla 8-bit CPostEffectBloomStar suppression with live restore
 *   - Cross-format FP16 -> BGRA8 blit (heat shimmer RT[0] & debug views)
 * ============================================================================ */
#ifndef SM5_GFX_POSTFX_HDR_H
#define SM5_GFX_POSTFX_HDR_H

#include "sm5_core.h"

void gfx_hdr_register_params(void);
int  gfx_hdr_install(void);
void gfx_hdr_shutdown(int proc_term);

int  gfx_hdr_is_active(void);
int  gfx_hdr_want_fp16(void);
int  gfx_hdr_probe_fp16(void *ksg_dev);

int  gfx_hdr_acquire_scene_rt(void *rawdev, int w, int h,
                              void **out_tex, void **out_surf);

int  gfx_hdr_blit_to_ldr(void *rawdev,
                         void *src_tex, int src_w, int src_h, const RECT *src_rect,
                         void *dst_surf, int dst_w, int dst_h, const RECT *dst_rect,
                         int linear_filter);

int  gfx_hdr_run_postfx(void *rawdev,
                        void *src_tex, int src_w, int src_h,
                        void *dst_surf, int dst_w, int dst_h,
                        int view_idx);

#endif /* SM5_GFX_POSTFX_HDR_H */
