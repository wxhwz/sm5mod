/* ============================================================================
 * audio_out.c - Unified Multi-Bus WASAPI Float32 Mixer & Soft-Knee Limiter
 *
 * Single shared WASAPI Shared-Mode Float32 event-driven render thread
 * (MMCSS "Pro Audio") with AUDCLNT_E_DEVICE_INVALIDATED hot-swap recovery
 * and DirectSound8 fallback sharing the exact same 4-bus mixer + limiter:
 *   Bus 0: Movie streaming ring buffer (2.0 s, 1/2/5.1ch ITU-R BS.775-3)
 *   Bus 1: BGM dual-deck additive stereo callback
 *   Bus 2: Voice multi-slot additive stereo callback
 *   Bus 3: SE HAL 228-voice + HRTF + reverb additive stereo callback
 *
 * All COM/MMCSS/DS8 entry points (ole32.dll, avrt.dll, dsound.dll) are
 * resolved lazily via LoadLibraryA / GetProcAddress to preserve minimal IAT.
 * ============================================================================ */
#ifndef COBJMACROS
#define COBJMACROS
#endif

#include "audio_out.h"
#include "audio_volume.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"

#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <dsound.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Explicit GUIDs avoid static -luuid linkage */
static const CLSID k_CLSID_MMDeviceEnumerator =
    { 0xBCDE0395u, 0xE52Fu, 0x467Cu, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const IID k_IID_IMMDeviceEnumerator =
    { 0xA95664D2u, 0x9614u, 0x4F35u, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const IID k_IID_IAudioClient =
    { 0x1CB9AD4Cu, 0xDBFAu, 0x4C32u, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
static const IID k_IID_IAudioRenderClient =
    { 0xF294ACFCu, 0x3146u, 0x4483u, { 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2 } };
static const GUID k_SUBTYPE_IEEE_FLOAT =
    { 0x00000003u, 0x0000u, 0x0010u, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
static const GUID k_SUBTYPE_PCM =
    { 0x00000001u, 0x0000u, 0x0010u, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
static const IID k_IID_IDirectSoundBuffer8 =
    { 0x6825A449u, 0x7524u, 0x4D82u, { 0x92, 0x0F, 0x50, 0xE3, 0x6A, 0xB3, 0xAB, 0x1E } };

/* Lazy system DLL function pointers (zero static ole32/avrt/dsound IAT) */
typedef HRESULT (WINAPI *pfn_co_init_ex_t)(LPVOID, DWORD);
typedef void    (WINAPI *pfn_co_uninit_t)(void);
typedef HRESULT (WINAPI *pfn_co_create_inst_t)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID *);
typedef void    (WINAPI *pfn_co_task_free_t)(LPVOID);
typedef HANDLE  (WINAPI *pfn_av_set_mm_t)(LPCSTR, LPDWORD);
typedef BOOL    (WINAPI *pfn_av_rev_mm_t)(HANDLE);
typedef HRESULT (WINAPI *pfn_dsound_create8_t)(LPCGUID, LPDIRECTSOUND8 *, LPUNKNOWN);

static HMODULE              g_h_ole32        = NULL;
static pfn_co_init_ex_t     g_pfn_co_init_ex = NULL;
static pfn_co_uninit_t      g_pfn_co_uninit  = NULL;
static pfn_co_create_inst_t g_pfn_co_create  = NULL;
static pfn_co_task_free_t   g_pfn_co_free    = NULL;

static HMODULE              g_h_avrt         = NULL;
static pfn_av_set_mm_t      g_pfn_av_set_mm  = NULL;
static pfn_av_rev_mm_t      g_pfn_av_rev_mm  = NULL;

static int ensure_ole32_loaded(void)
{
    if (g_pfn_co_init_ex && g_pfn_co_create && g_pfn_co_free && g_pfn_co_uninit)
        return 1;
    if (!g_h_ole32) g_h_ole32 = LoadLibraryA("ole32.dll");
    if (!g_h_ole32) return 0;
    g_pfn_co_init_ex = (pfn_co_init_ex_t)(void *)GetProcAddress(g_h_ole32, "CoInitializeEx");
    g_pfn_co_uninit  = (pfn_co_uninit_t)(void *)GetProcAddress(g_h_ole32, "CoUninitialize");
    g_pfn_co_create  = (pfn_co_create_inst_t)(void *)GetProcAddress(g_h_ole32, "CoCreateInstance");
    g_pfn_co_free    = (pfn_co_task_free_t)(void *)GetProcAddress(g_h_ole32, "CoTaskMemFree");
    return (g_pfn_co_init_ex && g_pfn_co_create && g_pfn_co_free && g_pfn_co_uninit) ? 1 : 0;
}

static void ensure_avrt_loaded(void)
{
    if (g_h_avrt) return;
    g_h_avrt = LoadLibraryA("avrt.dll");
    if (!g_h_avrt) return;
    g_pfn_av_set_mm = (pfn_av_set_mm_t)(void *)GetProcAddress(g_h_avrt, "AvSetMmThreadCharacteristicsA");
    g_pfn_av_rev_mm = (pfn_av_rev_mm_t)(void *)GetProcAddress(g_h_avrt, "AvRevertMmThreadCharacteristics");
}

/* Parameters */
static int g_cfg_backend      = AUD_BACKEND_WASAPI;
static int g_cfg_soft_limiter = 1;

static const char *const k_backend_names[] = { "wasapi", "dsound" };

static const sm5_param_t k_audio_out_params[] = {
    { "Audio", "Backend",           "SM5MEDIA_BACKEND",  "Audio Output Backend",
      "wasapi = Shared Float32 (Recommended), dsound = DirectSound8 fallback",
      SM5_PARAM_ENUM, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_backend, 0, 0.0, 0.0, 1.0, 1.0,
      NULL, k_backend_names, 2, NULL, NULL, NULL },
    { "Audio", "EnableSoftLimiter", "SM5MEDIA_LIMITER",  "Master Soft-Knee Limiter",
      "Float32 true-peak limiter (-0.5 dBFS ceiling) prevents crowd/movie clipping",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE,    SM5_PF_NONE, &g_cfg_soft_limiter, 0, 1.0, 0.0, 1.0, 1.0,
      NULL, NULL, 0, NULL, NULL, NULL },
};

void aud_out_register_params(void)
{
    sm5_param_register_list(k_audio_out_params, SM5_ARRAY_LEN(k_audio_out_params));
    aud_volume_register_params();
}

#define AUD_RING_SECONDS  2u
#define AUD_MAX_CH        8u
#define AUD_MIX_CHUNK     256u
#define AUD_LIM_THRESH    0.79432823f  /* -2.0 dBFS */
#define AUD_LIM_CEIL      0.94406088f  /* -0.5 dBFS */
#define AUD_LIM_KNEE      (AUD_LIM_CEIL - AUD_LIM_THRESH)

typedef struct aud_out_state_s {
    CRITICAL_SECTION lifecycle_cs;
    CRITICAL_SECTION cs;
    int              cs_ready;
    int64_t          qpc_freq;

    volatile LONG    mix_sample_rate;
    volatile LONG    mix_channels;
    volatile LONG    mix_is_float;
    volatile LONG    mix_bits;

    HANDLE           thread;
    HANDLE           ev_stop;
    HANDLE           ev_ready;
    volatile LONG    thread_run;
    volatile LONG    init_ok;
    int              using_wasapi;

    /* Bus 0: Movie stream */
    int              src_sample_rate;
    int              src_channels;
    volatile LONG    movie_active;
    volatile LONG    movie_playing;
    volatile LONG    movie_paused;
    volatile LONG    movie_finished;

    float           *ring;
    size_t           ring_cap_frames;
    size_t           ring_r;
    size_t           ring_w;
    size_t           ring_count;
    int              ring_eof;
    volatile LONG    ring_drained;
    HANDLE           ev_space;

    uint64_t         frames_submitted;
    uint64_t         clk_played_frames;
    int64_t          clk_anchor_qpc;
    double           clk_last_sec;
    double           clk_max_interp_sec;
    int              movie_draining;
    UINT32           movie_drain_rem;

    /* Bus 1..3 pull callbacks (in-flight counters prevent UAF on unregister) */
    aud_bus_mix_cb_t bgm_cb;
    void            *bgm_ctx;
    volatile LONG    bgm_active;
    volatile LONG    bgm_inflight;

    aud_bus_mix_cb_t voice_cb;
    void            *voice_ctx;
    volatile LONG    voice_active;
    volatile LONG    voice_inflight;

    aud_bus_mix_cb_t se_cb;
    void            *se_ctx;
    volatile LONG    se_active;
    volatile LONG    se_inflight;

    /* Render-thread DSP state */
    float            cur_movie_gain;
    float            lim_env;
    float            gain_alpha;
    float            lim_att;
    float            lim_rel;

    volatile LONG    limiter_peaks;
    volatile LONG    audio_reinits;
} aud_out_state_t;

static aud_out_state_t g_aud;

static int64_t aud_qpc_now(void)
{
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return q.QuadPart;
}

static int format_is_ieee_float(const WAVEFORMATEX *wf)
{
    if (!wf) return 0;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) return 1;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const WAVEFORMATEXTENSIBLE *wfe = (const WAVEFORMATEXTENSIBLE *)wf;
        if (memcmp(&wfe->SubFormat, &k_SUBTYPE_IEEE_FLOAT, sizeof(GUID)) == 0 &&
            wf->wBitsPerSample == 32)
            return 1;
    }
    return 0;
}

static int format_is_pcm16(const WAVEFORMATEX *wf)
{
    if (!wf) return 0;
    if (wf->wFormatTag == WAVE_FORMAT_PCM && wf->wBitsPerSample == 16) return 1;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const WAVEFORMATEXTENSIBLE *wfe = (const WAVEFORMATEXTENSIBLE *)wf;
        if (memcmp(&wfe->SubFormat, &k_SUBTYPE_PCM, sizeof(GUID)) == 0 &&
            wf->wBitsPerSample == 16)
            return 1;
    }
    return 0;
}

static int probe_wasapi_mix_format(int *out_sr, int *out_ch, int *out_is_flt, int *out_bits)
{
    if (!ensure_ole32_loaded()) return 0;
    HRESULT hr_co = g_pfn_co_init_ex(NULL, COINIT_MULTITHREADED);
    int did_co = SUCCEEDED(hr_co);
    IMMDeviceEnumerator *enm = NULL;
    IMMDevice *dev = NULL;
    IAudioClient *cli = NULL;
    WAVEFORMATEX *wf = NULL;
    int ok = 0;

    HRESULT hr = g_pfn_co_create(&k_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                                 &k_IID_IMMDeviceEnumerator, (void **)&enm);
    if (SUCCEEDED(hr) && enm) {
        hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(enm, eRender, eConsole, &dev);
        if (SUCCEEDED(hr) && dev) {
            hr = IMMDevice_Activate(dev, &k_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&cli);
            if (SUCCEEDED(hr) && cli) {
                hr = IAudioClient_GetMixFormat(cli, &wf);
                if (SUCCEEDED(hr) && wf) {
                    if (out_sr)     *out_sr     = (int)wf->nSamplesPerSec;
                    if (out_ch)     *out_ch     = (int)wf->nChannels;
                    if (out_is_flt) *out_is_flt = format_is_ieee_float(wf);
                    if (out_bits)   *out_bits   = (int)wf->wBitsPerSample;
                    ok = 1;
                    g_pfn_co_free(wf);
                }
                IAudioClient_Release(cli);
            }
            IMMDevice_Release(dev);
        }
        IMMDeviceEnumerator_Release(enm);
    }
    if (did_co) g_pfn_co_uninit();
    return ok;
}

static void mix_movie_channels_frame(const float *src, int src_ch, float *dst, int dst_ch,
                                     float w_flfr, float w_fc, float w_lfe, float w_sur,
                                     float fc_extra)
{
    int c;
    for (c = 0; c < dst_ch; c++) dst[c] = 0.0f;

    if (src_ch == 6) {
        float fl = src[0], fr = src[1], fc = src[2], lfe = src[3], bl = src[4], br = src[5];
        if (dst_ch == 2) {
            dst[0] = w_flfr * fl + w_fc * fc + w_lfe * lfe + w_sur * bl;
            dst[1] = w_flfr * fr + w_fc * fc + w_lfe * lfe + w_sur * br;
        } else if (dst_ch >= 6) {
            dst[0] = fl;
            dst[1] = fr;
            dst[2] = fc * fc_extra;
            dst[3] = lfe;
            dst[4] = bl;
            dst[5] = br;
        } else if (dst_ch == 1) {
            float l = w_flfr * fl + w_fc * fc + w_sur * bl;
            float r = w_flfr * fr + w_fc * fc + w_sur * br;
            dst[0] = 0.5f * (l + r);
        } else {
            dst[0] = fl + w_fc * fc;
            if (dst_ch > 1) dst[1] = fr + w_fc * fc;
            if (dst_ch > 2) dst[2] = bl;
            if (dst_ch > 3) dst[3] = br;
        }
    } else if (src_ch == 2) {
        if (dst_ch >= 2) { dst[0] = src[0]; dst[1] = src[1]; }
        else if (dst_ch == 1) { dst[0] = 0.5f * (src[0] + src[1]); }
    } else if (src_ch == 1) {
        if (dst_ch >= 2) { dst[0] = src[0]; dst[1] = src[0]; }
        else if (dst_ch == 1) { dst[0] = src[0]; }
    } else {
        int n = (src_ch < dst_ch) ? src_ch : dst_ch;
        for (c = 0; c < n; c++) dst[c] = src[c];
    }
}

static void init_dsp_constants(int sample_rate)
{
    double sr = (sample_rate > 8000) ? (double)sample_rate : 48000.0;
    g_aud.cur_movie_gain = aud_vol_compute_movie_linear_gain();
    g_aud.lim_env        = 0.0f;
    g_aud.gain_alpha     = (float)(1.0 - exp(-1.0 / (0.005 * sr)));
    g_aud.lim_att        = (float)exp(-1.0 / (0.0005 * sr));
    g_aud.lim_rel        = (float)exp(-1.0 / (0.060 * sr));
}

static void mix_stereo_bus_into_output(aud_bus_mix_cb_t cb, void *ctx, float *bus_lr,
                                       float *mix_bus, size_t chunk, int out_ch, int mix_sr)
{
    if (!cb) return;
    memset(bus_lr, 0, chunk * 2u * sizeof(float));
    cb(bus_lr, chunk, mix_sr, ctx);
    if (out_ch >= 2) {
        for (size_t i = 0; i < chunk; i++) {
            float *dst = mix_bus + i * (size_t)out_ch;
            dst[0] += bus_lr[i * 2u + 0u];
            dst[1] += bus_lr[i * 2u + 1u];
        }
    } else {
        for (size_t i = 0; i < chunk; i++)
            mix_bus[i] += 0.5f * (bus_lr[i * 2u + 0u] + bus_lr[i * 2u + 1u]);
    }
}

static size_t render_process_block(void *out_buf, size_t n_frames, int out_ch,
                                   int out_is_float, int mix_sr, int *out_silent)
{
    float tmp_movie[AUD_MAX_CH * AUD_MIX_CHUNK];
    float bus_lr[2u * AUD_MIX_CHUNK];
    float mix_bus[AUD_MAX_CH * AUD_MIX_CHUNK];
    float frame_out[AUD_MAX_CH];

    int mov_on = (int)InterlockedCompareExchange(&g_aud.movie_active, 0, 0) &&
                 (int)InterlockedCompareExchange(&g_aud.movie_playing, 0, 0) &&
                 !(int)InterlockedCompareExchange(&g_aud.movie_paused, 0, 0);

    /* Acquire per-bus in-flight guards before reading callback/ctx pointers so
     * concurrent register_bus_source(..., NULL, NULL) waits until this block finishes. */
    int bgm_on = 0, vox_on = 0, se_on = 0;
    aud_bus_mix_cb_t bgm_cb = NULL, vox_cb = NULL, se_cb = NULL;
    void *bgm_ctx = NULL, *vox_ctx = NULL, *se_ctx = NULL;

    InterlockedIncrement(&g_aud.bgm_inflight);
    if (InterlockedCompareExchange(&g_aud.bgm_active, 0, 0) && g_aud.bgm_cb) {
        bgm_on = 1; bgm_cb = g_aud.bgm_cb; bgm_ctx = g_aud.bgm_ctx;
    } else {
        InterlockedDecrement(&g_aud.bgm_inflight);
    }

    InterlockedIncrement(&g_aud.voice_inflight);
    if (InterlockedCompareExchange(&g_aud.voice_active, 0, 0) && g_aud.voice_cb) {
        vox_on = 1; vox_cb = g_aud.voice_cb; vox_ctx = g_aud.voice_ctx;
    } else {
        InterlockedDecrement(&g_aud.voice_inflight);
    }

    InterlockedIncrement(&g_aud.se_inflight);
    if (InterlockedCompareExchange(&g_aud.se_active, 0, 0) && g_aud.se_cb) {
        se_on = 1; se_cb = g_aud.se_cb; se_ctx = g_aud.se_ctx;
    } else {
        InterlockedDecrement(&g_aud.se_inflight);
    }

    if (out_ch > (int)AUD_MAX_CH) out_ch = (int)AUD_MAX_CH;

    if (!mov_on && !bgm_on && !vox_on && !se_on) {
        size_t bytes = n_frames * (size_t)out_ch * (out_is_float ? sizeof(float) : sizeof(int16_t));
        memset(out_buf, 0, bytes);
        if (out_silent) *out_silent = 1;
        return 0;
    }

    float target_movie_gain = mov_on ? aud_vol_compute_movie_linear_gain() : 0.0f;
    float w_flfr = 1.0f, w_fc = 0.70710678f, w_lfe = 0.0f, w_sur = 0.70710678f;
    float fc_extra = 1.0f;
    if (mov_on) {
        aud_vol_get_51_downmix_weights(&w_flfr, &w_fc, &w_lfe, &w_sur);
        float cdb = aud_vol_get_center_boost_db();
        if (cdb != 0.0f) fc_extra = (float)pow(10.0, (double)cdb / 20.0);
    }

    int use_limiter = g_cfg_soft_limiter;
    int hit_limiter = 0;
    size_t movie_consumed_total = 0;
    size_t written = 0;

    while (written < n_frames) {
        size_t chunk = n_frames - written;
        if (chunk > AUD_MIX_CHUNK) chunk = AUD_MIX_CHUNK;

        memset(mix_bus, 0, chunk * (size_t)out_ch * sizeof(float));

        /* Bus 0: Movie stream */
        if (mov_on) {
            size_t avail = 0;
            int src_ch = 0, eof_now = 0;
            HANDLE ev_sp = NULL;

            EnterCriticalSection(&g_aud.cs);
            src_ch = g_aud.src_channels;
            ev_sp  = g_aud.ev_space;
            if (g_aud.ring && src_ch > 0 && src_ch <= (int)AUD_MAX_CH && g_aud.ring_count > 0) {
                avail = (g_aud.ring_count < chunk) ? g_aud.ring_count : chunk;
                size_t first = g_aud.ring_cap_frames - g_aud.ring_r;
                if (first > avail) first = avail;
                memcpy(tmp_movie, g_aud.ring + g_aud.ring_r * (size_t)src_ch,
                       first * (size_t)src_ch * sizeof(float));
                if (avail > first) {
                    memcpy(tmp_movie + first * (size_t)src_ch, g_aud.ring,
                           (avail - first) * (size_t)src_ch * sizeof(float));
                }
                g_aud.ring_r = (g_aud.ring_r + avail) % g_aud.ring_cap_frames;
                g_aud.ring_count -= avail;
            }
            eof_now = (g_aud.ring_eof && g_aud.ring_count == 0);
            if (eof_now && avail < chunk) InterlockedExchange(&g_aud.ring_drained, 1);
            LeaveCriticalSection(&g_aud.cs);

            if (avail > 0 && ev_sp) SetEvent(ev_sp);

            for (size_t i = 0; i < avail; i++) {
                g_aud.cur_movie_gain += g_aud.gain_alpha * (target_movie_gain - g_aud.cur_movie_gain);
                mix_movie_channels_frame(tmp_movie + i * (size_t)src_ch, src_ch, frame_out, out_ch,
                                         w_flfr, w_fc, w_lfe, w_sur, fc_extra);
                float *dst = mix_bus + i * (size_t)out_ch;
                for (int c = 0; c < out_ch; c++)
                    dst[c] += frame_out[c] * g_aud.cur_movie_gain;
            }
            movie_consumed_total += avail;
        }

        if (bgm_on) mix_stereo_bus_into_output(bgm_cb, bgm_ctx, bus_lr, mix_bus, chunk, out_ch, mix_sr);
        if (vox_on) mix_stereo_bus_into_output(vox_cb, vox_ctx, bus_lr, mix_bus, chunk, out_ch, mix_sr);
        if (se_on)  mix_stereo_bus_into_output(se_cb,  se_ctx,  bus_lr, mix_bus, chunk, out_ch, mix_sr);

        for (size_t i = 0; i < chunk; i++) {
            int c;
            float *src = mix_bus + i * (size_t)out_ch;

            if (use_limiter) {
                float pk = 0.0f;
                for (c = 0; c < out_ch; c++) {
                    float a = (src[c] < 0.0f) ? -src[c] : src[c];
                    if (a > pk) pk = a;
                }
                float env = g_aud.lim_env;
                env = (pk > env) ? (g_aud.lim_att * env + (1.0f - g_aud.lim_att) * pk)
                                 : (g_aud.lim_rel * env + (1.0f - g_aud.lim_rel) * pk);
                g_aud.lim_env = env;

                float eff_pk = (pk > env) ? pk : env;
                if (eff_pk > AUD_LIM_THRESH) {
                    float excess = eff_pk - AUD_LIM_THRESH;
                    float out_pk = AUD_LIM_THRESH + AUD_LIM_KNEE * (excess / (excess + AUD_LIM_KNEE));
                    float lg = out_pk / eff_pk;
                    for (c = 0; c < out_ch; c++) src[c] *= lg;
                    hit_limiter = 1;
                }
            }

            size_t dst_idx = (written + i) * (size_t)out_ch;
            if (out_is_float) {
                float *dstf = (float *)out_buf + dst_idx;
                for (c = 0; c < out_ch; c++) {
                    float s = src[c];
                    if (s > 0.999f) s = 0.999f;
                    else if (s < -0.999f) s = -0.999f;
                    dstf[c] = s;
                }
            } else {
                int16_t *dsts = (int16_t *)out_buf + dst_idx;
                for (c = 0; c < out_ch; c++) {
                    float s = src[c];
                    if (s > 0.999f) s = 0.999f;
                    else if (s < -0.999f) s = -0.999f;
                    dsts[c] = (int16_t)(s * 32767.0f);
                }
            }
        }
        written += chunk;
    }

    if (bgm_on) InterlockedDecrement(&g_aud.bgm_inflight);
    if (vox_on) InterlockedDecrement(&g_aud.voice_inflight);
    if (se_on)  InterlockedDecrement(&g_aud.se_inflight);

    if (hit_limiter) InterlockedIncrement(&g_aud.limiter_peaks);
    if (out_silent) *out_silent = 0;
    return movie_consumed_total;
}

static void update_movie_clock_after_write(size_t consumed, UINT32 pad, UINT32 avail, int sr)
{
    if (!InterlockedCompareExchange(&g_aud.movie_active, 0, 0)) return;

    if (consumed > 0) {
        int64_t qnow = aud_qpc_now();
        EnterCriticalSection(&g_aud.cs);
        g_aud.frames_submitted += (uint64_t)consumed;
        uint64_t pending = (uint64_t)pad + (uint64_t)consumed;
        uint64_t played = (g_aud.frames_submitted > pending) ? (g_aud.frames_submitted - pending) : 0ull;
        if (played > g_aud.clk_played_frames) g_aud.clk_played_frames = played;
        g_aud.clk_anchor_qpc = qnow;
        double sec = (double)g_aud.clk_played_frames / (double)sr;
        if (sec > g_aud.clk_last_sec) g_aud.clk_last_sec = sec;
        LeaveCriticalSection(&g_aud.cs);
    } else if (InterlockedCompareExchange(&g_aud.ring_drained, 0, 0)) {
        if (!g_aud.movie_draining) {
            g_aud.movie_draining  = 1;
            g_aud.movie_drain_rem = pad;
        } else if (g_aud.movie_drain_rem > avail) {
            g_aud.movie_drain_rem -= avail;
        } else {
            g_aud.movie_drain_rem = 0;
        }
        int64_t qnow = aud_qpc_now();
        EnterCriticalSection(&g_aud.cs);
        uint64_t played = (g_aud.frames_submitted > (uint64_t)g_aud.movie_drain_rem)
                              ? (g_aud.frames_submitted - (uint64_t)g_aud.movie_drain_rem)
                              : 0ull;
        if (played > g_aud.clk_played_frames) {
            g_aud.clk_played_frames = played;
            g_aud.clk_anchor_qpc = qnow;
            double sec = (double)played / (double)sr;
            if (sec > g_aud.clk_last_sec) g_aud.clk_last_sec = sec;
        }
        LeaveCriticalSection(&g_aud.cs);
        if (g_aud.movie_drain_rem == 0u)
            InterlockedExchange(&g_aud.movie_finished, 1);
    }
}

/* ---- WASAPI Shared-Mode Event-Driven Render Thread ---- */
static DWORD WINAPI wasapi_render_thread(LPVOID arg)
{
    (void)arg;
    if (!ensure_ole32_loaded()) {
        InterlockedExchange(&g_aud.init_ok, 0);
        if (g_aud.ev_ready) SetEvent(g_aud.ev_ready);
        return 0;
    }

    HRESULT hr_co = g_pfn_co_init_ex(NULL, COINIT_MULTITHREADED);
    int did_co = SUCCEEDED(hr_co);
    HANDLE avrt_h = NULL;
    DWORD avrt_idx = 0;
    int signaled_ready = 0;

    ensure_avrt_loaded();
    if (g_pfn_av_set_mm)
        avrt_h = g_pfn_av_set_mm("Pro Audio", &avrt_idx);

    while (InterlockedCompareExchange(&g_aud.thread_run, 0, 0)) {
        IMMDeviceEnumerator *enm = NULL;
        IMMDevice *dev = NULL;
        IAudioClient *cli = NULL;
        IAudioRenderClient *ren = NULL;
        WAVEFORMATEX *wf = NULL;
        HANDLE ev_buf = NULL;
        UINT32 buf_frames = 0;
        int started = 0, use_event = 1, device_lost = 0;

        HRESULT hr = g_pfn_co_create(&k_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                                     &k_IID_IMMDeviceEnumerator, (void **)&enm);
        if (FAILED(hr) || !enm) goto iter_fail;

        hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(enm, eRender, eConsole, &dev);
        if (FAILED(hr) || !dev) goto iter_fail;

        hr = IMMDevice_Activate(dev, &k_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&cli);
        if (FAILED(hr) || !cli) goto iter_fail;

        hr = IAudioClient_GetMixFormat(cli, &wf);
        if (FAILED(hr) || !wf) goto iter_fail;

        int mix_sr   = (int)wf->nSamplesPerSec;
        int mix_ch   = (int)wf->nChannels;
        int mix_flt  = format_is_ieee_float(wf);
        int mix_bits = (int)wf->wBitsPerSample;

        if (!mix_flt && !format_is_pcm16(wf)) {
            SM5_LOGW("audio", "Unsupported WASAPI mix format tag=%u bits=%u",
                     (unsigned)wf->wFormatTag, (unsigned)wf->wBitsPerSample);
            goto iter_fail;
        }

        InterlockedExchange(&g_aud.mix_sample_rate, (LONG)mix_sr);
        InterlockedExchange(&g_aud.mix_channels,    (LONG)mix_ch);
        InterlockedExchange(&g_aud.mix_is_float,    (LONG)mix_flt);
        InterlockedExchange(&g_aud.mix_bits,        (LONG)mix_bits);

        ev_buf = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!ev_buf) goto iter_fail;

        hr = IAudioClient_Initialize(cli, AUDCLNT_SHAREMODE_SHARED,
                                     AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                     200000, 0, wf, NULL);
        if (FAILED(hr)) {
            use_event = 0;
            hr = IAudioClient_Initialize(cli, AUDCLNT_SHAREMODE_SHARED,
                                         0, 400000, 0, wf, NULL);
            if (FAILED(hr)) {
                SM5_LOGW("audio", "WASAPI Initialize failed hr=0x%08X", (unsigned)hr);
                goto iter_fail;
            }
        } else {
            hr = IAudioClient_SetEventHandle(cli, ev_buf);
            if (FAILED(hr)) {
                SM5_LOGW("audio", "WASAPI SetEventHandle failed hr=0x%08X", (unsigned)hr);
                goto iter_fail;
            }
        }

        hr = IAudioClient_GetBufferSize(cli, &buf_frames);
        if (FAILED(hr) || buf_frames == 0) goto iter_fail;

        hr = IAudioClient_GetService(cli, &k_IID_IAudioRenderClient, (void **)&ren);
        if (FAILED(hr) || !ren) goto iter_fail;

        init_dsp_constants(mix_sr);
        g_aud.clk_max_interp_sec = (double)buf_frames / (double)mix_sr;

        {
            BYTE *data = NULL;
            if (SUCCEEDED(IAudioRenderClient_GetBuffer(ren, buf_frames, &data)) && data)
                IAudioRenderClient_ReleaseBuffer(ren, buf_frames, AUDCLNT_BUFFERFLAGS_SILENT);
        }

        hr = IAudioClient_Start(cli);
        if (FAILED(hr)) {
            SM5_LOGW("audio", "WASAPI Start failed hr=0x%08X", (unsigned)hr);
            goto iter_fail;
        }
        started = 1;

        SM5_LOGI("audio", "WASAPI unified mixer ready: %dHz %dch %s (buf=%u frames, event=%d)",
                 mix_sr, mix_ch, mix_flt ? "float32" : "s16", (unsigned)buf_frames, use_event);

        if (!signaled_ready) {
            signaled_ready = 1;
            InterlockedExchange(&g_aud.init_ok, 1);
            if (g_aud.ev_ready) SetEvent(g_aud.ev_ready);
        }

        HANDLE waits[2] = { g_aud.ev_stop, ev_buf };
        while (InterlockedCompareExchange(&g_aud.thread_run, 0, 0)) {
            if (use_event) {
                if (WaitForMultipleObjects(2, waits, FALSE, 25u) == WAIT_OBJECT_0) break;
            } else {
                if (WaitForSingleObject(g_aud.ev_stop, 8u) == WAIT_OBJECT_0) break;
            }
            if (!InterlockedCompareExchange(&g_aud.thread_run, 0, 0)) break;

            UINT32 pad = 0;
            hr = IAudioClient_GetCurrentPadding(cli, &pad);
            if (FAILED(hr)) {
                if (hr == (HRESULT)AUDCLNT_E_DEVICE_INVALIDATED ||
                    hr == (HRESULT)AUDCLNT_E_SERVICE_NOT_RUNNING) {
                    SM5_LOGW("audio", "WASAPI device invalidated (hr=0x%08X), reconnecting", (unsigned)hr);
                    device_lost = 1;
                    break;
                }
                continue;
            }

            UINT32 avail = (buf_frames > pad) ? (buf_frames - pad) : 0u;
            if (avail > 0u) {
                BYTE *data = NULL;
                hr = IAudioRenderClient_GetBuffer(ren, avail, &data);
                if (SUCCEEDED(hr) && data) {
                    int silent = 0;
                    size_t consumed = render_process_block(data, (size_t)avail,
                                                           mix_ch, mix_flt, mix_sr, &silent);
                    DWORD flags = silent ? AUDCLNT_BUFFERFLAGS_SILENT : 0u;
                    hr = IAudioRenderClient_ReleaseBuffer(ren, avail, flags);
                    if (hr == (HRESULT)AUDCLNT_E_DEVICE_INVALIDATED) {
                        device_lost = 1;
                        break;
                    }
                    update_movie_clock_after_write(consumed, pad, avail, mix_sr);
                } else if (hr == (HRESULT)AUDCLNT_E_DEVICE_INVALIDATED) {
                    device_lost = 1;
                    break;
                }
            }
        }

        if (started) IAudioClient_Stop(cli);
        goto iter_cleanup;

iter_fail:
        if (!signaled_ready) {
            signaled_ready = 1;
            InterlockedExchange(&g_aud.init_ok, 0);
            if (g_aud.ev_ready) SetEvent(g_aud.ev_ready);
            device_lost = 0;
        } else {
            device_lost = 1;
        }

iter_cleanup:
        if (ren) IAudioRenderClient_Release(ren);
        if (cli) IAudioClient_Release(cli);
        if (wf)  g_pfn_co_free(wf);
        if (dev) IMMDevice_Release(dev);
        if (enm) IMMDeviceEnumerator_Release(enm);
        if (ev_buf) CloseHandle(ev_buf);

        if (!device_lost) break;
        InterlockedIncrement(&g_aud.audio_reinits);
        if (WaitForSingleObject(g_aud.ev_stop, 200u) == WAIT_OBJECT_0) break;
    }

    if (avrt_h && g_pfn_av_rev_mm) g_pfn_av_rev_mm(avrt_h);
    if (did_co) g_pfn_co_uninit();
    return 0;
}

