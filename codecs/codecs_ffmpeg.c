/* ============================================================================
 * codecs_ffmpeg.c - Standalone FFmpeg Software Codec DLL (sm5codecs.dll)
 *
 * Pure CPU software video decoding (zero DXVA2 -> G-SYNC/VRR safe),
 * streaming movie audio & BGM KOVS/override decoding with sample-exact
 * gapless looping, and full-clip Voice/SE decoding.
 * ============================================================================ */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include "codecs_api.h"

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/log.h>
#include <libavutil/samplefmt.h>

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * 1. Logging Bridge
 * ============================================================================ */
static sm5_codecs_log_fn g_log_cb = NULL;
static volatile LONG     g_log_inited = 0;

static void ffmpeg_log_cb(void *avcl, int level, const char *fmt, va_list vl)
{
    char line[512];
    int n;
    sm5_codecs_log_fn cb = g_log_cb;
    (void)avcl;
    if (!cb || level > AV_LOG_WARNING) return;

    n = _vsnprintf(line, sizeof(line) - 1u, fmt, vl);
    if (n <= 0) return;
    line[sizeof(line) - 1u] = '\0';
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
        line[--n] = '\0';
    if (n <= 0) return;

    /* Harmless Ogg Vorbis end-of-stream padding warning on KOEI KOVS clips */
    if (level == AV_LOG_WARNING && strstr(line, "discarded samples") != NULL)
        return;

    cb((level <= AV_LOG_ERROR) ? 0 : 1, line);
}

static void __cdecl api_set_log_callback(sm5_codecs_log_fn cb)
{
    g_log_cb = cb;
    if (InterlockedCompareExchange(&g_log_inited, 1, 0) == 0) {
        av_log_set_level(AV_LOG_WARNING);
        av_log_set_callback(ffmpeg_log_cb);
    }
}

static int utf8_to_wide(const char *utf8, wchar_t *out, int out_cap)
{
    if (!utf8 || !utf8[0] || !out || out_cap <= 0) return 0;
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, out, out_cap);
    if (n <= 0) {
        /* Fallback to CP_ACP in case a legacy caller passed a non-UTF-8 ANSI path */
        n = MultiByteToWideChar(CP_ACP, 0, utf8, -1, out, out_cap);
    }
    return (n > 0);
}

/* ============================================================================
 * 2. Video Stream Decoder + SwScale BGRA Fallback
 * ============================================================================ */
struct sm5_vdec_s {
    AVFormatContext *fmt;
    AVCodecContext  *ctx;
    AVPacket        *pkt;
    AVFrame         *frm;
    int              stream_idx;
    int              pkt_pending;
    int              pkt_eof;
    int              flushed;
    int              err_streak;
    double           time_base_sec;
};

struct sm5_sws_s {
    struct SwsContext *ctx;
    int                src_w;
    int                src_h;
    int                src_fmt;
};

static int pick_decode_threads(int req)
{
    if (req > 0) {
        if (req < 1) req = 1;
        if (req > 8) req = 8;
        return req;
    }
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int t = (int)si.dwNumberOfProcessors / 2;
    if (t < 2) t = 2;
    if (t > 4) t = 4;
    return t;
}

static void fill_vframe_view(AVFrame *f, double time_base_sec, sm5_vframe_t *out)
{
    int64_t ts = f->best_effort_timestamp;
    if (ts == AV_NOPTS_VALUE) ts = f->pts;

    out->handle       = f;
    out->width        = f->width;
    out->height       = f->height;
    out->is_yuv420p   = (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P) ? 1 : 0;
    if (f->colorspace == AVCOL_SPC_BT709) {
        out->is_bt709 = 1;
    } else if (f->colorspace == AVCOL_SPC_SMPTE170M || f->colorspace == AVCOL_SPC_BT470BG) {
        out->is_bt709 = 0;
    } else {
        out->is_bt709 = (f->width >= 1280 || f->height >= 720) ? 1 : 0;
    }
    out->is_full_range = (f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P) ? 1 : 0;
    out->pts_sec      = (ts != AV_NOPTS_VALUE) ? ((double)ts * time_base_sec) : 0.0;
    for (int i = 0; i < 4; i++) {
        out->data[i]     = f->data[i];
        out->linesize[i] = f->linesize[i];
    }
}

static void __cdecl api_vdec_close(sm5_vdec_t *d)
{
    if (!d) return;
    if (d->frm) av_frame_free(&d->frm);
    if (d->pkt) av_packet_free(&d->pkt);
    if (d->ctx) avcodec_free_context(&d->ctx);
    if (d->fmt) avformat_close_input(&d->fmt);
    free(d);
}

static sm5_vdec_t *__cdecl api_vdec_open(const char *utf8_path, int decode_threads,
                                         double fallback_aspect, sm5_vdec_info_t *out_info)
{
    if (!utf8_path || !utf8_path[0]) return NULL;
    sm5_vdec_t *d = (sm5_vdec_t *)calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->stream_idx = -1;

    if (avformat_open_input(&d->fmt, utf8_path, NULL, NULL) < 0) goto fail;
    if (avformat_find_stream_info(d->fmt, NULL) < 0) goto fail;

    const AVCodec *vdec = NULL;
    d->stream_idx = av_find_best_stream(d->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &vdec, 0);
    if (d->stream_idx < 0 || !vdec) goto fail;

    AVStream *st = d->fmt->streams[d->stream_idx];
    d->ctx = avcodec_alloc_context3(vdec);
    if (!d->ctx) goto fail;
    if (avcodec_parameters_to_context(d->ctx, st->codecpar) < 0) goto fail;

    d->ctx->thread_count = pick_decode_threads(decode_threads);
    d->ctx->thread_type  = FF_THREAD_FRAME;
    if (avcodec_open2(d->ctx, vdec, NULL) < 0) goto fail;

    d->pkt = av_packet_alloc();
    d->frm = av_frame_alloc();
    if (!d->pkt || !d->frm) goto fail;

    d->time_base_sec = av_q2d(st->time_base);

    if (out_info) {
        double fps = 0.0;
        if (st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0)
            fps = av_q2d(st->avg_frame_rate);
        if ((fps < 1.0 || fps > 240.0) && st->r_frame_rate.num > 0 && st->r_frame_rate.den > 0)
            fps = av_q2d(st->r_frame_rate);
        if (fps < 1.0 || fps > 240.0)
            fps = 60000.0 / 1001.0;

        AVRational sar = st->sample_aspect_ratio;
        if (sar.num <= 0 || sar.den <= 0) sar = d->ctx->sample_aspect_ratio;
        double dar = fallback_aspect;
        int w = d->ctx->width;
        int h = d->ctx->height;
        if (w > 0 && h > 0) {
            if (sar.num > 0 && sar.den > 0) {
                dar = ((double)w * (double)sar.num) / ((double)h * (double)sar.den);
            } else if (w == 640 && h == 336) {
                dar = 16.0 / 9.0; /* PS2 anamorphic 16:9 safeguard */
            } else {
                dar = (double)w / (double)h;
            }
        }
        if (dar < 0.5 || dar > 4.5) dar = fallback_aspect;

        double dur = 0.0;
        if (d->fmt->duration != AV_NOPTS_VALUE && d->fmt->duration > 0)
            dur = (double)d->fmt->duration / (double)AV_TIME_BASE;
        if (st->duration != AV_NOPTS_VALUE && st->duration > 0) {
            double sd = (double)st->duration * d->time_base_sec;
            if (sd > dur) dur = sd;
        }

        memset(out_info, 0, sizeof(*out_info));
        out_info->width        = w;
        out_info->height       = h;
        out_info->fps          = fps;
        out_info->dar          = dar;
        out_info->duration_sec = dur;
        out_info->thread_count = d->ctx->thread_count;
        if (vdec->name)
            lstrcpynA(out_info->codec_name, vdec->name, (int)sizeof(out_info->codec_name));
    }
    return d;

fail:
    api_vdec_close(d);
    return NULL;
}

