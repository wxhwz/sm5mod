/* ============================================================================
 * audio_combat_mix.h - Battle SFX Multi-Profile, Live dB Mixer & Extended
 *                      Bank/SE Routing Engine
 *
 * Converged with Phase 2 audio_volume (via aud_volume_set_combat_mix_overrides)
 * and decoupled from Phase 3 content modules via generic registration APIs:
 *   - aud_combat_mix_register_bank_override() : route bank_idx -> (hdr_vid, dat_vid)
 *   - aud_combat_mix_register_se_range()      : custom SE ID -> (port, slot, offset)
 *   - aud_combat_mix_register_action_se()     : extend 245-slot Action-SE table
 *   - aud_combat_mix_require_bank3_ext()      : ensure Bank 3 W81/W82 mounted
 * ============================================================================ */
#ifndef SM5_AUDIO_COMBAT_MIX_H
#define SM5_AUDIO_COMBAT_MIX_H

#include "sm5_core.h"

/* Callback to resolve a custom extended SE ID into engine CSEManager resolved_t:
 *   out_resolved[0] = port (0..4)
 *   out_resolved[1] = slot (0..15)
 *   out_resolved[2] = wave/prog offset within bank
 *   out_resolved[3] = float f_min_dist (copied via memcpy)
 *   out_resolved[4] = float f_max_dist (copied via memcpy)
 * Return 1 if resolved, 0 otherwise. */
typedef uint8_t (__cdecl *aud_cmix_se_resolve_fn)(const int32_t *p_se_mgr,
                                                  uint32_t n_se_id,
                                                  uint32_t *out_resolved);

void aud_combat_mix_register_params(void);
int  aud_combat_mix_install(void);
void aud_combat_mix_shutdown(void);

/* Generic registration APIs (must be called BEFORE aud_combat_mix_install()) */
int  aud_combat_mix_register_bank_override(uint32_t bank_idx,
                                           uint32_t hdr_vid,
                                           uint32_t dat_vid);
int  aud_combat_mix_register_se_range(uint32_t se_start,
                                      uint32_t se_end,
                                      aud_cmix_se_resolve_fn cb);
int  aud_combat_mix_register_action_se(uint32_t action_idx, uint32_t se_id);
void aud_combat_mix_require_bank3_ext(void);

/* Query active profile (0=Vanilla, 1=PS3 Empires, 2=PS2 Special) */
int  aud_combat_mix_get_active_profile(void);

#endif /* SM5_AUDIO_COMBAT_MIX_H */