/* ---- DirectSound8 Fallback Render Thread ---- */
static HWND get_engine_hwnd_or_desktop(void)
{
    if (g_va.platform.dat_global_state) {
        const uint8_t *gs = (const uint8_t *)g_va.platform.dat_global_state;
        HWND hw = *(HWND const *)(gs + SM5_OFF_GS_HWND);
        if (hw && IsWindow(hw)) return hw;
    }
    return GetDesktopWindow();
}

static DWORD WINAPI dsound_render_thread(LPVOID arg)
{
    HMODULE hds = LoadLibraryA("dsound.dll");
    pfn_dsound_create8_t pfn_create =
        hds ? (pfn_dsound_create8_t)(void *)GetProcAddress(hds, "DirectSoundCreate8") : NULL;
    IDirectSound8 *ds = NULL;
    IDirectSoundBuffer *buf1 = NULL;
    IDirectSoundBuffer8 *dsb = NULL;
    int sr = (int)InterlockedCompareExchange(&g_aud.mix_sample_rate, 0, 0);
    if (sr < 8000 || sr > 192000) sr = 48000;
    int ch = 2;
    DWORD frame_bytes = (DWORD)(ch * 2);
    DWORD buf_frames  = (DWORD)(sr / 2);
    DWORD buf_bytes   = buf_frames * frame_bytes;
    DWORD write_pos   = 0;
    int16_t *scratch  = NULL;
    (void)arg;

    if (!pfn_create) goto fail;
    if (FAILED(pfn_create(NULL, &ds, NULL)) || !ds) goto fail;

    HWND hw = get_engine_hwnd_or_desktop();
    if (FAILED(IDirectSound8_SetCooperativeLevel(ds, hw, DSSCL_PRIORITY))) {
        if (FAILED(IDirectSound8_SetCooperativeLevel(ds, hw, DSSCL_NORMAL))) goto fail;
    }

    WAVEFORMATEX wf;
    memset(&wf, 0, sizeof(wf));
    wf.wFormatTag      = WAVE_FORMAT_PCM;
    wf.nChannels       = (WORD)ch;
    wf.nSamplesPerSec  = (DWORD)sr;
    wf.wBitsPerSample  = 16;
    wf.nBlockAlign     = (WORD)frame_bytes;
    wf.nAvgBytesPerSec = (DWORD)sr * frame_bytes;

    DSBUFFERDESC desc;
    memset(&desc, 0, sizeof(desc));
    desc.dwSize        = sizeof(desc);
    desc.dwFlags       = DSBCAPS_GLOBALFOCUS | DSBCAPS_GETCURRENTPOSITION2;
    desc.dwBufferBytes = buf_bytes;
    desc.lpwfxFormat   = &wf;

    if (FAILED(IDirectSound8_CreateSoundBuffer(ds, &desc, &buf1, NULL)) || !buf1) goto fail;
    if (FAILED(IDirectSoundBuffer_QueryInterface(buf1, &k_IID_IDirectSoundBuffer8, (void **)&dsb))) {
        IDirectSoundBuffer_Release(buf1);
        buf1 = NULL;
        goto fail;
    }
    IDirectSoundBuffer_Release(buf1);
    buf1 = NULL;

    scratch = (int16_t *)malloc(buf_bytes);
    if (!scratch) goto fail;

    InterlockedExchange(&g_aud.mix_sample_rate, (LONG)sr);
    InterlockedExchange(&g_aud.mix_channels,    (LONG)ch);
    InterlockedExchange(&g_aud.mix_is_float,    0);
    InterlockedExchange(&g_aud.mix_bits,        16);
    init_dsp_constants(sr);
    g_aud.clk_max_interp_sec = 0.040;

    {
        void *p1 = NULL, *p2 = NULL;
        DWORD n1 = 0, n2 = 0;
        if (SUCCEEDED(IDirectSoundBuffer8_Lock(dsb, 0, buf_bytes, &p1, &n1, &p2, &n2, 0))) {
            memset(p1, 0, n1);
            if (p2 && n2) memset(p2, 0, n2);
            IDirectSoundBuffer8_Unlock(dsb, p1, n1, p2, n2);
        }
    }
    write_pos = (DWORD)(sr / 20) * frame_bytes;
    IDirectSoundBuffer8_SetCurrentPosition(dsb, 0);
    if (FAILED(IDirectSoundBuffer8_Play(dsb, 0, 0, DSBPLAY_LOOPING))) goto fail;

    SM5_LOGI("audio", "DirectSound8 unified mixer fallback ready %dHz %dch s16", sr, ch);
    InterlockedExchange(&g_aud.init_ok, 1);
    if (g_aud.ev_ready) SetEvent(g_aud.ev_ready);

    while (InterlockedCompareExchange(&g_aud.thread_run, 0, 0)) {
        if (WaitForSingleObject(g_aud.ev_stop, 10u) == WAIT_OBJECT_0) break;
        if (!InterlockedCompareExchange(&g_aud.thread_run, 0, 0)) break;

        DWORD play_cur = 0, wr_cur = 0;
        if (FAILED(IDirectSoundBuffer8_GetCurrentPosition(dsb, &play_cur, &wr_cur))) continue;

        DWORD queued   = (write_pos + buf_bytes - play_cur) % buf_bytes;
        DWORD target_q = (DWORD)(sr / 10) * frame_bytes;
        if (queued < target_q) {
            DWORD need_bytes  = (target_q - queued) & ~(frame_bytes - 1u);
            DWORD need_frames = need_bytes / frame_bytes;
            if (need_frames > 0u) {
                int silent = 0;
                size_t consumed = render_process_block(scratch, (size_t)need_frames, ch, 0, sr, &silent);
                void *p1 = NULL, *p2 = NULL;
                DWORD n1 = 0, n2 = 0;
                if (SUCCEEDED(IDirectSoundBuffer8_Lock(dsb, write_pos, need_bytes,
                                                       &p1, &n1, &p2, &n2, 0))) {
                    memcpy(p1, scratch, n1);
                    if (p2 && n2) memcpy(p2, (uint8_t *)scratch + n1, n2);
                    IDirectSoundBuffer8_Unlock(dsb, p1, n1, p2, n2);
                    write_pos = (write_pos + need_bytes) % buf_bytes;
                }
                update_movie_clock_after_write(consumed, (UINT32)(queued / frame_bytes),
                                               (UINT32)need_frames, sr);
            }
        }
    }

    IDirectSoundBuffer8_Stop(dsb);
    goto cleanup;

fail:
    InterlockedExchange(&g_aud.init_ok, 0);
    if (g_aud.ev_ready) SetEvent(g_aud.ev_ready);

cleanup:
    if (scratch) free(scratch);
    if (dsb) IDirectSoundBuffer8_Release(dsb);
    if (ds)  IDirectSound8_Release(ds);
    if (hds) FreeLibrary(hds);
    return 0;
}

