/* ============================================================================
 * fix_engine.h - Vanilla Engine Defect Fixes & BattleHeap 24MB Expansion
 *
 * Completely decoupled from Special content modules:
 *   - M-T1:  0x004909FB RG_Stage_InitMain_R26 OOB write guard
 *   - M-T4:  0x00590C30 35-map static weather bitmask table
 *   - P2-B1: 6 SSE2 clamped world->grid converters (NaN/negative safe)
 *   - M-T17: 0x00429495 RG_StageCtx_InitBaseTable20 undefined base guard
 *   - M-T18: 0x00522ED1 RG_Commander_SpawnStageRow empty-base dummy-row guard
 *   - M-T22: 0x00428B40/42AA30/42AFC3 42-slot musou officer weapon variant table
 *   - M-T24: 0x00429E8D area seg4 20->24 slot truncation fix
 *   - M-T25: 0x00497DC0 universal purple-water & sloped-river reflection fix
 *   - W-H10: 0x00583ACB/583B14 BattleHeap effect pool 11.96 MB -> 24.00 MB
 *   - SlotB: 0x004963AE UpdateSlotsB null-renderable skip (prevent round abort)
 *   - Guard: 0x00529050/457CDC Guard Captain watchtower-spawn fix (ground-only
 *            base spawn cells + n_kind==5 flags_98|=0x20 guard)
 * ============================================================================ */
#ifndef SM5_FIX_ENGINE_H
#define SM5_FIX_ENGINE_H

#include "sm5_core.h"

/* Optional callback registered by content_map for sloped-river WPRF v1 sampling. */
typedef uint8_t (__cdecl *fix_wprf_sampler_fn)(const float *p_pos, float *p_out_height);

void fix_engine_register_params(void);
int  fix_engine_install(void);
int  fix_engine_install_slotb_fix(void);
void fix_engine_shutdown(void);
void fix_engine_register_wprf_sampler(fix_wprf_sampler_fn cb);

#endif /* SM5_FIX_ENGINE_H */
