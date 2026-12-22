/* ============================================================================
 * video_dec.h - Asynchronous Software Video & Movie Audio Decoder Queue
 * ============================================================================ */
#ifndef SM5_VIDEO_DEC_H
#define SM5_VIDEO_DEC_H

#include "sm5_core.h"
#include "sm5_codecs.h"

void vid_dec_register_params(void);
float vid_dec_get_fallback_aspect(void);

int  vid_dec_open(const char *utf8_path, double *out_fps, double *out_dar,
                  int *out_w, int *out_h, double *out_duration_sec);
void vid_dec_close(void);
int  vid_dec_pop_ready(double target_sec, sm5_vframe_t *out_frame, int *out_dropped);
void vid_dec_release_frame(sm5_vframe_t *frame);
void vid_dec_request_seek(double target_sec);
void vid_dec_update_seek_target(double target_sec);
int  vid_dec_is_seek_busy(void);
void vid_dec_clear_seek_busy(void);
int  vid_dec_is_audio_ready(void);
int  vid_dec_has_audio(void);
int  vid_dec_is_eof(void);
int  vid_dec_queue_count(void);
LONG vid_dec_get_decoded_count(void);
LONG vid_dec_get_dropped_count(void);

#endif /* SM5_VIDEO_DEC_H */