/* ---- Render Engine Lifecycle (caller holds lifecycle_cs) ---- */
static int ensure_engine_running_locked(void)
{
    if (g_aud.thread != NULL) {
        if (WaitForSingleObject(g_aud.thread, 0) == WAIT_TIMEOUT)
            return 1;
        CloseHandle(g_aud.thread);
        g_aud.thread = NULL;
    }

    if (!g_aud.ev_stop)  g_aud.ev_stop  = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_aud.ev_ready) g_aud.ev_ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    ResetEvent(g_aud.ev_stop);
    ResetEvent(g_aud.ev_ready);
    InterlockedExchange(&g_aud.init_ok, 0);
    InterlockedExchange(&g_aud.thread_run, 1);

    int ok = 0;
    if (g_cfg_backend == AUD_BACKEND_WASAPI) {
        g_aud.using_wasapi = 1;
        g_aud.thread = CreateThread(NULL, 0, wasapi_render_thread, NULL, 0, NULL);
        if (g_aud.thread) {
            WaitForSingleObject(g_aud.ev_ready, 3000u);
            ok = (int)InterlockedCompareExchange(&g_aud.init_ok, 0, 0);
            if (!ok) {
                InterlockedExchange(&g_aud.thread_run, 0);
                SetEvent(g_aud.ev_stop);
                WaitForSingleObject(g_aud.thread, 2000u);
                CloseHandle(g_aud.thread);
                g_aud.thread = NULL;
                ResetEvent(g_aud.ev_stop);
                ResetEvent(g_aud.ev_ready);
            }
        }
    }

    if (!ok) {
        g_aud.using_wasapi = 0;
        InterlockedExchange(&g_aud.thread_run, 1);
        g_aud.thread = CreateThread(NULL, 0, dsound_render_thread, NULL, 0, NULL);
        if (g_aud.thread) {
            WaitForSingleObject(g_aud.ev_ready, 3000u);
            ok = (int)InterlockedCompareExchange(&g_aud.init_ok, 0, 0);
            if (!ok) {
                InterlockedExchange(&g_aud.thread_run, 0);
                SetEvent(g_aud.ev_stop);
                WaitForSingleObject(g_aud.thread, 2000u);
                CloseHandle(g_aud.thread);
                g_aud.thread = NULL;
            }
        }
    }

    if (!ok) SM5_LOGE("audio", "Both WASAPI and DirectSound8 failed to start");
    return ok;
}

