/* ============================================================================
 * hd_types.h - Shared Engine Structs, Config & Telemetry for src/hd/
 * ============================================================================ */
#ifndef HD_TYPES_H
#define HD_TYPES_H

#include "sm5_core.h"
#include "sm5_offsets.h"
#include "hd_pak_fmt.h"
#include <d3d9.h>

#define HD_MAX_TEX_PER_CONT   512u
#define HD_MAX_IO_WORKERS     8u
#define HD_MAX_PACKS          32u

/* ---- Verified engine texture / stream structs (cross-language invariant) ---- */

#pragma pack(push, 1)
typedef struct hd_tex_slot_s {
    IDirect3DTexture9 *p_texture;           /* +0x00 */
    void              *p_extra_meta;        /* +0x04 */
    uint16_t           n_addr_uvw_word;     /* +0x08: [3:0]=U, [7:4]=V, [11:8]=W */
    uint8_t            n_min_mag_filter;    /* +0x0A: [3:0]=MAG, [7:4]=MIN (0=PT,1=LIN,2=ANISO) */
    uint8_t            n_mip_filter;        /* +0x0B: [3:0]=MIP */
    uint8_t            n_aniso_index;       /* +0x0C */
    uint8_t            n_max_mip_level;     /* +0x0D */
    uint8_t            n_applied_mip_skip;  /* +0x0E */
    uint8_t            pad_0F;              /* +0x0F */
    float              f_lod_bias;          /* +0x10 */
    uint32_t           unk_14;              /* +0x14 */
    uint16_t           n_width_18;          /* +0x18 */
    uint16_t           n_height_1A;         /* +0x1A */
    uint16_t           n_field_1C;          /* +0x1C (2D=1, Cube=6) */
    uint16_t           n_format_mips_1E;    /* +0x1E: [7:0]=fmtIdx, [10:8]=type, [15:11]=mips */
} hd_tex_slot_t;
#pragma pack(pop)

_Static_assert(sizeof(hd_tex_slot_t) == 32, "hd_tex_slot_t must be 32 bytes");

typedef struct hd_tex_ctx_list_s {
    uint32_t                  vftable;       /* +0x00 (g_va.hd.dat_tex_ctx_list_vft) */
    uint32_t                  n_ref_count;   /* +0x04 */
    struct hd_tex_ctx_list_s *p_next;        /* +0x08 */
    struct hd_tex_ctx_list_s *p_prev;        /* +0x0C */
    int32_t                   n_slot_count;  /* +0x10 */
    hd_tex_slot_t            *p_slots;       /* +0x14 (points to +0x18) */
} hd_tex_ctx_list_t;

typedef struct hd_byte_stream_s {
    void     **vftable;     /* +0x00 (g_va.hd.dat_stream_vftable for CByteArrayInputStream) */
    uint8_t   *p_data;      /* +0x04 */
    uint32_t   n_size;      /* +0x08 */
    uint32_t   n_position;  /* +0x0C */
} hd_byte_stream_t;

typedef struct hd_stage_cache_row_s {
    IDirect3DBaseTexture9 *p_texture;        /* +0x00 */
    uint32_t               unk_04;           /* +0x04 */
    uint64_t               sampler_params;   /* +0x08 */
    float                  f_lod_bias;       /* +0x10 */
    uint32_t               unk_14;           /* +0x14 */
    hd_tex_slot_t         *p_sampler_state;  /* +0x18 */
    uint32_t               unk_1C;           /* +0x1C */
} hd_stage_cache_row_t;

_Static_assert(sizeof(hd_stage_cache_row_t) == 32, "hd_stage_cache_row_t must be 32 bytes");

static inline IDirect3DDevice9 *hd_ksg_get_d3d9(void *ksg_dev)
{
    if (!sm5_is_valid_ptr(ksg_dev))
        return NULL;
    return *(IDirect3DDevice9 **)((uint8_t *)ksg_dev + SM5_OFF_DX9DEV_ID3DDEV);
}

static inline uint8_t hd_ksg_is_device_lost(void *ksg_dev)
{
    if (!sm5_is_valid_ptr(ksg_dev))
        return 1;
    return *((const uint8_t *)ksg_dev + SM5_OFF_DX9DEV_DEVLOST);
}

static inline hd_stage_cache_row_t *hd_ksg_get_stage_cache(void *ksg_dev)
{
    if (!sm5_is_valid_ptr(ksg_dev))
        return NULL;
    return (hd_stage_cache_row_t *)((uint8_t *)ksg_dev + SM5_OFF_DX9DEV_STAGE_CACHE);
}

