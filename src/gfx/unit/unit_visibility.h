/* ============================================================================
 * unit_visibility.h - Unit Visibility & Camp Retire/Spawn Management
 *
 * Includes:
 *   - G12: Remove unit-count density fade (0x508E1F)
 *   - B84: Far-unit render gate (10000 -> 14000u), 32-bit camp retire,
 *          synced camp word, named-officer sort bias, and smart two-pass
 *          ScanNearbyRows.
 *
 * NOTE: Legacy G14 is intentionally excluded.
 * ============================================================================ */
#ifndef SM5_GFX_UNIT_VISIBILITY_H
#define SM5_GFX_UNIT_VISIBILITY_H

#include "sm5_core.h"

void gfx_unit_vis_register_params(void);
int  gfx_unit_vis_install(void);

#endif /* SM5_GFX_UNIT_VISIBILITY_H */
