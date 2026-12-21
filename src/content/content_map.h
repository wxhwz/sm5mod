/* ============================================================================
 * content_map.h - 35-Map HD Expansion (Stage Tables, Sky/Fog, Water Profile)
 *
 * Expands map_id ceiling from 23 -> 35 (24..28 PS2 Special + 29..34 reserved),
 * relocates stage/sky/fog/minimap/gimmick tables, and registers the WPRF v1
 * water height sampler with fix_engine_register_wprf_sampler().
 * ============================================================================ */
#ifndef SM5_CONTENT_MAP_H
#define SM5_CONTENT_MAP_H

#include "sm5_core.h"

#define CONTENT_MAP_COUNT_STOCK 23u
#define CONTENT_MAP_COUNT_EXT   35u

void content_map_register_params(void);
int  content_map_install(void);
void content_map_log_stats(void);

/* WPRF v1 water-profile sampler (signature matches sm5_wprf_sampler_fn) */
uint8_t __cdecl content_map_sample_water_profile(const float *p_pos, float *p_out_height);

/* Optional scenario -> map_id resolver registered by content_scenario (for ForceScenario) */
typedef int (*content_scen_map_resolver_fn)(int scen_id);
void content_map_set_scen_map_resolver(content_scen_map_resolver_fn fn);

#endif /* SM5_CONTENT_MAP_H */
