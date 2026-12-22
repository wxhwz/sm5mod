/* ============================================================================
 * hd_sm5pak.h - .sm5pak v1 Archive Mounter & Lock-Free Parallel LZ4 Reader
 * ============================================================================ */
#ifndef HD_SM5PAK_H
#define HD_SM5PAK_H

#include "hd_types.h"

void                  hd_sm5pak_init(void);
void                  hd_sm5pak_shutdown(int proc_term);

uint32_t              hd_sm5pak_get_count(void);
const hd_pak_entry_t *hd_sm5pak_get_entries(uint32_t pak_idx, uint32_t *out_count);
const char           *hd_sm5pak_get_name(uint32_t pak_idx);
int                   hd_sm5pak_is_lang_specific(uint32_t pak_idx);
void                  hd_sm5pak_entry_to_dds_info(const hd_pak_entry_t *e, hd_dds_info_t *out_info);

/* Thread-safe parallel read + LZ4 decompress (worker_slot = 0..HD_MAX_IO_WORKERS). */
int                   hd_sm5pak_read_mips(uint32_t pak_idx, uint32_t ent_idx, uint32_t mip_skip,
                                          uint32_t worker_slot, uint8_t **out_buf,
                                          uint32_t *out_bytes, uint32_t *out_disk_bytes);

#endif /* HD_SM5PAK_H */