static void stop_engine_locked(void)
{
    InterlockedExchange(&g_aud.thread_run, 0);
    if (g_aud.ev_stop) SetEvent(g_aud.ev_stop);
    if (g_aud.thread) {
        WaitForSingleObject(g_aud.thread, 3000u);
        CloseHandle(g_aud.thread);
        g_aud.thread = NULL;
    }
    if (g_aud.ev_stop)  { CloseHandle(g_aud.ev_stop);  g_aud.ev_stop  = NULL; }
    if (g_aud.ev_ready) { CloseHandle(g_aud.ev_ready); g_aud.ev_ready = NULL; }
}

static void maybe_stop_engine_locked(void)
{
    if (!InterlockedCompareExchange(&g_aud.movie_active, 0, 0) &&
        !InterlockedCompareExchange(&g_aud.bgm_active, 0, 0) &&
        !InterlockedCompareExchange(&g_aud.voice_active, 0, 0) &&
        !InterlockedCompareExchange(&g_aud.se_active, 0, 0)) {
        stop_engine_locked();
    }
}

/* ---- Public API ---- */
int aud_out_init(void)
{
    if (!g_aud.cs_ready) {
        LARGE_INTEGER freq;
        memset(&g_aud, 0, sizeof(g_aud));
        InitializeCriticalSection(&g_aud.lifecycle_cs);
        InitializeCriticalSection(&g_aud.cs);
        g_aud.cs_ready        = 1;
        g_aud.qpc_freq        = (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) ? freq.QuadPart : 10000000LL;
        g_aud.mix_sample_rate = 48000;
        g_aud.mix_channels    = 2;
        g_aud.mix_is_float    = 1;
        g_aud.mix_bits        = 32;
    }

    if (g_cfg_backend == AUD_BACKEND_WASAPI) {
        int sr = 48000, ch = 2, flt = 1, bits = 32;
        if (probe_wasapi_mix_format(&sr, &ch, &flt, &bits)) {
            InterlockedExchange(&g_aud.mix_sample_rate, (LONG)sr);
            InterlockedExchange(&g_aud.mix_channels,    (LONG)ch);
            InterlockedExchange(&g_aud.mix_is_float,    (LONG)flt);
            InterlockedExchange(&g_aud.mix_bits,        (LONG)bits);
            SM5_LOGI("audio", "Probed WASAPI mix: %dHz %dch %s (limiter=%d)",
                     sr, ch, flt ? "float32" : "pcm", g_cfg_soft_limiter);
        } else {
            SM5_LOGW("audio", "WASAPI probe failed; will fall back to DirectSound8 on demand");
        }
    } else {
        SM5_LOGI("audio", "Configured for DirectSound8 backend (limiter=%d)", g_cfg_soft_limiter);
    }
    return 1;
}

