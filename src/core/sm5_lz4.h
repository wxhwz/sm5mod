/* ============================================================================
 * sm5_lz4.h - Unified Zero-Dependency LZ4 Raw Block Codec + xxHash64
 * ============================================================================ */
#ifndef SM5_LZ4_H
#define SM5_LZ4_H

#include "sm5_core.h"

#define SM5_LZ4_MAX_INPUT_SIZE 0x7E000000

static inline int sm5_lz4_compress_bound(int input_size)
{
    if (input_size <= 0 || input_size > SM5_LZ4_MAX_INPUT_SIZE)
        return 0;
    return input_size + (input_size / 255) + 16;
}

int      sm5_lz4_compress(const uint8_t *src, int src_size, uint8_t *dst, int dst_cap);
int      sm5_lz4_decompress_safe(const uint8_t *src, int src_size, uint8_t *dst, int dst_cap);
uint64_t sm5_xxh64(const void *data, size_t len, uint64_t seed);

#endif /* SM5_LZ4_H */
