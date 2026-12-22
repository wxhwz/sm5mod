/* ============================================================================
 * vfs_dispatch.h - Unified Single-Point LINKDATA Entry Load Dispatcher
 *
 * Sole owner of the R_LinkData_LoadEntry_S191 (TW: 0x004021D0) detour.
 * Replaces the transitional 3-way split (0x4021D0 / 0x4021D6 / 0x4022AB) with
 * a deterministic 4-stage pipeline:
 *   1. Override handler  (vfs_portpak: .portpak, loose overrides, virtual slots,
 *                         voice_ext.bin)
 *   2. FastLoad handler  (vfs_fastload: lock-free OVERLAPPED IO + inline LZP2)
 *   3. Vanilla fallback  (original R_LinkData_LoadEntry_S191 trampoline)
 *   4. Post-load hooks   (hd_vfs_record_block, etc., invoked whenever result != NULL)
 * ============================================================================ */
#ifndef SM5_VFS_DISPATCH_H
#define SM5_VFS_DISPATCH_H

#include "sm5_core.h"

/* Stage 1/2 intercept handler.
 * Set *out_handled = 1 if this handler took ownership (returning either the
 * loaded buffer or NULL on terminal failure/exit).
 * Set *out_handled = 0 to fall through to the next stage / vanilla loader. */
typedef void *(*vfs_load_handler_fn)(void *p_archive, int entry_id, void *p_block,
                                     uint32_t entry_offset, uint32_t max_bytes,
                                     int *out_handled);

/* Stage 4 post-load observer, called when any stage returns a non-NULL block. */
typedef void (*vfs_post_load_cb_fn)(void *p_result, int entry_id);

/* Install / query / tear down the single fn_load_entry detour. */
int  vfs_dispatch_install(void);
void vfs_dispatch_shutdown(int process_terminating);
int  vfs_dispatch_is_installed(void);

/* Register/clear pipeline callbacks (passing a non-NULL callback automatically
 * ensures vfs_dispatch_install() has been executed). */
int  vfs_dispatch_set_override_handler(vfs_load_handler_fn fn);
int  vfs_dispatch_set_fastload_handler(vfs_load_handler_fn fn);
int  vfs_dispatch_add_post_load(vfs_post_load_cb_fn cb);
void vfs_dispatch_remove_post_load(vfs_post_load_cb_fn cb);

/* Shared game BlockHeap, vanilla loader & exit-state helpers used by VFS stages. */
void *vfs_dispatch_call_vanilla(void *p_archive, int entry_id, void *p_block,
                                uint32_t entry_offset, uint32_t max_bytes);
void *vfs_dispatch_blockheap_alloc16(uint32_t size);
void  vfs_dispatch_blockheap_free(void *p_block);
int   vfs_dispatch_game_is_exiting(void);

#endif /* SM5_VFS_DISPATCH_H */
