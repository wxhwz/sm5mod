/* ============================================================================
 * shadow_item.h - Supply Item & Attachment Shadow Distance / Pool Expansion
 *
 * Extends supply item / attachment HQ shadow range (default 15000u) and expands
 * the 20-slot visible attachment table (20 -> 100) and ShadowNormal coordinator
 * (n_layer=20 -> 100, n_col=40 -> 200) with nearest-distance hysteresis eviction.
 * ============================================================================ */
#ifndef GFX_SHADOW_ITEM_H
#define GFX_SHADOW_ITEM_H

#include "sm5_core.h"

void gfx_shadow_item_register_params(void);
int  gfx_shadow_item_install(void);
void gfx_shadow_item_shutdown(void);

int  gfx_shadow_item_is_active(void);

#endif /* GFX_SHADOW_ITEM_H */
