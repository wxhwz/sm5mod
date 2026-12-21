/* ============================================================================
 * hd_vfs.h - Unified Official-Path HD Asset VFS (.sm5pak + Loose Overrides)
 * ============================================================================ */
#ifndef HD_VFS_H
#define HD_VFS_H

#include "hd_types.h"

typedef struct hd_vfs_container_s hd_vfs_container_t;

void        hd_vfs_init(void);
void        hd_vfs_shutdown(int proc_term);
uint32_t    hd_vfs_rescan_overrides(void);

uint64_t    hd_vfs_sample_gt1g_hash(const uint8_t *buf, size_t sz);
void        hd_vfs_record_block(void *p_block, int entry_id);
int         hd_vfs_lookup_block(const void *p_block);
const char *hd_vfs_entry_path(int entry_id);
uint32_t    hd_vfs_entry_count(void);

const hd_vfs_container_t *hd_vfs_find_container(int entry_id, uint64_t sample_hash);

/* Extended lookup with effg1t sub[0] (entry 22, count>=122) compatibility hash fallback. */
const hd_vfs_container_t *hd_vfs_find_container_ex(int entry_id, const uint8_t *gt1g_buf,
                                                   size_t gt1g_sz, uint64_t *io_sample_hash);

/* Thread-safe snapshot queries for diffuse and companion normal map slots. */
int      hd_vfs_get_source(const hd_vfs_container_t *c, uint32_t tex_idx, hd_vfs_source_t *out_src);
uint32_t hd_vfs_enum_container_indices(const hd_vfs_container_t *c, uint16_t *out_indices, uint32_t max_cnt);
int      hd_vfs_resolve_latest(int entry_id, uint64_t sample_hash, uint32_t tex_idx, hd_vfs_source_t *out_src);

int      hd_vfs_get_companion_source(const hd_vfs_container_t *c, uint32_t tex_idx, hd_vfs_source_t *out_src);
uint32_t hd_vfs_enum_companion_indices(const hd_vfs_container_t *c, uint16_t *out_indices, uint32_t max_cnt);
int      hd_vfs_resolve_latest_companion(int entry_id, uint64_t sample_hash, uint32_t tex_idx, hd_vfs_source_t *out_src);

int      hd_vfs_has_model_override(int entry_id, char *out_path, size_t cap);
int      hd_vfs_find_companion_map(const char *albedo_dds_path, const char *suffix, char *out_path, size_t cap);

/* Lightweight read-only mount status snapshot for overlay diagnostics. */
typedef struct hd_vfs_status_s {
    int      initialized;
    uint32_t pak_count;
    uint32_t active_slots;
    uint32_t companion_nrm_slots;
} hd_vfs_status_t;

void     hd_vfs_get_status(hd_vfs_status_t *out);

#endif /* HD_VFS_H */