static int __cdecl api_vdec_read_frame(sm5_vdec_t *d, sm5_vframe_t *out_frame)
{
    if (!d || !out_frame) return -1;

    int ret = avcodec_receive_frame(d->ctx, d->frm);
    if (ret == 0) {
        d->err_streak = 0;
        AVFrame *clone = av_frame_clone(d->frm);
        av_frame_unref(d->frm);
        if (!clone) return 0;
        fill_vframe_view(clone, d->time_base_sec, out_frame);
        return 1;
    }
    if (ret == AVERROR_EOF) return -1;
    if (ret != AVERROR(EAGAIN)) {
        if (++d->err_streak >= 16) return -1;
        /* Fall through to feed the next packet rather than spinning on a stuck error. */
    }

    if (!d->pkt_pending) {
        if (d->pkt_eof) {
            if (!d->flushed) {
                avcodec_send_packet(d->ctx, NULL);
                d->flushed = 1;
                return 0;
            }
            return -1;
        }
        for (;;) {
            ret = av_read_frame(d->fmt, d->pkt);
            if (ret < 0) {
                d->pkt_eof = 1;
                if (!d->flushed) {
                    avcodec_send_packet(d->ctx, NULL);
                    d->flushed = 1;
                }
                return 0;
            }
            if (d->pkt->stream_index == d->stream_idx) {
                d->pkt_pending = 1;
                break;
            }
            av_packet_unref(d->pkt);
        }
    }

    ret = avcodec_send_packet(d->ctx, d->pkt);
    if (ret == AVERROR(EAGAIN)) return 0;
    av_packet_unref(d->pkt);
    d->pkt_pending = 0;
    return 0;
}

static int __cdecl api_vdec_seek(sm5_vdec_t *d, double target_sec)
{
    if (!d) return 0;
    if (target_sec < 0.0) target_sec = 0.0;
    int64_t ts = (d->time_base_sec > 0.0) ? (int64_t)(target_sec / d->time_base_sec) : 0;
    int ok = (av_seek_frame(d->fmt, d->stream_idx, ts, AVSEEK_FLAG_BACKWARD) >= 0);
    avcodec_flush_buffers(d->ctx);
    d->err_streak = 0;
    if (d->pkt_pending) {
        av_packet_unref(d->pkt);
        d->pkt_pending = 0;
    }
    d->pkt_eof = 0;
    d->flushed = 0;
    return ok;
}

static void __cdecl api_vframe_free(sm5_vframe_t *frame)
{
    if (!frame || !frame->handle) return;
    AVFrame *f = (AVFrame *)frame->handle;
    av_frame_free(&f);
    frame->handle = NULL;
}

static int __cdecl api_sws_to_bgra(sm5_sws_t **io_sws, const sm5_vframe_t *frame,
                                   uint8_t *dst_bgra, int dst_pitch)
{
    if (!io_sws || !frame || !frame->handle || !dst_bgra) return 0;
    const AVFrame *avf = (const AVFrame *)frame->handle;
    int w = frame->width;
    int h = frame->height;
    if (w <= 0 || h <= 0) return 0;

    sm5_sws_t *s = *io_sws;
    if (!s) {
        s = (sm5_sws_t *)calloc(1, sizeof(*s));
        if (!s) return 0;
        *io_sws = s;
    }
    if (!s->ctx || s->src_w != w || s->src_h != h || s->src_fmt != avf->format) {
        s->ctx = sws_getCachedContext(s->ctx, w, h, (enum AVPixelFormat)avf->format,
                                      w, h, AV_PIX_FMT_BGRA, SWS_BILINEAR, NULL, NULL, NULL);
        if (!s->ctx) return 0;
        s->src_w   = w;
        s->src_h   = h;
        s->src_fmt = avf->format;
    }

    uint8_t *dst_planes[4]  = { dst_bgra, NULL, NULL, NULL };
    int      dst_strides[4] = { dst_pitch, 0, 0, 0 };
    sws_scale(s->ctx, (const uint8_t * const *)avf->data, avf->linesize,
              0, h, dst_planes, dst_strides);
    return 1;
}

static void __cdecl api_sws_free(sm5_sws_t **io_sws)
{
    if (!io_sws || !*io_sws) return;
    sm5_sws_t *s = *io_sws;
    if (s->ctx) sws_freeContext(s->ctx);
    free(s);
    *io_sws = NULL;
}

/* ============================================================================
 * 3. Movie Streaming Audio Decoder
 * ============================================================================ */
struct sm5_adec_s {
    AVFormatContext   *fmt;
    AVCodecContext    *ctx;
    AVPacket          *pkt;
    AVFrame           *frm;
    struct SwrContext *swr;
    AVChannelLayout    out_layout;
    int                stream_idx;
    int                in_ch;
    int                out_ch;
    int                out_sr;
    int                pkt_eof;
    int                dec_eof;
    int                swr_flushed;
    float             *stash;
    size_t             stash_cap;
    size_t             stash_r;
    size_t             stash_count;
};

static void __cdecl api_adec_close(sm5_adec_t *a)
{
    if (!a) return;
    if (a->stash) free(a->stash);
    if (a->swr)   swr_free(&a->swr);
    av_channel_layout_uninit(&a->out_layout);
    if (a->frm)   av_frame_free(&a->frm);
    if (a->pkt)   av_packet_free(&a->pkt);
    if (a->ctx)   avcodec_free_context(&a->ctx);
    if (a->fmt)   avformat_close_input(&a->fmt);
    free(a);
}