void aud_out_shutdown(int process_terminating)
{
    if (!g_aud.cs_ready) return;
    if (process_terminating) {
        InterlockedExchange(&g_aud.movie_active, 0);
        InterlockedExchange(&g_aud.movie_playing, 0);
        InterlockedExchange(&g_aud.bgm_active, 0);
        InterlockedExchange(&g_aud.voice_active, 0);
        InterlockedExchange(&g_aud.se_active, 0);
        InterlockedExchange(&g_aud.thread_run, 0);
        g_aud.cs_ready = 0;
        return;
    }

    EnterCriticalSection(&g_aud.lifecycle_cs);
    InterlockedExchange(&g_aud.movie_active, 0);
    InterlockedExchange(&g_aud.movie_playing, 0);
    InterlockedExchange(&g_aud.bgm_active, 0);
    InterlockedExchange(&g_aud.voice_active, 0);
    InterlockedExchange(&g_aud.se_active, 0);
    if (g_aud.ev_space) SetEvent(g_aud.ev_space);
    stop_engine_locked();
    g_aud.bgm_cb    = NULL; g_aud.bgm_ctx   = NULL;
    g_aud.voice_cb  = NULL; g_aud.voice_ctx = NULL;
    g_aud.se_cb     = NULL; g_aud.se_ctx    = NULL;

    EnterCriticalSection(&g_aud.cs);
    if (g_aud.ring) { free(g_aud.ring); g_aud.ring = NULL; }
    g_aud.ring_cap_frames = 0;
    g_aud.ring_count      = 0;
    if (g_aud.ev_space) { CloseHandle(g_aud.ev_space); g_aud.ev_space = NULL; }
    LeaveCriticalSection(&g_aud.cs);
    LeaveCriticalSection(&g_aud.lifecycle_cs);

    DeleteCriticalSection(&g_aud.cs);
    DeleteCriticalSection(&g_aud.lifecycle_cs);
    g_aud.cs_ready = 0;
    SM5_LOGI("audio", "Unified audio mixer shutdown");
}

