/* ============================================================================
 * sm5_crc32.h - Shared IEEE CRC32 and D3D9 shader bytecode / CTAB helpers
 * ============================================================================ */
#ifndef SM5_CRC32_H
#define SM5_CRC32_H

#include "sm5_core.h"

uint32_t sm5_crc32(const void *data, size_t len);
uint32_t sm5_crc32_update(uint32_t crc, const void *data, size_t len);

/* Returns exact byte length of a D3D9 VS/PS token stream (including 0x0000FFFF end token),
 * or 0 if invalid / unreadable / exceeds max_dwords.
 * If want_hi != 0 (0xFFFE0000u for VS, 0xFFFF0000u for PS), requires matching version high word. */
uint32_t sm5_shader_bytecode_len(const uint32_t *tokens, uint32_t max_dwords);
uint32_t sm5_shader_bytecode_len_typed(const uint32_t *tokens, uint32_t want_hi, uint32_t max_dwords);

/* Computes (len_bytes, crc32) for a D3D9 shader token stream in one pass. */
uint32_t sm5_shader_crc32(const uint32_t *tokens, uint32_t *out_len_bytes);

/* Finds a named constant inside embedded D3D9 CTAB comment block.
 * Returns 1 and writes register index + register count if found, else 0. */
int sm5_shader_ctab_find(const uint32_t *tokens, uint32_t byte_len,
                         const char *const_name, uint16_t *out_reg_idx,
                         uint16_t *out_reg_cnt);

#endif /* SM5_CRC32_H */