static sm5_adec_t *__cdecl api_adec_open(const char *utf8_path, int out_sample_rate,
                                         sm5_adec_info_t *out_info)
{
    if (!utf8_path || !utf8_path[0]) return NULL;
    if (out_sample_rate < 8000 || out_sample_rate > 192000) out_sample_rate = 48000;

    sm5_adec_t *a = (sm5_adec_t *)calloc(1, sizeof(*a));
    if (!a) return NULL;
    a->stream_idx = -1;
    a->out_sr     = out_sample_rate;

    if (avformat_open_input(&a->fmt, utf8_path, NULL, NULL) < 0) goto fail;
    if (avformat_find_stream_info(a->fmt, NULL) < 0) goto fail;

    const AVCodec *adec = NULL;
    a->stream_idx = av_find_best_stream(a->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &adec, 0);
    if (a->stream_idx < 0 || !adec) goto fail;

    a->ctx = avcodec_alloc_context3(adec);
    if (!a->ctx) goto fail;
    if (avcodec_parameters_to_context(a->ctx, a->fmt->streams[a->stream_idx]->codecpar) < 0) goto fail;
    if (avcodec_open2(a->ctx, adec, NULL) < 0) goto fail;

    a->pkt = av_packet_alloc();
    a->frm = av_frame_alloc();
    if (!a->pkt || !a->frm) goto fail;

    a->in_ch = a->ctx->ch_layout.nb_channels;
    if (a->in_ch >= 5)      a->out_ch = 6;
    else if (a->in_ch == 1) a->out_ch = 1;
    else                    a->out_ch = 2;

    av_channel_layout_default(&a->out_layout, a->out_ch);

    if (out_info) {
        memset(out_info, 0, sizeof(*out_info));
        out_info->in_channels     = a->in_ch;
        out_info->in_sample_rate  = a->ctx->sample_rate;
        out_info->out_channels    = a->out_ch;
        out_info->out_sample_rate = a->out_sr;
        if (adec->name)
            lstrcpynA(out_info->codec_name, adec->name, (int)sizeof(out_info->codec_name));
    }
    return a;

fail:
    api_adec_close(a);
    return NULL;
}

static int adec_ensure_stash(sm5_adec_t *a, size_t need_frames)
{
    if (need_frames <= a->stash_cap) return 1;
    size_t ncap = (a->stash_cap == 0) ? 4096u : (a->stash_cap * 2u);
    while (ncap < need_frames) ncap *= 2u;
    float *nb = (float *)realloc(a->stash, ncap * (size_t)a->out_ch * sizeof(float));
    if (!nb) return 0;
    a->stash     = nb;
    a->stash_cap = ncap;
    return 1;
}

static int __cdecl api_adec_read_f32(sm5_adec_t *a, float *out_buf, size_t max_frames)
{
    if (!a || !out_buf || max_frames == 0) return -1;

    /* Serve leftover stashed frames first */
    if (a->stash_count > 0) {
        size_t take = (a->stash_count < max_frames) ? a->stash_count : max_frames;
        memcpy(out_buf, a->stash + a->stash_r * (size_t)a->out_ch,
               take * (size_t)a->out_ch * sizeof(float));
        a->stash_r     += take;
        a->stash_count -= take;
        if (a->stash_count == 0) a->stash_r = 0;
        return (int)take;
    }

    for (;;) {
        if (!a->dec_eof) {
            int rr = avcodec_receive_frame(a->ctx, a->frm);
            if (rr == 0) {
                if (!a->swr) {
                    AVChannelLayout in_layout = {0};
                    if (a->frm->ch_layout.nb_channels > 0)
                        av_channel_layout_copy(&in_layout, &a->frm->ch_layout);
                    else
                        av_channel_layout_default(&in_layout, a->in_ch > 0 ? a->in_ch : 2);
                    int sret = swr_alloc_set_opts2(&a->swr, &a->out_layout, AV_SAMPLE_FMT_FLT, a->out_sr,
                                                   &in_layout, (enum AVSampleFormat)a->frm->format,
                                                   a->frm->sample_rate, 0, NULL);
                    av_channel_layout_uninit(&in_layout);
                    if (sret < 0 || !a->swr || swr_init(a->swr) < 0) {
                        av_frame_unref(a->frm);
                        return -1;
                    }
                }

                int out_nb = swr_get_out_samples(a->swr, a->frm->nb_samples) + 64;
                if (!adec_ensure_stash(a, (size_t)out_nb)) {
                    av_frame_unref(a->frm);
                    return -1;
                }
                uint8_t *outp[1] = { (uint8_t *)a->stash };
                int got = swr_convert(a->swr, outp, out_nb,
                                      (const uint8_t **)a->frm->extended_data, a->frm->nb_samples);
                av_frame_unref(a->frm);
                if (got > 0) {
                    a->stash_r     = 0;
                    a->stash_count = (size_t)got;
                    size_t take = (a->stash_count < max_frames) ? a->stash_count : max_frames;
                    memcpy(out_buf, a->stash, take * (size_t)a->out_ch * sizeof(float));
                    a->stash_r     = take;
                    a->stash_count -= take;
                    if (a->stash_count == 0) a->stash_r = 0;
                    return (int)take;
                }
                continue;
            }
            if (rr == AVERROR_EOF) {
                a->dec_eof = 1;
                continue;
            }
            if (rr != AVERROR(EAGAIN)) {
                a->dec_eof = 1;
                continue;
            }

            /* Feed next packet */
            if (!a->pkt_eof) {
                int r = av_read_frame(a->fmt, a->pkt);
                if (r < 0) {
                    a->pkt_eof = 1;
                    avcodec_send_packet(a->ctx, NULL);
                } else {
                    if (a->pkt->stream_index == a->stream_idx)
                        avcodec_send_packet(a->ctx, a->pkt);
                    av_packet_unref(a->pkt);
                }
                continue;
            }
            a->dec_eof = 1;
        }

        /* Flush resampler tail on EOF */
        if (a->swr && !a->swr_flushed) {
            if (!adec_ensure_stash(a, 1024u)) return 0;
            uint8_t *outp[1] = { (uint8_t *)a->stash };
            int got = swr_convert(a->swr, outp, 1024, NULL, 0);
            if (got > 0) {
                a->stash_r     = 0;
                a->stash_count = (size_t)got;
                size_t take = (a->stash_count < max_frames) ? a->stash_count : max_frames;
                memcpy(out_buf, a->stash, take * (size_t)a->out_ch * sizeof(float));
                a->stash_r     = take;
                a->stash_count -= take;
                if (a->stash_count == 0) a->stash_r = 0;
                return (int)take;
            }
            a->swr_flushed = 1;
        }
        return 0; /* Clean EOF */
    }
}

/* ============================================================================
 * 4. BGM Streaming Decoder (KOVS XOR-256 + Loose Override + Gapless Loop)
 * ============================================================================ */
#define SM5C_BGM_AVIO_BUF_SZ 32768