int aud_out_get_mix_sample_rate(void)
{
    int sr = (int)InterlockedCompareExchange(&g_aud.mix_sample_rate, 0, 0);
    return (sr > 8000) ? sr : 48000;
}

static void register_bus_source(aud_bus_mix_cb_t *slot_cb, void **slot_ctx,
                                volatile LONG *slot_active, volatile LONG *slot_inflight,
                                aud_bus_mix_cb_t cb, void *user_ctx)
{
    if (!g_aud.cs_ready) return;
    EnterCriticalSection(&g_aud.lifecycle_cs);
    if (!cb) {
        InterlockedExchange(slot_active, 0);
        /* Wait for any active render_process_block() invocation on this bus to exit
         * before clearing callback/ctx and letting caller destroy its locks/buffers. */
        while (InterlockedCompareExchange(slot_inflight, 0, 0) != 0)
            Sleep(1);
        *slot_cb  = NULL;
        *slot_ctx = NULL;
        maybe_stop_engine_locked();
    } else {
        *slot_ctx = user_ctx;
        *slot_cb  = cb;
    }
    LeaveCriticalSection(&g_aud.lifecycle_cs);
}

static int set_bus_active(volatile LONG *slot_active, int active)
{
    int ok = 1;
    if (!g_aud.cs_ready) return 0;
    EnterCriticalSection(&g_aud.lifecycle_cs);
    if (active) {
        InterlockedExchange(slot_active, 1);
        ok = ensure_engine_running_locked();
        if (!ok) InterlockedExchange(slot_active, 0);
    } else {
        InterlockedExchange(slot_active, 0);
        maybe_stop_engine_locked();
    }
    LeaveCriticalSection(&g_aud.lifecycle_cs);
    return ok;
}

