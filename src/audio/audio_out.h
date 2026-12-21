/* ============================================================================
 * audio_out.h - Unified Multi-Bus WASAPI Float32 Mixer & Soft-Knee Limiter
 *
 * Strictly lazy-loads ole32.dll, avrt.dll, and dsound.dll outside DllMain so
 * sm5mod.dll static IAT stays minimal (KERNEL32 / msvcrt / USER32 / GDI32).
 * ============================================================================ */
#ifndef SM5_AUDIO_OUT_H
#define SM5_AUDIO_OUT_H

#include "sm5_core.h"

typedef enum aud_backend_e {
    AUD_BACKEND_WASAPI = 0,
    AUD_BACKEND_DSOUND = 1
} aud_backend_t;

/* Real-time additive stereo float32 mix callback invoked on the audio render
 * thread (no disk IO, no malloc, minimal lock hold). */
typedef void (*aud_bus_mix_cb_t)(float *mix_lr, size_t n_frames,
                                 int mix_sample_rate, void *user_ctx);

void   aud_out_register_params(void);
int    aud_out_init(void);
void   aud_out_shutdown(int process_terminating);
int    aud_out_get_mix_sample_rate(void);

/* Bus 1 (BGM), Bus 2 (Voice), Bus 3 (SE HAL) registration & activation */
void   aud_out_register_bgm_source(aud_bus_mix_cb_t cb, void *user_ctx);
int    aud_out_set_bgm_active(int active);
void   aud_out_register_voice_source(aud_bus_mix_cb_t cb, void *user_ctx);
int    aud_out_set_voice_active(int active);
void   aud_out_register_se_source(aud_bus_mix_cb_t cb, void *user_ctx);
int    aud_out_set_se_active(int active);

/* Bus 0 (Movie Stream) */
int    aud_out_begin_movie_stream(int sample_rate, int src_channels);
int    aud_out_push_movie_pcm(const float *pcm_interleaved, size_t frames,
                              volatile LONG *cancel_flag);
void   aud_out_mark_movie_eof(void);
int    aud_out_start_movie_playback(void);
void   aud_out_stop_movie_stream(void);
void   aud_out_set_movie_paused(int paused);
double aud_out_get_movie_clock_sec(void);
int    aud_out_is_movie_active(void);
int    aud_out_is_movie_finished(void);

/* Telemetry counters */
LONG   aud_out_get_limiter_peaks(void);
void   aud_out_reset_limiter_peaks(void);
LONG   aud_out_get_reinit_count(void);

#endif /* SM5_AUDIO_OUT_H */