typedef struct bgm_kovs_io_s {
    HANDLE   hf;
    uint64_t base_off;
    int64_t  size;
    int64_t  pos;
} bgm_kovs_io_t;

struct sm5_bgmdec_s {
    bgm_kovs_io_t      kio;
    AVIOContext       *avio;
    AVFormatContext   *fmt;
    AVCodecContext    *ctx;
    struct SwrContext *swr;
    AVPacket          *pkt;
    AVFrame           *frm;
    int                audio_idx;
    int                src_sr;
    int                eff_in_sr;
    int                out_sr;
    int                bps;
    int                planar;
    int                in_ch;
    int64_t            total_src_samples;
    int64_t            cur_src_sample;
    int64_t            skip_until_sample;
    int                need_pts_sync;
    int                pkt_eof;
    int                finished;
    float             *stash;
    size_t             stash_cap;
    size_t             stash_r;
    size_t             stash_count;
};

static int kovs_avio_read(void *opaque, uint8_t *buf, int buf_size)
{
    bgm_kovs_io_t *k = (bgm_kovs_io_t *)opaque;
    if (!k || k->hf == INVALID_HANDLE_VALUE || buf_size <= 0) return AVERROR_EOF;
    if (k->pos >= k->size) return AVERROR_EOF;

    int64_t rem = k->size - k->pos;
    DWORD want = (rem < (int64_t)buf_size) ? (DWORD)rem : (DWORD)buf_size;
    DWORD got = 0;
    if (!ReadFile(k->hf, buf, want, &got, NULL) || got == 0)
        return AVERROR_EOF;

    if (k->pos < 256) {
        int64_t xor_end = k->pos + (int64_t)got;
        if (xor_end > 256) xor_end = 256;
        for (int64_t p = k->pos; p < xor_end; p++)
            buf[p - k->pos] ^= (uint8_t)(p & 0xFF);
    }
    k->pos += (int64_t)got;
    return (int)got;
}

static int64_t kovs_avio_seek(void *opaque, int64_t offset, int whence)
{
    bgm_kovs_io_t *k = (bgm_kovs_io_t *)opaque;
    if (!k || k->hf == INVALID_HANDLE_VALUE) return AVERROR(EINVAL);
    if (whence & AVSEEK_SIZE) return k->size;

    int base = whence & ~AVSEEK_FORCE;
    int64_t np = k->pos;
    if (base == SEEK_SET)      np = offset;
    else if (base == SEEK_CUR) np = k->pos + offset;
    else if (base == SEEK_END) np = k->size + offset;
    else return AVERROR(EINVAL);

    if (np < 0) np = 0;
    if (np > k->size) np = k->size;

    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)(k->base_off + (uint64_t)np);
    if (!SetFilePointerEx(k->hf, li, NULL, FILE_BEGIN))
        return AVERROR(EIO);
    k->pos = np;
    return np;
}

static int parse_tag_int64(const AVDictionary *dict, const char *key, int64_t *out_val)
{
    if (!dict || !key || !out_val) return 0;
    const AVDictionaryEntry *e = av_dict_get(dict, key, NULL, 0);
    if (!e || !e->value || !e->value[0]) return 0;
    char *endp = NULL;
    long long v = _strtoi64(e->value, &endp, 10);
    if (endp == e->value || v < 0) return 0;
    *out_val = (int64_t)v;
    return 1;
}

static void parse_wav_smpl_loop(const char *utf8_path, int64_t *io_start, int64_t *io_end, int *io_has)
{
    wchar_t wpath[MAX_PATH * 2];
    if (!utf8_to_wide(utf8_path, wpath, (int)(sizeof(wpath) / sizeof(wpath[0])))) return;
    FILE *fp = _wfopen(wpath, L"rb");
    if (!fp) return;
    uint8_t riff[12];
    if (fread(riff, 1, 12, fp) != 12 || memcmp(riff, "RIFF", 4) != 0 || memcmp(riff + 8, "WAVE", 4) != 0) {
        fclose(fp);
        return;
    }
    for (int iter = 0; iter < 64; iter++) {
        uint8_t ch[8];
        if (fread(ch, 1, 8, fp) != 8) break;
        uint32_t csz = 0;
        memcpy(&csz, ch + 4, 4);
        if (memcmp(ch, "smpl", 4) == 0 && csz >= 60u) {
            uint8_t smpl[60];
            if (fread(smpl, 1, 60, fp) == 60) {
                uint32_t nloops = 0, ls = 0, le = 0;
                memcpy(&nloops, smpl + 28, 4);
                if (nloops >= 1u) {
                    memcpy(&ls, smpl + 36 + 8, 4);
                    memcpy(&le, smpl + 36 + 12, 4);
                    *io_start = (int64_t)ls;
                    if (le > ls) *io_end = (int64_t)le + 1;
                    *io_has = 1;
                }
            }
            break;
        }
        long skip = (long)((csz + 1u) & ~1u);
        if (skip < 0 || fseek(fp, skip, SEEK_CUR) != 0) break;
    }
    fclose(fp);
}

static void parse_loose_loop_points(const char *path, AVFormatContext *fmt, AVStream *st,
                                    int64_t *out_start, int64_t *out_end, int *out_has)
{
    int64_t ls = 0, ll = 0, le = 0;
    int has_start = 0, has_len = 0, has_end = 0;
    const AVDictionary *dicts[2] = { st ? st->metadata : NULL, fmt ? fmt->metadata : NULL };

    *out_start = 0;
    *out_end   = 0;
    *out_has   = 0;

    for (int d = 0; d < 2; d++) {
        if (!dicts[d]) continue;
        if (!has_start) has_start = parse_tag_int64(dicts[d], "LOOPSTART", &ls) ||
                                    parse_tag_int64(dicts[d], "LOOP_START", &ls);
        if (!has_len)   has_len   = parse_tag_int64(dicts[d], "LOOPLENGTH", &ll) ||
                                    parse_tag_int64(dicts[d], "LOOP_LENGTH", &ll);
        if (!has_end)   has_end   = parse_tag_int64(dicts[d], "LOOPEND", &le) ||
                                    parse_tag_int64(dicts[d], "LOOP_END", &le);
    }

    if (has_start) {
        *out_start = ls;
        if (has_len && ll > 0) *out_end = ls + ll;
        else if (has_end && le > ls) *out_end = le;
        *out_has = 1;
        return;
    }

    if (path) {
        const char *dot = strrchr(path, '.');
        if (dot && _stricmp(dot, ".wav") == 0)
            parse_wav_smpl_loop(path, out_start, out_end, out_has);
    }
}

