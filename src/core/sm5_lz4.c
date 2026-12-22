/* ============================================================================
 * sm5_lz4.c - Standard LZ4 Raw Block Codec + xxHash64 (ported from hd_lz4.c)
 * ============================================================================ */
#include "sm5_lz4.h"
#include <stdlib.h>
#include <string.h>

#define LZ4_HASH_LOG      14
#define LZ4_HASH_SIZE     (1 << LZ4_HASH_LOG)
#define LZ4_MIN_MATCH     4
#define LZ4_LAST_LITERALS 5
#define LZ4_MFLIMIT       12
#define LZ4_MAX_DISTANCE  65535
#define LZ4_SKIP_TRIGGER  6

static inline uint32_t lz4_rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static inline uint16_t lz4_rd16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}

static inline void lz4_wr16(uint8_t *p, uint16_t v)
{
    memcpy(p, &v, 2);
}

static inline uint32_t lz4_hash4(uint32_t seq)
{
    return (seq * 2654435761u) >> (32 - LZ4_HASH_LOG);
}

static inline void lz4_wild_copy8(uint8_t *dst, const uint8_t *src, uint8_t *dst_end)
{
    do {
        memcpy(dst, src, 8);
        dst += 8;
        src += 8;
    } while (dst < dst_end);
}

int sm5_lz4_compress(const uint8_t *src, int src_size, uint8_t *dst, int dst_cap)
{
    uint32_t *ht;
    const uint8_t *ip, *anchor, *iend, *mflimit, *matchlimit;
    uint8_t *op, *olimit;

    if (!src || !dst || src_size <= 0 || src_size > SM5_LZ4_MAX_INPUT_SIZE || dst_cap <= 0)
        return 0;

    ht = (uint32_t *)calloc(LZ4_HASH_SIZE, sizeof(uint32_t));
    if (!ht)
        return 0;

    ip         = src;
    anchor     = src;
    iend       = src + src_size;
    mflimit    = (src_size >= LZ4_MFLIMIT) ? (iend - LZ4_MFLIMIT) : src;
    matchlimit = (src_size >= LZ4_LAST_LITERALS) ? (iend - LZ4_LAST_LITERALS) : src;
    op         = dst;
    olimit     = dst + dst_cap;

    if (src_size < LZ4_MFLIMIT + 1)
        goto last_literals;

    ht[lz4_hash4(lz4_rd32(ip))] = 0;
    ip++;

    for (;;) {
        const uint8_t *match = NULL;
        uint32_t step = 1;
        uint32_t search_step = (1u << LZ4_SKIP_TRIGGER);
        uint8_t *token;
        size_t lit_len, match_len;
        const uint8_t *match_start;

        for (;;) {
            uint32_t cur_seq, h, ref_off, cur_off;
            if (ip > mflimit)
                goto last_literals;
            cur_seq = lz4_rd32(ip);
            h       = lz4_hash4(cur_seq);
            ref_off = ht[h];
            cur_off = (uint32_t)(ip - src);
            ht[h]   = cur_off;

            if (cur_off > ref_off && (cur_off - ref_off) <= LZ4_MAX_DISTANCE) {
                match = src + ref_off;
                if (lz4_rd32(match) == cur_seq)
                    break;
            }
            ip += step;
            step = search_step++ >> LZ4_SKIP_TRIGGER;
        }

        while (ip > anchor && match > src && ip[-1] == match[-1]) {
            ip--;
            match--;
        }

        lit_len = (size_t)(ip - anchor);
        if (op + 1 + lit_len + (lit_len / 255) + 8 > olimit) {
            free(ht);
            return 0;
        }

        token = op++;
        if (lit_len >= 15) {
            size_t rem = lit_len - 15;
            *token = 0xF0u;
            while (rem >= 255) { *op++ = 255; rem -= 255; }
            *op++ = (uint8_t)rem;
        } else {
            *token = (uint8_t)(lit_len << 4);
        }
        if (lit_len > 0) {
            memcpy(op, anchor, lit_len);
            op += lit_len;
        }

    next_match:
        lz4_wr16(op, (uint16_t)(ip - match));
        op += 2;

        ip    += LZ4_MIN_MATCH;
        match += LZ4_MIN_MATCH;
        match_start = ip;
        while (ip + 4 <= matchlimit && lz4_rd32(ip) == lz4_rd32(match)) {
            ip += 4;
            match += 4;
        }
        while (ip < matchlimit && *ip == *match) {
            ip++;
            match++;
        }

        match_len = (size_t)(ip - match_start);
        if (op + (match_len / 255) + 6 > olimit) {
            free(ht);
            return 0;
        }
        if (match_len >= 15) {
            size_t rem = match_len - 15;
            *token |= 0x0Fu;
            while (rem >= 255) { *op++ = 255; rem -= 255; }
            *op++ = (uint8_t)rem;
        } else {
            *token |= (uint8_t)match_len;
        }

        anchor = ip;
        if (ip > mflimit)
            break;

        ht[lz4_hash4(lz4_rd32(ip - 2))] = (uint32_t)((ip - 2) - src);
        {
            uint32_t cur_seq = lz4_rd32(ip);
            uint32_t h       = lz4_hash4(cur_seq);
            uint32_t ref_off = ht[h];
            uint32_t cur_off = (uint32_t)(ip - src);
            ht[h] = cur_off;
            if (cur_off > ref_off && (cur_off - ref_off) <= LZ4_MAX_DISTANCE &&
                lz4_rd32(src + ref_off) == cur_seq) {
                match = src + ref_off;
                if (op + 3 > olimit) { free(ht); return 0; }
                token = op++;
                *token = 0;
                goto next_match;
            }
        }
        ip++;
    }

last_literals:
    {
        size_t last_run = (size_t)(iend - anchor);
        if (op + 1 + last_run + (last_run / 255) + 1 > olimit) {
            free(ht);
            return 0;
        }
        if (last_run >= 15) {
            size_t rem = last_run - 15;
            *op++ = 0xF0u;
            while (rem >= 255) { *op++ = 255; rem -= 255; }
            *op++ = (uint8_t)rem;
        } else {
            *op++ = (uint8_t)(last_run << 4);
        }
        if (last_run > 0) {
            memcpy(op, anchor, last_run);
            op += last_run;
        }
    }

    free(ht);
    return (int)(op - dst);
}

