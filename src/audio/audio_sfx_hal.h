/* ============================================================================
 * audio_sfx_hal.h - Native KslSeDriver HAL Takeover (228 Voices, HRTF, Reverb)
 *
 * Sits strictly below combat_mix (PS2/PS3 SFX profiles, 2D player hits, crowd
 * dedup, hit boost) and exposes a clean Bank/SE resolver registration hook
 * for Phase 3 content modules (SP weapons, Meng Huo Bank 67 / SE 1343..1361).
 * ============================================================================ */
#ifndef SM5_AUDIO_SFX_HAL_H
#define SM5_AUDIO_SFX_HAL_H

#include "sm5_core.h"

typedef enum aud_se_spatial_mode_e {
    AUD_SE_SPATIAL_LEGACY   = 0,
    AUD_SE_SPATIAL_STEREO3D = 1,
    AUD_SE_SPATIAL_HRTF     = 2
} aud_se_spatial_mode_t;

/* Custom SE ID resolver callback for extended banks/weapons (Phase 3).
 * Return 1 and write *out_se_id if handled; return 0 to continue fallback chain. */
typedef int (*aud_se_resolve_cb_t)(uint8_t port, uint8_t sub, uint8_t prog,
                                   int32_t bank_id, int32_t *out_se_id);

void aud_sfx_register_params(void);
int  aud_sfx_is_enabled(void);
int  aud_sfx_install(void);
void aud_sfx_shutdown(int process_terminating);

/* Register a custom (port, sub, prog, bank_id) -> global se_id resolver */
int  aud_sfx_register_se_resolver(aud_se_resolve_cb_t cb);

#endif /* SM5_AUDIO_SFX_HAL_H */