static void __cdecl api_bgmdec_close(sm5_bgmdec_t *b)
{
    if (!b) return;
    if (b->stash) free(b->stash);
    if (b->frm)   av_frame_free(&b->frm);
    if (b->pkt)   av_packet_free(&b->pkt);
    if (b->swr)   swr_free(&b->swr);
    if (b->ctx)   avcodec_free_context(&b->ctx);
    if (b->fmt)   avformat_close_input(&b->fmt);
    if (b->avio) {
        av_freep(&b->avio->buffer);
        avio_context_free(&b->avio);
    }
    if (b->kio.hf != INVALID_HANDLE_VALUE) CloseHandle(b->kio.hf);
    free(b);
}

static sm5_bgmdec_t *bgmdec_finish_open(sm5_bgmdec_t *b, const char *loose_path,
                                        int out_sr, float pitch_oct,
                                        sm5_bgmdec_info_t *out_info)
{
    if (avformat_find_stream_info(b->fmt, NULL) < 0) goto fail;

    b->audio_idx = -1;
    for (unsigned i = 0; i < b->fmt->nb_streams; i++) {
        if (b->fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            b->audio_idx = (int)i;
            break;
        }
    }
    if (b->audio_idx < 0) goto fail;

    AVStream *st = b->fmt->streams[b->audio_idx];
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) goto fail;

    b->ctx = avcodec_alloc_context3(codec);
    if (!b->ctx || avcodec_parameters_to_context(b->ctx, st->codecpar) < 0) goto fail;
    if (avcodec_open2(b->ctx, codec, NULL) < 0) goto fail;

    b->src_sr = (b->ctx->sample_rate > 0) ? b->ctx->sample_rate : 48000;
    b->out_sr = (out_sr > 8000 && out_sr <= 192000) ? out_sr : 48000;

    if (st->duration > 0 && st->time_base.den > 0)
        b->total_src_samples = av_rescale_q(st->duration, st->time_base, (AVRational){ 1, b->src_sr });
    else if (b->fmt->duration > 0)
        b->total_src_samples = av_rescale(b->fmt->duration, b->src_sr, AV_TIME_BASE);

    b->eff_in_sr = b->src_sr;
    if (fabsf(pitch_oct) > 1e-4f) {
        double ratio = pow(2.0, (double)pitch_oct);
        int esr = (int)llround((double)b->src_sr * ratio);
        if (esr < 4000)   esr = 4000;
        if (esr > 384000) esr = 384000;
        b->eff_in_sr = esr;
    }

    AVChannelLayout out_layout = AV_CHANNEL_LAYOUT_STEREO;
    AVChannelLayout in_layout  = {0};
    if (b->ctx->ch_layout.nb_channels > 0)
        av_channel_layout_copy(&in_layout, &b->ctx->ch_layout);
    else
        av_channel_layout_default(&in_layout, 2);

    if (swr_alloc_set_opts2(&b->swr, &out_layout, AV_SAMPLE_FMT_FLT, b->out_sr,
                            &in_layout, b->ctx->sample_fmt, b->eff_in_sr, 0, NULL) < 0 ||
        !b->swr || swr_init(b->swr) < 0) {
        av_channel_layout_uninit(&in_layout);
        goto fail;
    }
    av_channel_layout_uninit(&in_layout);

    b->pkt = av_packet_alloc();
    b->frm = av_frame_alloc();
    if (!b->pkt || !b->frm) goto fail;

    b->bps    = av_get_bytes_per_sample(b->ctx->sample_fmt);
    b->planar = av_sample_fmt_is_planar(b->ctx->sample_fmt);
    b->in_ch  = (b->ctx->ch_layout.nb_channels > 0) ? b->ctx->ch_layout.nb_channels : 2;
    if (b->bps <= 0) b->bps = 4;

    if (out_info) {
        memset(out_info, 0, sizeof(*out_info));
        out_info->src_sample_rate   = b->src_sr;
        out_info->out_sample_rate   = b->out_sr;
        out_info->total_src_samples = b->total_src_samples;
        if (loose_path) {
            parse_loose_loop_points(loose_path, b->fmt, st,
                                    &out_info->tag_loop_start,
                                    &out_info->tag_loop_end,
                                    &out_info->has_tag_loop);
        }
        if (codec->name)
            lstrcpynA(out_info->codec_name, codec->name, (int)sizeof(out_info->codec_name));
    }
    return b;

fail:
    api_bgmdec_close(b);
    return NULL;
}

static sm5_bgmdec_t *__cdecl api_bgmdec_open_kovs(const char *utf8_g1l_path, uint64_t base_off,
                                                  uint32_t ogg_size, int out_sample_rate,
                                                  float pitch_oct, sm5_bgmdec_info_t *out_info)
{
    if (!utf8_g1l_path || !utf8_g1l_path[0] || ogg_size < 64u) return NULL;
    wchar_t wpath[MAX_PATH * 2];
    if (!utf8_to_wide(utf8_g1l_path, wpath, (int)(sizeof(wpath) / sizeof(wpath[0])))) return NULL;
    sm5_bgmdec_t *b = (sm5_bgmdec_t *)calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->kio.hf = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (b->kio.hf == INVALID_HANDLE_VALUE) {
        free(b);
        return NULL;
    }
    b->kio.base_off = base_off;
    b->kio.size     = (int64_t)ogg_size;
    b->kio.pos      = 0;

    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)base_off;
    if (!SetFilePointerEx(b->kio.hf, li, NULL, FILE_BEGIN)) {
        api_bgmdec_close(b);
        return NULL;
    }

    uint8_t *io_buf = (uint8_t *)av_malloc(SM5C_BGM_AVIO_BUF_SZ);
    if (!io_buf) {
        api_bgmdec_close(b);
        return NULL;
    }
    b->avio = avio_alloc_context(io_buf, SM5C_BGM_AVIO_BUF_SZ, 0, &b->kio,
                                 kovs_avio_read, NULL, kovs_avio_seek);
    if (!b->avio) {
        av_free(io_buf);
        api_bgmdec_close(b);
        return NULL;
    }

    b->fmt = avformat_alloc_context();
    if (!b->fmt) {
        api_bgmdec_close(b);
        return NULL;
    }
    b->fmt->pb = b->avio;
    b->fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    const AVInputFormat *ogg_ifmt = av_find_input_format("ogg");
    if (avformat_open_input(&b->fmt, "kovs.ogg", ogg_ifmt, NULL) < 0) {
        api_bgmdec_close(b);
        return NULL;
    }

    return bgmdec_finish_open(b, NULL, out_sample_rate, pitch_oct, out_info);
}

static sm5_bgmdec_t *__cdecl api_bgmdec_open_file(const char *file_path, int out_sample_rate,
                                                  float pitch_oct, sm5_bgmdec_info_t *out_info)
{
    if (!file_path || !file_path[0]) return NULL;
    sm5_bgmdec_t *b = (sm5_bgmdec_t *)calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->kio.hf = INVALID_HANDLE_VALUE;

    if (avformat_open_input(&b->fmt, file_path, NULL, NULL) < 0) {
        api_bgmdec_close(b);
        return NULL;
    }
    return bgmdec_finish_open(b, file_path, out_sample_rate, pitch_oct, out_info);
}