int sm5_lz4_decompress_safe(const uint8_t *src, int src_size, uint8_t *dst, int dst_cap)
{
    const uint8_t *ip, *iend;
    uint8_t *op, *oend, *oend_fast;

    if (!src || !dst || src_size < 0 || dst_cap < 0)
        return -1;
    if (src_size == 0)
        return (dst_cap == 0) ? 0 : -1;

    ip        = src;
    iend      = src + src_size;
    op        = dst;
    oend      = dst + dst_cap;
    oend_fast = (dst_cap >= 16) ? (oend - 16) : dst;

    for (;;) {
        uint32_t token, offset;
        size_t lit_len, match_len;
        const uint8_t *match;

        if (ip >= iend) return -2;
        token = *ip++;

        lit_len = token >> 4;
        if (lit_len == 15) {
            uint8_t s;
            do {
                if (ip >= iend) return -3;
                s = *ip++;
                lit_len += s;
            } while (s == 255);
        }

        if (lit_len > (size_t)(iend - ip) || lit_len > (size_t)(oend - op))
            return -4;

        if (lit_len > 0) {
            if (op + lit_len <= oend_fast && ip + lit_len + 8 <= iend)
                lz4_wild_copy8(op, ip, op + lit_len);
            else
                memcpy(op, ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }

        if (ip == iend)
            break;

        if (ip + 2 > iend) return -5;
        offset = lz4_rd16(ip);
        ip += 2;
        if (offset == 0 || offset > (size_t)(op - dst))
            return -6;

        match_len = (token & 0x0Fu) + LZ4_MIN_MATCH;
        if ((token & 0x0Fu) == 15) {
            uint8_t s;
            do {
                if (ip >= iend) return -7;
                s = *ip++;
                match_len += s;
            } while (s == 255);
        }

        if (match_len > (size_t)(oend - op))
            return -8;

        match = op - offset;
        if (offset >= 8 && op + match_len <= oend_fast) {
            lz4_wild_copy8(op, match, op + match_len);
            op += match_len;
        } else if (offset >= match_len) {
            memcpy(op, match, match_len);
            op += match_len;
        } else if (offset == 1) {
            memset(op, *match, match_len);
            op += match_len;
        } else {
            size_t k;
            for (k = 0; k < match_len; k++)
                op[k] = match[k];
            op += match_len;
        }
    }

    return (int)(op - dst);
}

static inline uint64_t xxh_rotl64(uint64_t x, int r)
{
    return (x << r) | (x >> (64 - r));
}

uint64_t sm5_xxh64(const void *data, size_t len, uint64_t seed)
{
    const uint64_t P1 = 0x9E3779B185EBCA87ULL;
    const uint64_t P2 = 0xC2B2AE3D27D4EB4FULL;
    const uint64_t P3 = 0x165667B19E3779F9ULL;
    const uint64_t P4 = 0x85EBCA77C2B2AE63ULL;
    const uint64_t P5 = 0x27D4EB2F165667C5ULL;
    const uint8_t *p = (const uint8_t *)data;
    const uint8_t *end = p + len;
    uint64_t h64;

    if (len >= 32) {
        uint64_t v1 = seed + P1 + P2;
        uint64_t v2 = seed + P2;
        uint64_t v3 = seed;
        uint64_t v4 = seed - P1;
        const uint8_t *lim = end - 32;
        do {
            uint64_t k1, k2, k3, k4;
            memcpy(&k1, p, 8);
            memcpy(&k2, p + 8, 8);
            memcpy(&k3, p + 16, 8);
            memcpy(&k4, p + 24, 8);
            v1 = xxh_rotl64(v1 + k1 * P2, 31) * P1;
            v2 = xxh_rotl64(v2 + k2 * P2, 31) * P1;
            v3 = xxh_rotl64(v3 + k3 * P2, 31) * P1;
            v4 = xxh_rotl64(v4 + k4 * P2, 31) * P1;
            p += 32;
        } while (p <= lim);
        h64 = xxh_rotl64(v1, 1) + xxh_rotl64(v2, 7) + xxh_rotl64(v3, 12) + xxh_rotl64(v4, 18);
        v1 = xxh_rotl64(v1 * P2, 31) * P1; h64 = (h64 ^ v1) * P1 + P4;
        v2 = xxh_rotl64(v2 * P2, 31) * P1; h64 = (h64 ^ v2) * P1 + P4;
        v3 = xxh_rotl64(v3 * P2, 31) * P1; h64 = (h64 ^ v3) * P1 + P4;
        v4 = xxh_rotl64(v4 * P2, 31) * P1; h64 = (h64 ^ v4) * P1 + P4;
    } else {
        h64 = seed + P5;
    }

    h64 += (uint64_t)len;
    while (p + 8 <= end) {
        uint64_t k1;
        memcpy(&k1, p, 8);
        k1 = xxh_rotl64(k1 * P2, 31) * P1;
        h64 = xxh_rotl64(h64 ^ k1, 27) * P1 + P4;
        p += 8;
    }
    if (p + 4 <= end) {
        uint32_t k1;
        memcpy(&k1, p, 4);
        h64 = xxh_rotl64(h64 ^ ((uint64_t)k1 * P1), 23) * P2 + P3;
        p += 4;
    }
    while (p < end) {
        h64 = xxh_rotl64(h64 ^ ((uint64_t)(*p) * P5), 11) * P1;
        p++;
    }
    h64 ^= h64 >> 33; h64 *= P2;
    h64 ^= h64 >> 29; h64 *= P3;
    h64 ^= h64 >> 32;
    return h64;
}
