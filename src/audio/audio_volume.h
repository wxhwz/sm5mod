/* ============================================================================
 * audio_volume.h - Unified Volume Bus Mapping & Loudness Calibration
 *
 * Bridges in-game KsgTableSet sliders (SE/BGM/Voice 0..15), master slider cap
 * (0.78 vanilla / 1.00 combat_mix), BGM default gain (0.563 / 0.398), and
 * CBattleSoundManager dynamic ducking multipliers.
 * ============================================================================ */
#ifndef SM5_AUDIO_VOLUME_H
#define SM5_AUDIO_VOLUME_H

#include "sm5_core.h"

/* Register [Audio] volume/calibration parameters */
void aud_volume_register_params(void);

/* Phase 3 audio_combat_mix direct override hook (<= 0.0 = read live from engine VA) */
void aud_volume_set_combat_mix_overrides(double master_cap_override, float bgm_base_override);

/* Live engine volume probes (safe across multi-EXE profiles) */
uint32_t aud_vol_read_se_slider(void);
uint32_t aud_vol_read_bgm_slider(void);
uint32_t aud_vol_read_voice_slider(void);
double   aud_vol_read_master_cap(void);
float    aud_vol_read_bgm_base_gain(void);
float    aud_vol_read_bgm_bus_multipliers(void);
int      aud_vol_is_voice_playing(void);

/* Computed linear/dB gains */
float    aud_vol_compute_movie_linear_gain(void);
float    aud_vol_compute_voice_master_gain(float trim_db);
int      aud_vol_compute_dshow_millibel(void);
void     aud_vol_get_51_downmix_weights(float *out_fl_fr, float *out_fc,
                                        float *out_lfe, float *out_sur);
float    aud_vol_get_center_boost_db(void);
int      aud_vol_get_link_voice_volume(void);

/* Voice subsystem hook so aud_vol_is_voice_playing() reflects expanded slots */
void     aud_vol_set_voice_playing_probe(int (*probe_fn)(void));

#endif /* SM5_AUDIO_VOLUME_H */