static int bgmdec_seek_internal(sm5_bgmdec_t *b, int64_t target_sample)
{
    AVStream *st = b->fmt->streams[b->audio_idx];
    int64_t ts = 0;
    if (target_sample > 0 && st && st->time_base.num > 0 && b->src_sr > 0)
        ts = av_rescale_q(target_sample, (AVRational){ 1, b->src_sr }, st->time_base);
    int r = av_seek_frame(b->fmt, b->audio_idx, ts, AVSEEK_FLAG_BACKWARD);
    if (r < 0)
        r = av_seek_frame(b->fmt, b->audio_idx, 0, AVSEEK_FLAG_BACKWARD);
    avcodec_flush_buffers(b->ctx);
    b->pkt_eof           = 0;
    b->finished          = 0;
    b->skip_until_sample = (target_sample > 0) ? target_sample : 0;
    b->need_pts_sync     = 1;
    b->cur_src_sample    = b->skip_until_sample;
    b->stash_r           = 0;
    b->stash_count       = 0;
    return (r >= 0);
}

static int __cdecl api_bgmdec_seek_sample(sm5_bgmdec_t *b, int64_t target_sample)
{
    if (!b) return 0;
    return bgmdec_seek_internal(b, target_sample);
}

static int bgmdec_ensure_stash(sm5_bgmdec_t *b, size_t need_frames)
{
    if (need_frames <= b->stash_cap) return 1;
    size_t ncap = (b->stash_cap == 0) ? 4096u : (b->stash_cap * 2u);
    while (ncap < need_frames) ncap *= 2u;
    float *np = (float *)realloc(b->stash, ncap * 2u * sizeof(float));
    if (!np) return 0;
    b->stash     = np;
    b->stash_cap = ncap;
    return 1;
}

static int __cdecl api_bgmdec_read_stereo_f32(sm5_bgmdec_t *b, float *out_stereo,
                                              size_t max_frames, int loop_enabled,
                                              int64_t loop_start, int64_t loop_end,
                                              int *out_did_loop)
{
    if (!b || !out_stereo || max_frames == 0) return -1;
    if (out_did_loop) *out_did_loop = 0;

    if (b->stash_count > 0) {
        size_t take = (b->stash_count < max_frames) ? b->stash_count : max_frames;
        memcpy(out_stereo, b->stash + b->stash_r * 2u, take * 2u * sizeof(float));
        b->stash_r     += take;
        b->stash_count -= take;
        if (b->stash_count == 0) b->stash_r = 0;
        return (int)take;
    }
    if (b->finished) return 0;

    AVStream *st = b->fmt->streams[b->audio_idx];
    int err_streak = 0;

    for (;;) {
        int rc = avcodec_receive_frame(b->ctx, b->frm);
        if (rc == 0) {
            err_streak = 0;
            if (b->need_pts_sync || b->skip_until_sample > 0) {
                int64_t raw_pts = (b->frm->pts != AV_NOPTS_VALUE)
                                      ? b->frm->pts
                                      : b->frm->best_effort_timestamp;
                if (raw_pts != AV_NOPTS_VALUE && st->time_base.den > 0) {
                    int64_t fp = av_rescale_q(raw_pts, st->time_base, (AVRational){ 1, b->src_sr });
                    if (fp < 0) fp = 0;
                    b->cur_src_sample = fp;
                    b->need_pts_sync  = 0;
                } else if (b->need_pts_sync && b->skip_until_sample > 0) {
                    av_frame_unref(b->frm);
                    continue;
                } else if (b->need_pts_sync) {
                    b->cur_src_sample = 0;
                    b->need_pts_sync  = 0;
                }
            }

            int nb   = b->frm->nb_samples;
            int drop = 0;
            if (b->skip_until_sample > b->cur_src_sample) {
                int64_t diff = b->skip_until_sample - b->cur_src_sample;
                if (diff >= nb) {
                    b->cur_src_sample += nb;
                    av_frame_unref(b->frm);
                    continue;
                }
                drop = (int)diff;
                b->cur_src_sample += drop;
                nb -= drop;
                b->skip_until_sample = 0;
            } else if (b->skip_until_sample > 0) {
                b->skip_until_sample = 0;
            }

            int loop_trigger = 0;
            if (loop_enabled && loop_end > loop_start &&
                b->cur_src_sample + nb >= loop_end) {
                int64_t keep = loop_end - b->cur_src_sample;
                if (keep < 0) keep = 0;
                nb = (int)keep;
                loop_trigger = 1;
            }

            int conv = 0;
            if (nb > 0) {
                const uint8_t *in_ptrs[8];
                if (b->planar) {
                    int nplanes = (b->in_ch < 8) ? b->in_ch : 8;
                    for (int c = 0; c < nplanes; c++)
                        in_ptrs[c] = b->frm->extended_data[c] + (size_t)drop * (size_t)b->bps;
                } else {
                    in_ptrs[0] = b->frm->extended_data[0] + (size_t)drop * (size_t)b->in_ch * (size_t)b->bps;
                }

                int max_out = (int)av_rescale_rnd(swr_get_delay(b->swr, b->eff_in_sr) + nb,
                                                  b->out_sr, b->eff_in_sr, AV_ROUND_UP) + 64;
                if (!bgmdec_ensure_stash(b, (size_t)max_out)) {
                    av_frame_unref(b->frm);
                    return -1;
                }
                uint8_t *out_planes[1] = { (uint8_t *)b->stash };
                conv = swr_convert(b->swr, out_planes, max_out, in_ptrs, nb);
                b->cur_src_sample += nb;
            }
            av_frame_unref(b->frm);

            if (loop_trigger) {
                if (bgmdec_seek_internal(b, loop_start)) {
                    if (out_did_loop) *out_did_loop = 1;
                } else {
                    b->finished = 1;
                }
            }

            if (conv > 0) {
                b->stash_r     = 0;
                b->stash_count = (size_t)conv;
                size_t take = (b->stash_count < max_frames) ? b->stash_count : max_frames;
                memcpy(out_stereo, b->stash, take * 2u * sizeof(float));
                b->stash_r     = take;
                b->stash_count -= take;
                if (b->stash_count == 0) b->stash_r = 0;
                return (int)take;
            }
            continue;
        }

        if (rc == AVERROR_EOF || (rc != AVERROR(EAGAIN) && b->pkt_eof)) {
            if (loop_enabled) {
                if (bgmdec_seek_internal(b, loop_start)) {
                    if (out_did_loop) *out_did_loop = 1;
                    continue;
                }
            }
            /* Non-looping EOF: flush Swr tail */
            b->finished = 1;
            if (bgmdec_ensure_stash(b, 1024u)) {
                uint8_t *out_planes[1] = { (uint8_t *)b->stash };
                int tail = swr_convert(b->swr, out_planes, 1024, NULL, 0);
                if (tail > 0) {
                    b->stash_r     = 0;
                    b->stash_count = (size_t)tail;
                    size_t take = (b->stash_count < max_frames) ? b->stash_count : max_frames;
                    memcpy(out_stereo, b->stash, take * 2u * sizeof(float));
                    b->stash_r     = take;
                    b->stash_count -= take;
                    if (b->stash_count == 0) b->stash_r = 0;
                    return (int)take;
                }
            }
            return 0;
        }

        if (rc != AVERROR(EAGAIN)) {
            if (++err_streak >= 16)
                return -1;
            /* Fall through to feed next packet rather than spinning on a stuck error. */
        }

        /* Feed next packet */
        if (!b->pkt_eof) {
            int rd = av_read_frame(b->fmt, b->pkt);
            if (rd < 0) {
                b->pkt_eof = 1;
                avcodec_send_packet(b->ctx, NULL);
            } else {
                if (b->pkt->stream_index == b->audio_idx)
                    avcodec_send_packet(b->ctx, b->pkt);
                av_packet_unref(b->pkt);
            }
        } else {
            avcodec_send_packet(b->ctx, NULL);
        }
    }
}