/* ---- DDS metadata & VFS source descriptors ---- */

typedef struct hd_dds_info_s {
    uint32_t  width;
    uint32_t  height;
    uint32_t  mips;
    D3DFORMAT d3d_fmt;
    uint8_t   ksg_fmt_idx;
    uint8_t   is_compressed;
    uint8_t   block_bytes;     /* 8 for DXT1, 16 for DXT3/DXT5/ATI2 */
    uint8_t   bytes_per_pixel; /* for uncompressed linear formats */
    uint32_t  data_offset;     /* 128 or 148 (DX10), 0 for .sm5pak */
    uint32_t  file_size;
} hd_dds_info_t;

typedef enum hd_src_kind_e {
    HD_SRC_NONE      = 0,
    HD_SRC_DDS_FILE  = 1,
    HD_SRC_PAK_ENTRY = 2
} hd_src_kind_t;

typedef struct hd_vfs_source_s {
    uint8_t       kind;           /* hd_src_kind_t */
    uint8_t       pak_idx;
    uint8_t       info_valid;
    uint8_t       tail_start_mip;
    uint32_t      pak_ent_idx;
    uint64_t      mtime;
    hd_dds_info_t info;
    char          dds_path[MAX_PATH];
} hd_vfs_source_t;

/* ---- Runtime configuration (bound to sm5_param in Phase 6B) ---- */

typedef struct hd_config_s {
    int   enable;
    int   vram_budget_mb;
    int   hd_mip_skip;
    int   fix_3d_aniso;
    int   bypass_mip_skip;
    float hd_lod_bias;
    float unit_lod_bias;          /* LOD bias for HD 3D units/weapons/items */
    float stage_obj_lod_bias;     /* LOD bias for HD 3D static stage objects */
    int   staging_cache_mb;
    int   enable_loose;           /* 1 = scan overrides\ (highest priority), 0 = packs only */
    int   enable_packs;
    int   io_threads;             /* 0 = auto min(4, max(2, cores/2)) */
    int   prefetch_budget_mb;     /* bounded CPU prefetch RAM window (default 64 MB) */
    int   progressive_streaming;  /* 0 = sync full-res (default), 1 = MipTail + async promote */
    int   stream_tail_max_dim;    /* default 512 px */
    int   stream_budget_mb;       /* max MB promoted per frame (default 16) */
    int   stream_budget_us;       /* max us spent promoting per frame (default 1500) */
    int   hot_reload;             /* 1 = Ctrl+Alt+F5 live loose DDS reload */
    int   instant_toggle;         /* 1 = Ctrl+Alt+F6 instant HD <-> Stock toggle */
    int      enable_model_override;
    int      enable_companion_maps;
    int      companion_mip_skip;  /* 0 = full companion res, 1 = drop mip0 (4x less VRAM) */
    uint32_t hotkey_reload;       /* Packed SM5_PARAM_HOTKEY: default Ctrl+Alt+F5 */
    uint32_t hotkey_toggle;       /* Packed SM5_PARAM_HOTKEY: default Ctrl+Alt+F6 */
    char     overrides_dir[MAX_PATH];
    char     packs_dir[MAX_PATH];
} hd_config_t;

extern hd_config_t g_hd_cfg;

/* ---- Runtime telemetry ---- */

typedef struct hd_stats_s {
    uint32_t      active_count;
    uint64_t      vram_bytes;
    LONG          containers_seen;
    LONG          overrides_ok;
    LONG          overrides_fail;
    LONG          aniso_upgraded;
    LONG          resets_handled;
    LONG          rebuilds_ok;
    uint32_t      packs_mounted;
    uint32_t      pak_entries;
    LONG          pak_hits;
    LONG          dds_hits;
    LONG          io_prefetch_hits;
    LONG          io_jobs_done;
    LONG          stream_queued;
    LONG          stream_promoted;
    LONG          hot_reloads_ok;
    LONG          hot_reload_scans;
    uint64_t      io_bytes_read;
    uint64_t      io_bytes_decoded;
    volatile LONG hd_bypass_active; /* 0 = HD ON, 1 = HD OFF (stock original) */
    uint32_t      companion_active;
    uint64_t      companion_vram_bytes;
    LONG          companion_ok;
    LONG          companion_fail;
} hd_stats_t;

extern volatile hd_stats_t g_hd_stats;

/* Initialize default g_hd_cfg values and resolve asset directories if unset. */
void hd_config_init_defaults(void);
void hd_resolve_asset_dirs(void);

#endif /* HD_TYPES_H */
