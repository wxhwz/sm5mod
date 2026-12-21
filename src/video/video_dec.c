/* ============================================================================
 * video_dec.c - Asynchronous Software Video & Movie Audio Decoder Queue
 *
 * Delegates all FFmpeg decoding to sm5codecs.dll (zero FFmpeg headers or
 * static lib links in sm5mod.dll). Pure CPU software decode keeps G-SYNC/VRR
 * alive in fullscreen and borderless FLIPEX.
 * ============================================================================ */
#include "video_dec.h"
#include "audio/audio_out.h"
#include "sm5_log.h"
#include "sm5_param.h"

#include <stdlib.h>
#include <string.h>

#define VID_DEC_MAX_Q     12
#define VID_AUD_DEC_CHUNK 1024u

static int   g_cfg_decode_threads  = 0;
static float g_cfg_fallback_aspect = 1.777778f;
static int   g_cfg_frame_queue_sz  = 6;

static const sm5_param_t k_vid_dec_params[] = {
    { "Video", "DecodeThreads",  "SM5MEDIA_THREADS",  "Decode Threads",
      "0 = auto min(4, max(2, cores/2)), range 1..8",
      SM5_PARAM_INT,   SM5_APPLY_LIVE, SM5_PF_NONE, &g_cfg_decode_threads, 0, 0.0, 0.0, 8.0, 1.0,
      NULL, NULL, 0, "Video.Enable", NULL, NULL },
    { "Video", "FallbackAspect", "SM5MEDIA_ASPECT_F", "Fallback DAR",
      "Fallback display aspect ratio when stream lacks SAR/DAR metadata (16:9 = 1.777778)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg_fallback_aspect, 0, 1.777778, 0.5, 4.5, 0.01,
      NULL, NULL, 0, "Video.Enable", NULL, NULL },
    { "Video", "FrameQueueSize", "SM5MEDIA_QSIZE",    "Decoded Frame Queue",
      "Bounded decoded frame ring size (4..12, default 6)",
      SM5_PARAM_INT,   SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_cfg_frame_queue_sz, 0, 6.0, 4.0, 12.0, 1.0,
      NULL, NULL, 0, "Video.Enable", NULL, NULL },
};

void vid_dec_register_params(void)
{
    sm5_param_register_list(k_vid_dec_params, SM5_ARRAY_LEN(k_vid_dec_params));
}

float vid_dec_get_fallback_aspect(void)
{
    return g_cfg_fallback_aspect;
}

typedef struct vid_dec_state_s {
    CRITICAL_SECTION q_cs;
    int              cs_ready;
    char             utf8_path[MAX_PATH * 3];

    sm5_vdec_t      *vdec;
    double           video_fps;
    double           video_dar;
    double           duration_sec;
    int              video_w;
    int              video_h;

    sm5_vframe_t     q_frames[VID_DEC_MAX_Q];
    int              q_head;
    int              q_count;
    int              q_cap;
    HANDLE           q_ev;

    HANDLE           vthread;
    volatile LONG    vrun;
    volatile LONG    video_eof;

    HANDLE           athread;
    volatile LONG    arun;
    volatile LONG    audio_ready;
    volatile LONG    has_audio;

    volatile LONG    seek_want;
    volatile LONG    seek_busy;
    double           seek_target_sec;

    volatile LONG    frames_decoded;
    volatile LONG    frames_dropped;
} vid_dec_state_t;

static vid_dec_state_t g_dec;

static void queue_clear_locked(void)
{
    const sm5_codecs_api_t *api = sm5_codecs_get();
    for (int i = 0; i < g_dec.q_count; i++) {
        int idx = (g_dec.q_head + i) % g_dec.q_cap;
        if (g_dec.q_frames[idx].handle && api)
            api->vframe_free(&g_dec.q_frames[idx]);
    }
    g_dec.q_head  = 0;
    g_dec.q_count = 0;
}