/* ============================================================================
 * 5. Full-Clip Float32 PCM Decoder (Shared by Voice & SE Overrides)
 * ============================================================================ */
#define SM5C_MEM_AVIO_BUF_SZ 16384

typedef struct mem_kovs_io_s {
    const uint8_t *data;
    int64_t        size;
    int64_t        pos;
    int            xor256;
} mem_kovs_io_t;

static int mem_io_read(void *opaque, uint8_t *buf, int buf_size)
{
    mem_kovs_io_t *io = (mem_kovs_io_t *)opaque;
    if (!io || !io->data || io->pos >= io->size) return AVERROR_EOF;
    int64_t rem = io->size - io->pos;
    int to_copy = (rem < (int64_t)buf_size) ? (int)rem : buf_size;
    if (to_copy <= 0) return AVERROR_EOF;

    memcpy(buf, io->data + io->pos, (size_t)to_copy);
    if (io->xor256 && io->pos < 256) {
        int64_t end = io->pos + (int64_t)to_copy;
        if (end > 256) end = 256;
        for (int64_t p = io->pos; p < end; p++)
            buf[p - io->pos] ^= (uint8_t)(p & 0xFF);
    }
    io->pos += (int64_t)to_copy;
    return to_copy;
}

static int64_t mem_io_seek(void *opaque, int64_t offset, int whence)
{
    mem_kovs_io_t *io = (mem_kovs_io_t *)opaque;
    if (!io) return AVERROR(EINVAL);
    if (whence & AVSEEK_SIZE) return io->size;
    int base = whence & ~AVSEEK_FORCE;
    int64_t np = 0;
    if (base == SEEK_SET)      np = offset;
    else if (base == SEEK_CUR) np = io->pos + offset;
    else if (base == SEEK_END) np = io->size + offset;
    else return AVERROR(EINVAL);
    if (np < 0) np = 0;
    if (np > io->size) np = io->size;
    io->pos = np;
    return np;
}

static int decode_avformat_full_clip(AVFormatContext *fmt, size_t max_frames,
                                     sm5_pcm_clip_t *out_clip)
{
    AVCodecContext    *cctx = NULL;
    struct SwrContext *swr  = NULL;
    AVPacket          *pkt  = NULL;
    AVFrame           *frm  = NULL;
    float             *pcm  = NULL;
    size_t             pcm_cap = 0, pcm_frames = 0;
    int                ok = 0;

    if (!fmt || !out_clip) return 0;
    memset(out_clip, 0, sizeof(*out_clip));

    if (avformat_find_stream_info(fmt, NULL) < 0) goto cleanup;

    int aidx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (aidx < 0) goto cleanup;

    AVStream *st = fmt->streams[aidx];
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) goto cleanup;

    cctx = avcodec_alloc_context3(codec);
    if (!cctx) goto cleanup;
    if (avcodec_parameters_to_context(cctx, st->codecpar) < 0) goto cleanup;
    cctx->thread_count = 1;
    if (avcodec_open2(cctx, codec, NULL) < 0) goto cleanup;

    int src_sr = (cctx->sample_rate > 8000 && cctx->sample_rate <= 192000) ? cctx->sample_rate : 48000;
    int out_ch = (cctx->ch_layout.nb_channels >= 2) ? 2 : 1;
    if (max_frames == 0) max_frames = (size_t)src_sr * 60u;

    AVChannelLayout out_layout = {0};
    AVChannelLayout in_layout  = {0};
    av_channel_layout_default(&out_layout, out_ch);
    if (cctx->ch_layout.nb_channels > 0)
        av_channel_layout_copy(&in_layout, &cctx->ch_layout);
    else
        av_channel_layout_default(&in_layout, out_ch);
    if (swr_alloc_set_opts2(&swr, &out_layout, AV_SAMPLE_FMT_FLT, src_sr,
                            &in_layout, cctx->sample_fmt, src_sr, 0, NULL) < 0 ||
        !swr || swr_init(swr) < 0) {
        av_channel_layout_uninit(&in_layout);
        av_channel_layout_uninit(&out_layout);
        goto cleanup;
    }
    av_channel_layout_uninit(&in_layout);
    av_channel_layout_uninit(&out_layout);

    pkt = av_packet_alloc();
    frm = av_frame_alloc();
    if (!pkt || !frm) goto cleanup;

    pcm_cap = (size_t)src_sr * 3u;
    if (st->duration > 0 && st->time_base.den > 0) {
        double dur_s = (double)st->duration * av_q2d(st->time_base);
        if (dur_s > 0.1 && dur_s < 60.0)
            pcm_cap = (size_t)(dur_s * (double)src_sr) + 4096u;
    }
    if (pcm_cap > max_frames) pcm_cap = max_frames;
    if (pcm_cap < 4096u) pcm_cap = 4096u;
    pcm = (float *)malloc(pcm_cap * (size_t)out_ch * sizeof(float));
    if (!pcm) goto cleanup;

    int eof = 0;
    while (!eof && pcm_frames < max_frames) {
        int r = av_read_frame(fmt, pkt);
        if (r < 0) {
            eof = 1;
            avcodec_send_packet(cctx, NULL);
        } else {
            if (pkt->stream_index == aidx)
                avcodec_send_packet(cctx, pkt);
            av_packet_unref(pkt);
        }

        while (avcodec_receive_frame(cctx, frm) == 0) {
            int max_out = swr_get_out_samples(swr, frm->nb_samples);
            if (max_out <= 0) {
                av_frame_unref(frm);
                continue;
            }
            if (pcm_frames + (size_t)max_out > max_frames) {
                max_out = (int)(max_frames - pcm_frames);
                if (max_out <= 0) {
                    av_frame_unref(frm);
                    eof = 1;
                    break;
                }
            }
            if (pcm_frames + (size_t)max_out > pcm_cap) {
                size_t new_cap = pcm_cap * 2u;
                while (new_cap < pcm_frames + (size_t)max_out) new_cap *= 2u;
                if (new_cap > max_frames) new_cap = max_frames;
                float *npcm = (float *)realloc(pcm, new_cap * (size_t)out_ch * sizeof(float));
                if (!npcm) {
                    av_frame_unref(frm);
                    goto cleanup;
                }
                pcm     = npcm;
                pcm_cap = new_cap;
            }
            uint8_t *out_ptr[1] = { (uint8_t *)(pcm + pcm_frames * (size_t)out_ch) };
            int got = swr_convert(swr, out_ptr, max_out,
                                  (const uint8_t **)frm->extended_data, frm->nb_samples);
            if (got > 0) pcm_frames += (size_t)got;
            av_frame_unref(frm);
        }
    }

    /* Flush resampler tail */
    if (pcm_frames < max_frames) {
        int rem = swr_get_out_samples(swr, 0);
        if (rem > 0) {
            if (pcm_frames + (size_t)rem > max_frames)
                rem = (int)(max_frames - pcm_frames);
            if (pcm_frames + (size_t)rem > pcm_cap) {
                float *npcm = (float *)realloc(pcm, (pcm_frames + (size_t)rem) * (size_t)out_ch * sizeof(float));
                if (npcm) {
                    pcm     = npcm;
                    pcm_cap = pcm_frames + (size_t)rem;
                } else {
                    rem = 0;
                }
            }
            if (rem > 0) {
                uint8_t *out_ptr[1] = { (uint8_t *)(pcm + pcm_frames * (size_t)out_ch) };
                int got = swr_convert(swr, out_ptr, rem, NULL, 0);
                if (got > 0) pcm_frames += (size_t)got;
            }
        }
    }

    if (pcm_frames > 0) {
        size_t exact_bytes = pcm_frames * (size_t)out_ch * sizeof(float);
        float *shrunk = (float *)realloc(pcm, exact_bytes);
        if (shrunk) pcm = shrunk;
        out_clip->pcm         = pcm;
        out_clip->n_frames    = pcm_frames;
        out_clip->channels    = out_ch;
        out_clip->sample_rate = src_sr;
        pcm = NULL;
        ok  = 1;
    }