void aud_out_register_bgm_source(aud_bus_mix_cb_t cb, void *user_ctx)
{
    register_bus_source(&g_aud.bgm_cb, &g_aud.bgm_ctx, &g_aud.bgm_active, &g_aud.bgm_inflight, cb, user_ctx);
}

int aud_out_set_bgm_active(int active)
{
    return set_bus_active(&g_aud.bgm_active, active);
}

void aud_out_register_voice_source(aud_bus_mix_cb_t cb, void *user_ctx)
{
    register_bus_source(&g_aud.voice_cb, &g_aud.voice_ctx, &g_aud.voice_active, &g_aud.voice_inflight, cb, user_ctx);
}

int aud_out_set_voice_active(int active)
{
    return set_bus_active(&g_aud.voice_active, active);
}

void aud_out_register_se_source(aud_bus_mix_cb_t cb, void *user_ctx)
{
    register_bus_source(&g_aud.se_cb, &g_aud.se_ctx, &g_aud.se_active, &g_aud.se_inflight, cb, user_ctx);
}

int aud_out_set_se_active(int active)
{
    return set_bus_active(&g_aud.se_active, active);
}

int aud_out_begin_movie_stream(int sample_rate, int src_channels)
{
    aud_out_stop_movie_stream();
    if (!g_aud.cs_ready) return 0;

    if (sample_rate < 8000 || sample_rate > 192000) sample_rate = 48000;
    if (src_channels < 1 || src_channels > (int)AUD_MAX_CH) src_channels = 2;

    size_t cap_frames = (size_t)sample_rate * AUD_RING_SECONDS;
    float *ring = (float *)malloc(cap_frames * (size_t)src_channels * sizeof(float));
    if (!ring) {
        SM5_LOGE("audio", "Movie ring alloc failed (%u frames x %dch)", (unsigned)cap_frames, src_channels);
        return 0;
    }

    EnterCriticalSection(&g_aud.lifecycle_cs);
    EnterCriticalSection(&g_aud.cs);
    g_aud.ring              = ring;
    g_aud.ring_cap_frames   = cap_frames;
    g_aud.ring_r            = 0;
    g_aud.ring_w            = 0;
    g_aud.ring_count        = 0;
    g_aud.ring_eof          = 0;
    InterlockedExchange(&g_aud.ring_drained, 0);
    g_aud.src_sample_rate   = sample_rate;
    g_aud.src_channels      = src_channels;
    g_aud.frames_submitted  = 0;
    g_aud.clk_played_frames = 0;
    g_aud.clk_anchor_qpc    = 0;
    g_aud.clk_last_sec      = 0.0;
    g_aud.movie_draining    = 0;
    g_aud.movie_drain_rem   = 0;
    if (!g_aud.ev_space)
        g_aud.ev_space = CreateEventW(NULL, FALSE, FALSE, NULL);
    LeaveCriticalSection(&g_aud.cs);

    InterlockedExchange(&g_aud.movie_playing, 0);
    InterlockedExchange(&g_aud.movie_paused, 0);
    InterlockedExchange(&g_aud.movie_finished, 0);
    InterlockedExchange(&g_aud.movie_active, 1);

    int ok = ensure_engine_running_locked();
    if (!ok) {
        InterlockedExchange(&g_aud.movie_active, 0);
        EnterCriticalSection(&g_aud.cs);
        free(g_aud.ring);
        g_aud.ring = NULL;
        g_aud.ring_cap_frames = 0;
        LeaveCriticalSection(&g_aud.cs);
    }
    LeaveCriticalSection(&g_aud.lifecycle_cs);
    return ok;
}

