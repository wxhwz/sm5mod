/* ============================================================================
 * codecs_api.h - Pure-C ABI Boundary Between sm5mod.dll and sm5codecs.dll
 *
 * Isolates ~8 MB static FFmpeg (libavformat/libavcodec/libswscale/libswresample/
 * libavutil) + winpthread inside sm5codecs.dll, loaded lazily outside DllMain
 * only when Video or Audio takeover is enabled.
 *
 * All heap memory allocated by sm5codecs.dll (frames, decoded PCM buffers,
 * decoder handles) is freed exclusively through this API table to avoid
 * cross-DLL CRT heap mismatches.
 * ============================================================================ */
#ifndef SM5_CODECS_API_H
#define SM5_CODECS_API_H

#include <stdint.h>
#include <stddef.h>

#define SM5_CODECS_ABI_VERSION 1u

typedef void (__cdecl *sm5_codecs_log_fn)(int level, const char *msg);

/* Opaque decoder handles */
typedef struct sm5_vdec_s   sm5_vdec_t;
typedef struct sm5_sws_s    sm5_sws_t;
typedef struct sm5_adec_s   sm5_adec_t;
typedef struct sm5_bgmdec_s sm5_bgmdec_t;

/* Decoded video frame view (handle owned by caller until vframe_free) */
typedef struct sm5_vframe_s {
    void          *handle;
    int            width;
    int            height;
    int            is_yuv420p;     /* 1 if planar 8-bit YUV420P / YUVJ420P */
    int            is_bt709;       /* 1 = BT.709, 0 = BT.601 */
    int            is_full_range;  /* 1 = Full/JPEG, 0 = Limited/MPEG */
    double         pts_sec;
    const uint8_t *data[4];
    int            linesize[4];
} sm5_vframe_t;

typedef struct sm5_vdec_info_s {
    int    width;
    int    height;
    double fps;
    double dar;
    double duration_sec;
    int    thread_count;
    char   codec_name[32];
} sm5_vdec_info_t;

typedef struct sm5_adec_info_s {
    int  in_channels;
    int  in_sample_rate;
    int  out_channels;   /* 1, 2, or 6 */
    int  out_sample_rate;
    char codec_name[32];
} sm5_adec_info_t;

typedef struct sm5_bgmdec_info_s {
    int     src_sample_rate;
    int     out_sample_rate;
    int64_t total_src_samples;
    int64_t tag_loop_start;
    int64_t tag_loop_end;
    int     has_tag_loop;
    char    codec_name[32];
} sm5_bgmdec_info_t;

typedef struct sm5_pcm_clip_s {
    float  *pcm;         /* interleaved float32 (free via api->free_pcm) */
    size_t  n_frames;
    int     channels;    /* 1 or 2 */
    int     sample_rate;
} sm5_pcm_clip_t;

typedef struct sm5_codecs_api_s {
    uint32_t abi_version;

    /* Logging */
    void (__cdecl *set_log_callback)(sm5_codecs_log_fn cb);

    /* ---- Video stream decoder (pure CPU software) ---- */
    sm5_vdec_t *(__cdecl *vdec_open)(const char *utf8_path, int decode_threads,
                                     double fallback_aspect, sm5_vdec_info_t *out_info);
    void        (__cdecl *vdec_close)(sm5_vdec_t *dec);
    /* Returns: 1 = frame decoded into out_frame, 0 = call again, -1 = EOF/fatal */
    int         (__cdecl *vdec_read_frame)(sm5_vdec_t *dec, sm5_vframe_t *out_frame);
    int         (__cdecl *vdec_seek)(sm5_vdec_t *dec, double target_sec);
    void        (__cdecl *vframe_free)(sm5_vframe_t *frame);
    int         (__cdecl *sws_to_bgra)(sm5_sws_t **io_sws, const sm5_vframe_t *frame,
                                       uint8_t *dst_bgra, int dst_pitch);
    void        (__cdecl *sws_free)(sm5_sws_t **io_sws);

    /* ---- Movie audio stream decoder (interleaved float32) ---- */
    sm5_adec_t *(__cdecl *adec_open)(const char *utf8_path, int out_sample_rate,
                                     sm5_adec_info_t *out_info);
    /* Returns: >0 frames written, 0 = EOF (including resampler tail), <0 = error */
    int         (__cdecl *adec_read_f32)(sm5_adec_t *dec, float *out_buf, size_t max_frames);
    void        (__cdecl *adec_close)(sm5_adec_t *dec);

    /* ---- BGM streaming decoder (KOVS XOR-256 or loose file, stereo float32; all paths UTF-8) ---- */
    sm5_bgmdec_t *(__cdecl *bgmdec_open_kovs)(const char *utf8_g1l_path, uint64_t base_off,
                                              uint32_t ogg_size, int out_sample_rate,
                                              float pitch_oct, sm5_bgmdec_info_t *out_info);
    sm5_bgmdec_t *(__cdecl *bgmdec_open_file)(const char *utf8_file_path, int out_sample_rate,
                                              float pitch_oct, sm5_bgmdec_info_t *out_info);
    int           (__cdecl *bgmdec_seek_sample)(sm5_bgmdec_t *dec, int64_t target_sample);
    /* Returns: >0 stereo frames written, 0 = EOF (non-looping), <0 = error.
     * Sets *out_did_loop = 1 whenever a seamless loop wrap occurs during this call. */
    int           (__cdecl *bgmdec_read_stereo_f32)(sm5_bgmdec_t *dec, float *out_stereo,
                                                    size_t max_frames, int loop_enabled,
                                                    int64_t loop_start, int64_t loop_end,
                                                    int *out_did_loop);
    void          (__cdecl *bgmdec_close)(sm5_bgmdec_t *dec);

    /* ---- Full-clip audio decoder (Voice KOVS/override & SE override; path is UTF-8) ---- */
    int  (__cdecl *decode_clip_file)(const char *utf8_path, size_t max_frames,
                                     sm5_pcm_clip_t *out_clip);
    int  (__cdecl *decode_clip_kovs_mem)(const uint8_t *raw, uint32_t raw_size,
                                         size_t max_frames, sm5_pcm_clip_t *out_clip);
    void (__cdecl *free_pcm)(float *pcm);
} sm5_codecs_api_t;

typedef const sm5_codecs_api_t *(__cdecl *sm5_codecs_get_api_fn)(uint32_t expected_abi);

#endif /* SM5_CODECS_API_H */