static int queue_push_locked(const sm5_vframe_t *f)
{
    if (g_dec.q_count >= g_dec.q_cap) return 0;
    int tail = (g_dec.q_head + g_dec.q_count) % g_dec.q_cap;
    g_dec.q_frames[tail] = *f;
    g_dec.q_count++;
    return 1;
}

static int queue_pop_head_locked(sm5_vframe_t *out)
{
    if (g_dec.q_count <= 0) return 0;
    *out = g_dec.q_frames[g_dec.q_head];
    memset(&g_dec.q_frames[g_dec.q_head], 0, sizeof(g_dec.q_frames[0]));
    g_dec.q_head = (g_dec.q_head + 1) % g_dec.q_cap;
    g_dec.q_count--;
    return 1;
}

static void video_execute_seek_in_thread(const sm5_codecs_api_t *api)
{
    double target;
    EnterCriticalSection(&g_dec.q_cs);
    target = g_dec.seek_target_sec;
    queue_clear_locked();
    LeaveCriticalSection(&g_dec.q_cs);

    if (target < 0.0) target = 0.0;
    if (!api->vdec_seek(g_dec.vdec, target))
        SM5_LOGW("video", "vdec_seek(%.3fs) failed", target);
    InterlockedExchange(&g_dec.video_eof, 0);

    int walked = 0;
    while (InterlockedCompareExchange(&g_dec.vrun, 0, 0) && walked < 1800) {
        sm5_vframe_t frm;
        memset(&frm, 0, sizeof(frm));
        int step = api->vdec_read_frame(g_dec.vdec, &frm);
        if (step < 0) { InterlockedExchange(&g_dec.video_eof, 1); break; }
        if (step == 1) {
            InterlockedIncrement(&g_dec.frames_decoded);
            EnterCriticalSection(&g_dec.q_cs);
            double cur_tgt = g_dec.seek_target_sec;
            LeaveCriticalSection(&g_dec.q_cs);

            walked++;
            if (frm.pts_sec >= cur_tgt - 0.040) {
                int pushed = 0;
                EnterCriticalSection(&g_dec.q_cs);
                pushed = queue_push_locked(&frm);
                LeaveCriticalSection(&g_dec.q_cs);
                if (!pushed) api->vframe_free(&frm);
                break;
            }
            api->vframe_free(&frm);
        }
    }

    InterlockedExchange(&g_dec.seek_want, 0);
    InterlockedExchange(&g_dec.seek_busy, 0);
    SM5_LOGI("video", "Seek completed to %.3fs (walked %d frames)", target, walked);
}

static DWORD WINAPI video_decode_thread(LPVOID arg)
{
    const sm5_codecs_api_t *api = sm5_codecs_get();
    (void)arg;
    if (!api) return 0;

    while (InterlockedCompareExchange(&g_dec.vrun, 0, 0)) {
        if (InterlockedCompareExchange(&g_dec.seek_want, 0, 0)) {
            video_execute_seek_in_thread(api);
            continue;
        }
        if (InterlockedCompareExchange(&g_dec.video_eof, 0, 0)) {
            WaitForSingleObject(g_dec.q_ev, 10u);
            continue;
        }

        int full = 0;
        EnterCriticalSection(&g_dec.q_cs);
        full = (g_dec.q_count >= g_dec.q_cap);
        LeaveCriticalSection(&g_dec.q_cs);
        if (full) {
            WaitForSingleObject(g_dec.q_ev, 5u);
            continue;
        }

        sm5_vframe_t frm;
        memset(&frm, 0, sizeof(frm));
        int step = api->vdec_read_frame(g_dec.vdec, &frm);
        if (step == 1) {
            InterlockedIncrement(&g_dec.frames_decoded);
            int pushed = 0;
            EnterCriticalSection(&g_dec.q_cs);
            pushed = queue_push_locked(&frm);
            LeaveCriticalSection(&g_dec.q_cs);
            if (!pushed) api->vframe_free(&frm);
        } else if (step < 0) {
            InterlockedExchange(&g_dec.video_eof, 1);
        }
    }
    return 0;
}

