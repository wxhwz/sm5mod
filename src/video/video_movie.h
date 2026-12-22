/* ============================================================================
 * video_movie.h - Engine CSimpleMovie Pipeline Takeover (H.265/MP4 + Fallback)
 * ============================================================================ */
#ifndef SM5_VIDEO_MOVIE_H
#define SM5_VIDEO_MOVIE_H

#include "sm5_core.h"

void vid_movie_register_params(void);
int  vid_movie_is_enabled(void);
int  vid_movie_has_override_file(uint32_t movie_id);
int  vid_movie_install(void);
void vid_movie_shutdown(int process_terminating);

#endif /* SM5_VIDEO_MOVIE_H */
