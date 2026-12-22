/* ============================================================================
 * slot_pools.h - Unified Scene Capacity & Pool Relocator (PoolSwap + B80..B83)
 *
 * Consolidates all five interdependent scene capacity expansions:
 *   - S0 PoolSwap: 1 MiB ResTable allocator vtable overflow -> private Win32 heap
 *   - B80: Draw-slot array (B-channel 1216 -> 40960, C-channel 512 -> 16384/bank)
 *          + coordinator prim-entry count & 8-site matrix arena (1P + 2P)
 *   - B81: Shadow point pool (L3, 4 MiB), object reference table (L2, 256 -> 5120),
 *          per-view cap group (2B550/554/558), per-model counters, row-index clamp
 *   - B82: 700/200 visible-chain object pools -> DLL (14000 / 4000, 20x)
 *   - B83: Per-view effect table (5 -> 100) + CActWeapon motion pool (10 -> 200)
 *          + 2P cross-view motion deduplication
 * ============================================================================ */
#ifndef GFX_SCENE_SLOT_POOLS_H
#define GFX_SCENE_SLOT_POOLS_H

#include "sm5_core.h"

void gfx_slot_pools_register_params(void);
int  gfx_slot_pools_install(void);
void gfx_slot_pools_shutdown(int proc_term);

/* Returns 1 if B80 already expanded the 8 matrix-arena sites (draw_dist skips B29). */
int  gfx_slot_pools_owns_mat_arena(void);

/* Query relocated B81 L2 object-reference tables (for tree_billboard & shadow_coverage). */
int  gfx_slot_pools_get_ref_tables(uint32_t view, void ***out_obj,
                                   uint8_t **out_cull, uint32_t *out_cap);

#endif /* GFX_SCENE_SLOT_POOLS_H */
