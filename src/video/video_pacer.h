/* ============================================================================
 * video_pacer.h - High-Resolution Clock & Audio-PLL Exact-FPS Movie Pacer
 * ============================================================================ */
#ifndef SM5_VIDEO_PACER_H
#define SM5_VIDEO_PACER_H

#include "sm5_core.h"

void    vid_pacer_register_params(void);
void    vid_clock_init(void);
void    vid_clock_shutdown(void);
int64_t vid_clock_now_qpc(void);
double  vid_clock_qpc_to_sec(int64_t ticks);

int     vid_pacer_install(void);
void    vid_pacer_begin_movie(double video_fps, int use_audio_pll);
void    vid_pacer_end_movie(void);
void    vid_pacer_sync_audio_clock(double audio_sec, double video_pts_sec);
int     vid_pacer_is_active(void);

#endif /* SM5_VIDEO_PACER_H */
