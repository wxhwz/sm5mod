/* ============================================================================
 * shadow_unit_pool.h - Unit Shadow Caster List Expansion & Shared Bind Pool
 *
 * Expands the 50-slot unit shadow visible list up to 1024 casters with an
 * O(log K) max-heap priority evictor (protecting players & officers), expands
 * the shadow coordinator row/slot buffers, and decouples the shared bind-element
 * bump pool expansion so UnitCap > 150 remains safe even if unit shadow hooks
 * are disabled.
 * ============================================================================ */
#ifndef GFX_SHADOW_UNIT_POOL_H
#define GFX_SHADOW_UNIT_POOL_H

#include "sm5_core.h"

void gfx_shadow_unit_register_params(void);
int  gfx_shadow_unit_install(void);
void gfx_shadow_unit_shutdown(void);

int  gfx_shadow_unit_is_active(void);
int  gfx_shadow_unit_get_last_dist_for_act(const void *p_act, float *out_dist);

#endif /* GFX_SHADOW_UNIT_POOL_H */