cleanup:
    if (pcm)  free(pcm);
    if (frm)  av_frame_free(&frm);
    if (pkt)  av_packet_free(&pkt);
    if (swr)  swr_free(&swr);
    if (cctx) avcodec_free_context(&cctx);
    return ok;
}

static int __cdecl api_decode_clip_file(const char *path, size_t max_frames,
                                        sm5_pcm_clip_t *out_clip)
{
    AVFormatContext *fmt = NULL;
    if (!path || !path[0] || !out_clip) return 0;
    if (avformat_open_input(&fmt, path, NULL, NULL) < 0 || !fmt)
        return 0;
    int ok = decode_avformat_full_clip(fmt, max_frames, out_clip);
    avformat_close_input(&fmt);
    return ok;
}

static int __cdecl api_decode_clip_kovs_mem(const uint8_t *raw, uint32_t raw_size,
                                            size_t max_frames, sm5_pcm_clip_t *out_clip)
{
    if (!raw || raw_size <= 32u || !out_clip) return 0;
    if (memcmp(raw, "KOVS", 4) != 0) return 0;

    uint32_t ogg_size = 0;
    memcpy(&ogg_size, raw + 4, 4);
    if (ogg_size == 0u || ogg_size > raw_size - 32u)
        ogg_size = raw_size - 32u;

    uint8_t *avio_buf = (uint8_t *)av_malloc(SM5C_MEM_AVIO_BUF_SZ);
    if (!avio_buf) return 0;

    mem_kovs_io_t io;
    io.data   = raw + 32u;
    io.size   = (int64_t)ogg_size;
    io.pos    = 0;
    io.xor256 = 1;

    AVIOContext *pb = avio_alloc_context(avio_buf, SM5C_MEM_AVIO_BUF_SZ, 0,
                                         &io, mem_io_read, NULL, mem_io_seek);
    if (!pb) {
        av_free(avio_buf);
        return 0;
    }

    AVFormatContext *fmt = avformat_alloc_context();
    if (!fmt) {
        av_freep(&pb->buffer);
        avio_context_free(&pb);
        return 0;
    }
    fmt->pb = pb;
    fmt->flags |= AVFMT_FLAG_CUSTOM_IO;

    int ok = 0;
    const AVInputFormat *ogg_fmt = av_find_input_format("ogg");
    if (avformat_open_input(&fmt, NULL, ogg_fmt, NULL) >= 0) {
        ok = decode_avformat_full_clip(fmt, max_frames, out_clip);
        avformat_close_input(&fmt);
    } else {
        avformat_free_context(fmt);
    }

    av_freep(&pb->buffer);
    avio_context_free(&pb);
    return ok;
}

static void __cdecl api_free_pcm(float *pcm)
{
    if (pcm) free(pcm);
}

/* ============================================================================
 * 6. Single Versioned Export
 * ============================================================================ */
static const sm5_codecs_api_t k_codecs_api = {
    .abi_version             = SM5_CODECS_ABI_VERSION,
    .set_log_callback        = api_set_log_callback,
    .vdec_open               = api_vdec_open,
    .vdec_close              = api_vdec_close,
    .vdec_read_frame         = api_vdec_read_frame,
    .vdec_seek               = api_vdec_seek,
    .vframe_free             = api_vframe_free,
    .sws_to_bgra             = api_sws_to_bgra,
    .sws_free                = api_sws_free,
    .adec_open               = api_adec_open,
    .adec_read_f32           = api_adec_read_f32,
    .adec_close              = api_adec_close,
    .bgmdec_open_kovs        = api_bgmdec_open_kovs,
    .bgmdec_open_file        = api_bgmdec_open_file,
    .bgmdec_seek_sample      = api_bgmdec_seek_sample,
    .bgmdec_read_stereo_f32  = api_bgmdec_read_stereo_f32,
    .bgmdec_close            = api_bgmdec_close,
    .decode_clip_file        = api_decode_clip_file,
    .decode_clip_kovs_mem    = api_decode_clip_kovs_mem,
    .free_pcm                = api_free_pcm,
};

__declspec(dllexport) const sm5_codecs_api_t *__cdecl sm5_codecs_get_api(uint32_t expected_abi)
{
    if (expected_abi != SM5_CODECS_ABI_VERSION)
        return NULL;
    return &k_codecs_api;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH)
        DisableThreadLibraryCalls(inst);
    return TRUE;
}
