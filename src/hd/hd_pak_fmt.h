/* ============================================================================
 * hd_pak_fmt.h - .sm5pak v1 Binary Archive Format (Single Source of Truth)
 *
 * Shared by the 32-bit runtime (sm5mod.dll) and offline packer (sm5_pak_tool).
 * All integers are fixed-width little-endian; all payload segments are
 * 64-byte aligned; MipTop and MipTail are stored contiguously per entry so
 * sync full-load reads both in a single I/O request while progressive mode
 * can read MipTail alone (<0.5 MB) and promote MipTop asynchronously.
 * ============================================================================ */
#ifndef HD_PAK_FMT_H
#define HD_PAK_FMT_H

#include <stdint.h>

#define HD_PAK_MAGIC                  0x314B5035u /* "5PK1" */
#define HD_PAK_VERSION                1u
#define HD_PAK_ALIGN                  64u

/* Header flags */
#define HD_PAK_HDR_FLAG_LZ4           (1u << 0)
#define HD_PAK_HDR_FLAG_COMPANION_NRM (1u << 1) /* Archive stores BC5/ATI2 companion normal maps */

/* Per-entry flags */
#define HD_PAK_ENT_FLAG_TAIL_LZ4      (1u << 0) /* MipTail payload is LZ4 raw block */
#define HD_PAK_ENT_FLAG_TOP_LZ4       (1u << 1) /* MipTop payload is LZ4 raw block */
#define HD_PAK_ENT_FLAG_HAS_TOP       (1u << 2) /* tail_start_mip > 0 and top_raw_size > 0 */
#define HD_PAK_ENT_FLAG_COMPANION_NRM (1u << 3) /* Entry is a companion tangent-space normal map */

#pragma pack(push, 1)

typedef struct hd_pak_header_s {
    uint32_t magic;            /* HD_PAK_MAGIC ("5PK1") */
    uint32_t version;          /* HD_PAK_VERSION (1) */
    uint32_t flags;            /* HD_PAK_HDR_FLAG_* */
    uint32_t entry_count;      /* Number of hd_pak_entry_t records */
    uint64_t index_offset;     /* 64B-aligned byte offset of entry table */
    uint64_t index_bytes;      /* entry_count * sizeof(hd_pak_entry_t) */
    uint64_t total_raw_bytes;  /* Sum of uncompressed mip payload bytes */
    uint64_t total_comp_bytes; /* Sum of stored payload bytes (excluding padding) */
    uint64_t index_hash64;     /* xxHash64 over the raw entry table */
    uint8_t  reserved[8];
} hd_pak_header_t;

typedef struct hd_pak_entry_s {
    int32_t  entry_id;         /* 0..N-1 for official LINKDATA entry, -1 for by_hash */
    uint16_t tex_idx;          /* Texture slot index inside GT1G (0..511) */
    uint8_t  flags;            /* HD_PAK_ENT_FLAG_* */
    uint8_t  ksg_fmt_idx;      /* Engine format index (1=A8R8G8B8, 6=DXT1, 7=DXT3, 8=DXT5) */

    uint64_t sample_hash;      /* 0 for normal entry_id; non-zero for by_hash containers */

    uint16_t width;            /* Full mip0 width (1..16384) */
    uint16_t height;           /* Full mip0 height (1..16384) */
    uint8_t  mips;             /* Total mip count (1..16) */
    uint8_t  tail_start_mip;   /* First mip in MipTail segment (0..mips-1) */
    uint8_t  is_compressed;    /* 1 = block compressed (BC1/2/3/5), 0 = linear */
    uint8_t  elem_bytes;       /* block_bytes if compressed, bytes_per_pixel if linear */

    uint32_t d3d_fmt;          /* D3DFORMAT value */
    uint32_t raw_hash32;       /* 32-bit digest of uncompressed full mip chain */

    /* MipTop: mips [0 .. tail_start_mip - 1] (empty when tail_start_mip == 0) */
    uint64_t top_offset;       /* 64B-aligned file offset (0 if no top segment) */
    uint32_t top_comp_size;    /* Stored byte size */
    uint32_t top_raw_size;     /* Uncompressed byte size */

    /* MipTail: mips [tail_start_mip .. mips - 1] (always present) */
    uint64_t tail_offset;      /* 64B-aligned file offset (immediately follows MipTop) */
    uint32_t tail_comp_size;   /* Stored byte size */
    uint32_t tail_raw_size;    /* Uncompressed byte size */

    uint64_t source_mtime;     /* Source DDS FILETIME (64-bit) at pack time */
    uint8_t  reserved[8];
} hd_pak_entry_t;

#pragma pack(pop)

_Static_assert(sizeof(hd_pak_header_t) == 64, "hd_pak_header_t must be 64 bytes");
_Static_assert(sizeof(hd_pak_entry_t) == 80,  "hd_pak_entry_t must be 80 bytes");

#endif /* HD_PAK_FMT_H */