static DWORD WINAPI audio_decode_thread(LPVOID arg)
{
    const sm5_codecs_api_t *api = sm5_codecs_get();
    sm5_adec_t *adec = NULL;
    sm5_adec_info_t info;
    float *pcm_buf = NULL;
    int out_sr = aud_out_get_mix_sample_rate();
    int stream_started = 0;
    size_t pushed_frames = 0;
    size_t ready_thresh = (size_t)(out_sr / 10);
    (void)arg;

    if (!api) goto done;

    memset(&info, 0, sizeof(info));
    adec = api->adec_open(g_dec.utf8_path, out_sr, &info);
    if (!adec) {
        SM5_LOGI("video", "No decodable audio stream in movie, silent fallback");
        goto done;
    }

    if (!aud_out_begin_movie_stream(out_sr, info.out_channels))
        goto done;
    stream_started = 1;
    InterlockedExchange(&g_dec.has_audio, 1);

    /* Re-query actual mix rate if audio backend selected fallback rate */
    int actual_sr = aud_out_get_mix_sample_rate();
    if (actual_sr != out_sr) {
        api->adec_close(adec);
        out_sr = actual_sr;
        ready_thresh = (size_t)(out_sr / 10);
        adec = api->adec_open(g_dec.utf8_path, out_sr, &info);
        if (!adec) goto done;
    }

    pcm_buf = (float *)malloc(VID_AUD_DEC_CHUNK * (size_t)info.out_channels * sizeof(float));
    if (!pcm_buf) goto done;

    SM5_LOGI("video", "Movie audio: %s in=%dch/%dHz -> float32 %dch/%dHz",
             info.codec_name, info.in_channels, info.in_sample_rate, info.out_channels, out_sr);

    while (InterlockedCompareExchange(&g_dec.arun, 0, 0)) {
        int got = api->adec_read_f32(adec, pcm_buf, VID_AUD_DEC_CHUNK);
        if (got <= 0) break;
        if (!aud_out_push_movie_pcm(pcm_buf, (size_t)got, &g_dec.arun)) goto done;
        pushed_frames += (size_t)got;
        if (pushed_frames >= ready_thresh && !InterlockedCompareExchange(&g_dec.audio_ready, 0, 0))
            InterlockedExchange(&g_dec.audio_ready, 1);
    }

    SM5_LOGD("video", "Movie audio EOF (%.2fs total)", (double)pushed_frames / (double)out_sr);

done:
    if (stream_started) aud_out_mark_movie_eof();
    InterlockedExchange(&g_dec.audio_ready, 1);
    if (pcm_buf) free(pcm_buf);
    if (adec && api) api->adec_close(adec);
    return 0;
}

