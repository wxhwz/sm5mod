/* ============================================================================
 * hd_dds.h - Zero-Dependency DDS Parser & D3DPOOL_DEFAULT GPU Uploader
 * ============================================================================ */
#ifndef HD_DDS_H
#define HD_DDS_H

#include "hd_types.h"

void     hd_dds_init(void);
void     hd_dds_shutdown(int proc_term);
void     hd_dds_release_staging_cache(void);

uint32_t hd_dds_mip_row_bytes(const hd_dds_info_t *info, uint32_t w);
uint32_t hd_dds_mip_rows(const hd_dds_info_t *info, uint32_t h);
uint64_t hd_dds_chain_bytes(const hd_dds_info_t *info, uint32_t start_mip, uint32_t count);
uint8_t  hd_dds_calc_tail_start(const hd_dds_info_t *info, uint32_t tail_max_dim);

int      hd_dds_probe_file(const char *path, hd_dds_info_t *out_info, uint64_t *out_mtime);
uint32_t hd_dds_choose_mip_skip(const hd_dds_info_t *info, uint64_t current_hd_vram_bytes);

int      hd_dds_create_default_tex(IDirect3DDevice9 *d3d, const hd_dds_info_t *info,
                                   uint32_t mip_skip, IDirect3DTexture9 **out_tex,
                                   uint32_t *out_w, uint32_t *out_h, uint32_t *out_mips,
                                   uint64_t *out_vram_bytes);

/* Create & upload a stock twin texture for InstantToggle (tries D3DPOOL_MANAGED first,
 * falls back to D3DPOOL_DEFAULT + staging upload on D3D9Ex if needed). */
int      hd_dds_create_and_upload_managed(IDirect3DDevice9 *d3d, const uint8_t *raw_mips,
                                          uint32_t raw_bytes, const hd_dds_info_t *info,
                                          IDirect3DTexture9 **out_tex, uint32_t *out_w,
                                          uint32_t *out_h, uint32_t *out_mips);

/* Read raw mip chain from a loose DDS file into a newly allocated heap buffer (worker-safe). */
int      hd_dds_read_file_to_mem(const char *path, const hd_dds_info_t *info,
                                 uint32_t mip_skip, uint8_t **out_buf, uint32_t *out_bytes);

/* Upload already-decoded contiguous mip chain from memory -> Staging -> UpdateTexture -> GPU. */
int      hd_dds_upload_mem(IDirect3DDevice9 *d3d, const uint8_t *raw_mips, uint32_t raw_bytes,
                           const hd_dds_info_t *info, uint32_t mip_skip,
                           IDirect3DTexture9 *dst_gpu_tex);

/* Direct file -> staging -> GPU upload (zero extra heap copy). */
int      hd_dds_upload_file(IDirect3DDevice9 *d3d, const char *path, const hd_dds_info_t *info,
                            uint32_t mip_skip, IDirect3DTexture9 *dst_gpu_tex);

#endif /* HD_DDS_H */
