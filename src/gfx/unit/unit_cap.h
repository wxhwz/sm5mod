/* ============================================================================
 * unit_cap.h - Unified External-Pool & Continuous-ID-Space Unit Capacity
 *
 * Externalizes all 8 coupled unit pools (P1..P8), P9 ActorQuadTree, P10A/P10B
 * hit bitmasks, and double-buffered skinning matrix banks into 64-byte-aligned
 * VirtualAlloc arenas, expanding active human unit capacity from 150 up to 1024
 * with 100% pre-flight signature verification and reverse-order atomic rollback.
 * ============================================================================ */
#ifndef SM5_GFX_UNIT_CAP_H
#define SM5_GFX_UNIT_CAP_H

#include "sm5_core.h"

void     gfx_unitcap_register_params(void);
int      gfx_unitcap_install(void);
void     gfx_unitcap_shutdown(int proc_term);

int      gfx_unitcap_is_active(void);
uint32_t gfx_unitcap_get_cap(void);
uint32_t gfx_unitcap_get_2p_reserve(void);
void    *gfx_unitcap_get_p1_states(void);
void    *gfx_unitcap_get_p2_main(void);

#endif /* SM5_GFX_UNIT_CAP_H */