int vid_dec_open(const char *utf8_path, double *out_fps, double *out_dar,
                 int *out_w, int *out_h, double *out_duration_sec)
{
    vid_dec_close();
    const sm5_codecs_api_t *api = sm5_codecs_get();
    if (!api || !utf8_path || !utf8_path[0]) return 0;

    if (!g_dec.cs_ready) {
        InitializeCriticalSection(&g_dec.q_cs);
        g_dec.cs_ready = 1;
    }

    lstrcpynA(g_dec.utf8_path, utf8_path, (int)sizeof(g_dec.utf8_path));
    g_dec.q_cap = g_cfg_frame_queue_sz;
    if (g_dec.q_cap < 4) g_dec.q_cap = 4;
    if (g_dec.q_cap > VID_DEC_MAX_Q) g_dec.q_cap = VID_DEC_MAX_Q;
    g_dec.q_head  = 0;
    g_dec.q_count = 0;
    InterlockedExchange(&g_dec.video_eof, 0);
    InterlockedExchange(&g_dec.audio_ready, 0);
    InterlockedExchange(&g_dec.has_audio, 0);
    InterlockedExchange(&g_dec.seek_want, 0);
    InterlockedExchange(&g_dec.seek_busy, 0);
    InterlockedExchange(&g_dec.frames_decoded, 0);
    InterlockedExchange(&g_dec.frames_dropped, 0);
    g_dec.seek_target_sec = 0.0;

    sm5_vdec_info_t info;
    memset(&info, 0, sizeof(info));
    g_dec.vdec = api->vdec_open(g_dec.utf8_path, g_cfg_decode_threads,
                                (double)g_cfg_fallback_aspect, &info);
    if (!g_dec.vdec) {
        SM5_LOGW("video", "vdec_open failed (%s)", g_dec.utf8_path);
        goto fail;
    }

    g_dec.video_w      = info.width;
    g_dec.video_h      = info.height;
    g_dec.video_fps    = info.fps;
    g_dec.video_dar    = info.dar;
    g_dec.duration_sec = info.duration_sec;

    g_dec.q_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_dec.q_ev) goto fail;

    InterlockedExchange(&g_dec.vrun, 1);
    g_dec.vthread = CreateThread(NULL, 0, video_decode_thread, NULL, 0, NULL);
    if (!g_dec.vthread) goto fail;

    InterlockedExchange(&g_dec.arun, 1);
    g_dec.athread = CreateThread(NULL, 0, audio_decode_thread, NULL, 0, NULL);
    if (!g_dec.athread) InterlockedExchange(&g_dec.audio_ready, 1);

    if (out_fps)          *out_fps          = g_dec.video_fps;
    if (out_dar)          *out_dar          = g_dec.video_dar;
    if (out_w)            *out_w            = g_dec.video_w;
    if (out_h)            *out_h            = g_dec.video_h;
    if (out_duration_sec) *out_duration_sec = g_dec.duration_sec;

    SM5_LOGI("video", "Opened %s (%s %dx%d fps=%.4f dar=%.4f dur=%.2fs thr=%d q=%d)",
             g_dec.utf8_path, info.codec_name, g_dec.video_w, g_dec.video_h,
             g_dec.video_fps, g_dec.video_dar, g_dec.duration_sec, info.thread_count, g_dec.q_cap);
    return 1;

fail:
    vid_dec_close();
    return 0;
}

void vid_dec_close(void)
{
    const sm5_codecs_api_t *api = sm5_codecs_get();
    InterlockedExchange(&g_dec.arun, 0);
    aud_out_stop_movie_stream();
    if (g_dec.athread) {
        WaitForSingleObject(g_dec.athread, 4000u);
        CloseHandle(g_dec.athread);
        g_dec.athread = NULL;
    }

    InterlockedExchange(&g_dec.vrun, 0);
    if (g_dec.q_ev) SetEvent(g_dec.q_ev);
    if (g_dec.vthread) {
        WaitForSingleObject(g_dec.vthread, 4000u);
        CloseHandle(g_dec.vthread);
        g_dec.vthread = NULL;
    }
    if (g_dec.q_ev) { CloseHandle(g_dec.q_ev); g_dec.q_ev = NULL; }

    if (g_dec.cs_ready) {
        EnterCriticalSection(&g_dec.q_cs);
        queue_clear_locked();
        LeaveCriticalSection(&g_dec.q_cs);
    }

    if (g_dec.vdec && api) {
        api->vdec_close(g_dec.vdec);
        g_dec.vdec = NULL;
    }

    InterlockedExchange(&g_dec.video_eof, 1);
    InterlockedExchange(&g_dec.audio_ready, 0);
    InterlockedExchange(&g_dec.has_audio, 0);
    InterlockedExchange(&g_dec.seek_want, 0);
    InterlockedExchange(&g_dec.seek_busy, 0);
}

