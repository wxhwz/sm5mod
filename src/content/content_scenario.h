/* ============================================================================
 * content_scenario.h - PS2 Special Scenario Engine & Extended Battle Content
 *
 * Migrated from _portmod/src/port_scenario.c (Phase 3C).
 * Implements:
 *   - 63-slot scenario tables (45 stock + 18 PS2 Special) & 20-faction expansion
 *   - M8.2 hybrid vanilla/Special scenario routing (PurePC / Hybrid / ForceSP)
 *   - 18 PS2 Special condition/action opcodes (cond 340..380, act 620..740)
 *   - Stage 23/25/26/27 custom gimmick state machines & HUD gate targeting
 *   - Extended voice limits, 43-track BGMLink_ext.g1l support, save guard
 * ============================================================================ */
#ifndef SM5_CONTENT_SCENARIO_H
#define SM5_CONTENT_SCENARIO_H

#include "sm5_core.h"

void content_scenario_register_params(void);
void content_scenario_install(void);
void content_scenario_log_stats(void);

int content_scenario_get_map_id(int scen_id);
int content_scenario_get_bgroup_id(int scen_id);
void content_scenario_get_unitcap_p1(uint8_t *sc, uint32_t *out_cap, uint8_t **out_p1);

#endif /* SM5_CONTENT_SCENARIO_H */