int aud_out_push_movie_pcm(const float *pcm_interleaved, size_t frames, volatile LONG *cancel_flag)
{
    size_t pushed = 0;
    int src_ch = g_aud.src_channels;
    if (!pcm_interleaved || frames == 0 || src_ch <= 0) return 1;

    while (pushed < frames) {
        if (cancel_flag && InterlockedCompareExchange(cancel_flag, 0, 0) == 0) return 0;
        if (!InterlockedCompareExchange(&g_aud.movie_active, 0, 0)) return 0;

        HANDLE ev_sp = NULL;
        EnterCriticalSection(&g_aud.cs);
        ev_sp = g_aud.ev_space;
        if (g_aud.ring && g_aud.ring_cap_frames > g_aud.ring_count) {
            size_t space = g_aud.ring_cap_frames - g_aud.ring_count;
            size_t take  = (frames - pushed < space) ? (frames - pushed) : space;
            size_t first = g_aud.ring_cap_frames - g_aud.ring_w;
            if (first > take) first = take;
            memcpy(g_aud.ring + g_aud.ring_w * (size_t)src_ch,
                   pcm_interleaved + pushed * (size_t)src_ch,
                   first * (size_t)src_ch * sizeof(float));
            if (take > first) {
                memcpy(g_aud.ring,
                       pcm_interleaved + (pushed + first) * (size_t)src_ch,
                       (take - first) * (size_t)src_ch * sizeof(float));
            }
            g_aud.ring_w = (g_aud.ring_w + take) % g_aud.ring_cap_frames;
            g_aud.ring_count += take;
            pushed += take;
        }
        LeaveCriticalSection(&g_aud.cs);

        if (pushed < frames) {
            if (ev_sp) WaitForSingleObject(ev_sp, 10u);
            else Sleep(5u);
        }
    }
    return 1;
}

void aud_out_mark_movie_eof(void)
{
    if (!g_aud.cs_ready) return;
    EnterCriticalSection(&g_aud.cs);
    g_aud.ring_eof = 1;
    if (g_aud.ring_count == 0)
        InterlockedExchange(&g_aud.movie_finished, 1);
    LeaveCriticalSection(&g_aud.cs);
}

int aud_out_start_movie_playback(void)
{
    if (!InterlockedCompareExchange(&g_aud.movie_active, 0, 0)) return 0;
    EnterCriticalSection(&g_aud.cs);
    g_aud.clk_anchor_qpc = aud_qpc_now();
    LeaveCriticalSection(&g_aud.cs);
    InterlockedExchange(&g_aud.movie_paused, 0);
    InterlockedExchange(&g_aud.movie_playing, 1);
    return 1;
}

void aud_out_stop_movie_stream(void)
{
    if (!g_aud.cs_ready) return;

    EnterCriticalSection(&g_aud.lifecycle_cs);
    InterlockedExchange(&g_aud.movie_playing, 0);
    InterlockedExchange(&g_aud.movie_active, 0);
    if (g_aud.ev_space) SetEvent(g_aud.ev_space);
    maybe_stop_engine_locked();

    EnterCriticalSection(&g_aud.cs);
    if (g_aud.ring) { free(g_aud.ring); g_aud.ring = NULL; }
    g_aud.ring_cap_frames   = 0;
    g_aud.ring_r            = 0;
    g_aud.ring_w            = 0;
    g_aud.ring_count        = 0;
    g_aud.ring_eof          = 0;
    InterlockedExchange(&g_aud.ring_drained, 0);
    g_aud.frames_submitted  = 0;
    g_aud.clk_played_frames = 0;
    g_aud.clk_anchor_qpc    = 0;
    g_aud.clk_last_sec      = 0.0;
    g_aud.movie_draining    = 0;
    g_aud.movie_drain_rem   = 0;
    LeaveCriticalSection(&g_aud.cs);
    LeaveCriticalSection(&g_aud.lifecycle_cs);
}

void aud_out_set_movie_paused(int paused)
{
    int prev = (int)InterlockedExchange(&g_aud.movie_paused, paused ? 1 : 0);
    if (prev != (paused ? 1 : 0) && g_aud.cs_ready) {
        EnterCriticalSection(&g_aud.cs);
        if (!paused) g_aud.clk_anchor_qpc = aud_qpc_now();
        LeaveCriticalSection(&g_aud.cs);
    }
}

double aud_out_get_movie_clock_sec(void)
{
    if (!g_aud.cs_ready || !InterlockedCompareExchange(&g_aud.movie_active, 0, 0)) return 0.0;
    int is_playing = (int)InterlockedCompareExchange(&g_aud.movie_playing, 0, 0);
    int is_paused  = (int)InterlockedCompareExchange(&g_aud.movie_paused, 0, 0);
    int sr         = aud_out_get_mix_sample_rate();

    EnterCriticalSection(&g_aud.cs);
    double sec = g_aud.clk_last_sec;
    if (is_playing && !is_paused && g_aud.clk_anchor_qpc > 0 && sr > 0) {
        double dt = (double)(aud_qpc_now() - g_aud.clk_anchor_qpc) / (double)g_aud.qpc_freq;
        if (dt < 0.0) dt = 0.0;
        if (dt > g_aud.clk_max_interp_sec) dt = g_aud.clk_max_interp_sec;
        double est = (double)g_aud.clk_played_frames / (double)sr + dt;
        if (est > sec) {
            sec = est;
            g_aud.clk_last_sec = sec;
        }
    }
    LeaveCriticalSection(&g_aud.cs);
    return sec;
}

int aud_out_is_movie_active(void)
{
    return (int)InterlockedCompareExchange(&g_aud.movie_active, 0, 0);
}

int aud_out_is_movie_finished(void)
{
    return (int)InterlockedCompareExchange(&g_aud.movie_finished, 0, 0);
}

LONG aud_out_get_limiter_peaks(void)
{
    return InterlockedCompareExchange(&g_aud.limiter_peaks, 0, 0);
}

void aud_out_reset_limiter_peaks(void)
{
    InterlockedExchange(&g_aud.limiter_peaks, 0);
}

LONG aud_out_get_reinit_count(void)
{
    return InterlockedCompareExchange(&g_aud.audio_reinits, 0, 0);
}
