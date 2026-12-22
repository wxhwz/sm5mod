/* ============================================================================
 * vfs_portpak.h - .portpak v1 Archive Mounting, 4096-Slot Shadow LINKDATA
 *                 Archive & Zero-Conflict VFS Layer
 *
 * Registers as Stage 1 (override handler) on unified vfs_dispatch (0x004021D0).
 * ============================================================================ */
#ifndef SM5_VFS_PORTPAK_H
#define SM5_VFS_PORTPAK_H

#include "sm5_core.h"

#define VFS_PORTPAK_MAGIC_STR   "SM5PPAK1"
#define VFS_PORTPAK_VERSION     1u
#define VFS_PORTPAK_FLAG_RAW    0x00000000u
#define VFS_PORTPAK_FLAG_LZ4    0x00000001u
#define VFS_LINKDATA_MAX_SLOTS  4096u

void     vfs_portpak_register_params(void);
int      vfs_portpak_is_enabled(void);
int      vfs_portpak_install(void);
void     vfs_portpak_shutdown(int process_terminating);

/* Query mounted VFS entries (stock overrides 0..N-1 or virtual 2000..4095). */
int      vfs_portpak_has_entry(uint32_t entry_id, uint32_t *out_size);
int      vfs_portpak_read_entry_slice(uint32_t entry_id, uint32_t offset, uint32_t size, void *dst);
int      vfs_portpak_voice_ext_ready(uint32_t *out_size);

/* Optional load-time entry transform (invoked on full-entry BlockHeap load of a
 * mounted .portpak or loose override entry when p_block == NULL && offset == 0 &&
 * max_bytes == 0).
 * May return p_loaded unchanged or a replacement BlockHeap buffer (freeing p_loaded).
 * Contract:
 *   - If returning NULL, the callback is responsible for having freed p_loaded.
 *   - g_shadow_archive / vfs_portpak_has_entry() retain the raw mounted entry size, so
 *     size-changing transforms are only safe for entries whose archive size is never
 *     queried directly by the engine (e.g. BulletData #1564/#1565).
 * Safe to call BEFORE vfs_portpak_install() to avoid boot-order races. */
typedef void *(*vfs_portpak_transform_fn)(uint32_t entry_id, void *p_loaded, uint32_t size);
int      vfs_portpak_register_transform(uint32_t entry_id, vfs_portpak_transform_fn fn);

/* Thread-safely read an unmodified stock entry directly from the original
 * LINKDATA_*.BIN archive into caller-provided dst[dst_cap] (bypasses .portpak
 * overrides and BlockHeap; serialized internally against concurrent callers). */
int      vfs_portpak_read_stock_entry(uint32_t entry_id, void *dst, uint32_t dst_cap, uint32_t *out_size);

/* Resolve a relative asset path (e.g. "packs\\BGMLink_ext.g1l") against
 * <mod_dir> first, then fallback to <game_dir>\_portmod for zero-copy
 * compatibility with existing asset packs. */
int      vfs_portpak_resolve_asset_path(const char *rel_or_abs, char *out_buf, size_t out_cap);

/* Lightweight read-only mount status snapshot for overlay diagnostics. */
typedef struct vfs_portpak_status_s {
    int      installed;
    int      enabled_cfg;
    int      packs_cfg;
    uint32_t pak_count;
    uint32_t l1_pak_count;
    uint32_t l2_pak_count;
    uint32_t override_entries;
    uint32_t virtual_entries;
    uint32_t loose_entries;
} vfs_portpak_status_t;

void     vfs_portpak_get_status(vfs_portpak_status_t *out);

#endif /* SM5_VFS_PORTPAK_H */
