/* ============================================================================
 * hd_tex.h - HD Texture Replacement, Companion BC5 Normal Maps & Lifecycle
 *
 * Installs 7 pure G1T/UI texture hooks via sm5_hook + g_va.hd.*, routes
 * device Reset/Shutdown through d3d_hub_reg_lifecycle(), and connects
 * companion BC5 normal maps directly to gfx/render/pbr_material.
 * ============================================================================ */
#ifndef HD_TEX_H
#define HD_TEX_H

#include "hd_types.h"

/* Register all [HD] parameters (including actions & hotkeys) with sm5_param. */
void     hd_tex_register_params(void);

/* Check whether all required HD texture VAs are populated in the active EXE profile. */
int      hd_tex_va_ready(void);

/* Install the 7 pure G1T/UI hooks and register d3d_hub lifecycle callbacks. */
int      hd_tex_install(void);
void     hd_tex_shutdown(int proc_term);
int      hd_tex_is_active(void);

uint64_t hd_tex_get_vram_bytes(void);
void     hd_tex_log_stats(void);

/* Render-thread helpers invoked by hd_stream on post-Present. */
int      hd_tex_apply_promoted(void *p_ksg_dev, hd_tex_slot_t *p_slot, uint32_t gen,
                               const hd_dds_info_t *info, uint32_t new_mip_skip,
                               const uint8_t *raw_mips, uint32_t raw_bytes);
uint32_t hd_tex_run_hot_reload(void *p_ksg_dev);
uint32_t hd_tex_run_toggle_hd(void *p_ksg_dev);

#endif /* HD_TEX_H */