int vid_dec_pop_ready(double target_sec, sm5_vframe_t *out_frame, int *out_dropped)
{
    const sm5_codecs_api_t *api = sm5_codecs_get();
    if (!out_frame || !g_dec.cs_ready || !api) return 0;
    if (out_dropped) *out_dropped = 0;
    if (InterlockedCompareExchange(&g_dec.seek_busy, 0, 0)) return 0;

    sm5_vframe_t take;
    int have = 0, dropped = 0;
    double frame_period = (g_dec.video_fps > 1.0) ? (1.0 / g_dec.video_fps) : (1001.0 / 60000.0);
    double lead_tol = 0.5 * frame_period;
    double drop_tol = 3.0 * frame_period;
    if (drop_tol < 0.050) drop_tol = 0.050;

    EnterCriticalSection(&g_dec.q_cs);
    while (g_dec.q_count >= 2 && g_dec.q_frames[g_dec.q_head].pts_sec < target_sec - drop_tol) {
        sm5_vframe_t old;
        if (queue_pop_head_locked(&old)) api->vframe_free(&old);
        dropped++;
    }
    if (g_dec.q_count >= 1 && g_dec.q_frames[g_dec.q_head].pts_sec <= target_sec + lead_tol)
        have = queue_pop_head_locked(&take);
    LeaveCriticalSection(&g_dec.q_cs);

    if (dropped > 0) {
        InterlockedExchangeAdd(&g_dec.frames_dropped, (LONG)dropped);
        if (out_dropped) *out_dropped = dropped;
    }
    if (!have) return 0;

    if (g_dec.q_ev) SetEvent(g_dec.q_ev);
    *out_frame = take;
    return 1;
}

void vid_dec_release_frame(sm5_vframe_t *frame)
{
    const sm5_codecs_api_t *api = sm5_codecs_get();
    if (api && frame && frame->handle) api->vframe_free(frame);
}

void vid_dec_request_seek(double target_sec)
{
    if (!g_dec.cs_ready) return;
    if (target_sec < 0.0) target_sec = 0.0;
    EnterCriticalSection(&g_dec.q_cs);
    g_dec.seek_target_sec = target_sec;
    LeaveCriticalSection(&g_dec.q_cs);
    InterlockedExchange(&g_dec.seek_busy, 1);
    InterlockedExchange(&g_dec.seek_want, 1);
    if (g_dec.q_ev) SetEvent(g_dec.q_ev);
}

void vid_dec_update_seek_target(double target_sec)
{
    if (!g_dec.cs_ready) return;
    EnterCriticalSection(&g_dec.q_cs);
    if (target_sec > g_dec.seek_target_sec) g_dec.seek_target_sec = target_sec;
    LeaveCriticalSection(&g_dec.q_cs);
}

int vid_dec_is_seek_busy(void)  { return (int)InterlockedCompareExchange(&g_dec.seek_busy, 0, 0); }
void vid_dec_clear_seek_busy(void) { InterlockedExchange(&g_dec.seek_busy, 0); }
int vid_dec_is_audio_ready(void){ return (int)InterlockedCompareExchange(&g_dec.audio_ready, 0, 0); }
int vid_dec_has_audio(void)     { return (int)InterlockedCompareExchange(&g_dec.has_audio, 0, 0); }
int vid_dec_is_eof(void)        { return (int)InterlockedCompareExchange(&g_dec.video_eof, 0, 0); }
LONG vid_dec_get_decoded_count(void) { return InterlockedCompareExchange(&g_dec.frames_decoded, 0, 0); }
LONG vid_dec_get_dropped_count(void) { return InterlockedCompareExchange(&g_dec.frames_dropped, 0, 0); }

int vid_dec_queue_count(void)
{
    if (!g_dec.cs_ready) return 0;
    EnterCriticalSection(&g_dec.q_cs);
    int n = g_dec.q_count;
    LeaveCriticalSection(&g_dec.q_cs);
    return n;
}
