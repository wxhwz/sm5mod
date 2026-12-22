/* ============================================================================
 * audio_bgm.c - Dual-Deck Gapless BGM Engine (CBGMManager / KslStrDriver)
 *
 * Replaces DirectSound8 / KSL DVD-spooler BGM with a dual-deck Float32
 * streaming engine routed into audio_out's unified WASAPI mixer:
 *   - Auto-detects active BGMLink path from *(const char**)va_bgm_path_push_imm
 *     (supports both vanilla 40-track BGMLink.g1l and 43-track BGMLink_ext.g1l).
 *   - Streams KOVS (XOR-256 Ogg Vorbis) & loose bgm_overrides/ via sm5codecs.dll
 *     with sample-exact gapless looping, dual-deck crossfade, KSL quadratic fades,
 *     and sample-exact Suspend/Resume across in-battle cutscenes (0 ms stall).
 *
 * XMM audit (IDA CFG + depth <= 10 LTCG): 0 live XMM conflicts across all 11
 * hooked BGM/KslStrDriver sites -> zero runtime XMM save overhead needed.
 * ============================================================================ */
#include "audio_bgm.h"
#include "audio_out.h"
#include "audio_volume.h"
#include "sm5_codecs.h"
#include "sm5_hook.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BGM_MAX_TRACKS    128u
#define BGM_RING_SECONDS  1u
#define BGM_MIX_CHUNK     256u
#define BGM_MICRO_FADE_MS 8u
#define BGM_DEC_CHUNK     1024u

/* ---- Runtime Parameters ---- */
static int   g_cfg_enable       = 1;
static int   g_cfg_crossfade_ms = 200;
static float g_cfg_gain_trim_db = 0.0f;
static float g_cfg_voice_duck_db= 0.0f;
static char  g_cfg_override_dir[MAX_PATH] = "bgm_overrides";

static const sm5_param_t k_bgm_params[] = {
    { "BGM", "Enable",       "SM5MEDIA_BGM",         "Enable BGM Takeover",
      "Route CBGMManager / KslStrDriver through unified WASAPI Float32 mixer",
      SM5_PARAM_BOOL,   SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_enable, 0, 1.0, 0.0, 1.0, 1.0,
      NULL, NULL, 0, "Modules.Audio", NULL, NULL },
    { "BGM", "OverrideDir",  "SM5MEDIA_BGM_DIR",     "BGM Override Directory",
      "Folder for loose bgm00..bgm42.{flac,wav,opus,ogg,mp3,m4a,mka} overrides",
      SM5_PARAM_STRING, SM5_APPLY_RESTART, SM5_PF_NO_BULK_RESET, g_cfg_override_dir, sizeof(g_cfg_override_dir),
      0.0, 0.0, 0.0, 0.0, "bgm_overrides", NULL, 0, "BGM.Enable", NULL, NULL },
    { "BGM", "CrossfadeMs",  "SM5MEDIA_BGM_XFADE",   "BGM Crossfade (ms)",
      "Dual-deck crossfade duration on track change (0 = vanilla stop-then-start)",
      SM5_PARAM_INT,    SM5_APPLY_LIVE,    SM5_PF_NONE, &g_cfg_crossfade_ms, 0, 200.0, 0.0, 5000.0, 50.0,
      NULL, NULL, 0, "BGM.Enable", NULL, NULL },
    { "BGM", "GainTrimDb",   "SM5MEDIA_BGM_DB",      "BGM Loudness Trim (dB)",
      "Overall BGM loudness trim (-24..+24 dB, 0 = exact vanilla/combat mix)",
      SM5_PARAM_FLOAT,  SM5_APPLY_LIVE,    SM5_PF_NONE, &g_cfg_gain_trim_db, 0, 0.0, -24.0, 24.0, 0.5,
      NULL, NULL, 0, "BGM.Enable", NULL, NULL },
    { "BGM", "VoiceDuckDb",  "SM5MEDIA_BGM_DUCKDB",  "Extra Voice Ducking (dB)",
      "Optional extra BGM ducking during active voice (0 = off, e.g. -2.0)",
      SM5_PARAM_FLOAT,  SM5_APPLY_LIVE,    SM5_PF_NONE, &g_cfg_voice_duck_db, 0, 0.0, -24.0, 0.0, 0.5,
      NULL, NULL, 0, "BGM.Enable", NULL, NULL },
};

void aud_bgm_register_params(void)
{
    sm5_param_register_list(k_bgm_params, SM5_ARRAY_LEN(k_bgm_params));
}

int aud_bgm_is_enabled(void)
{
    return g_cfg_enable;
}

/* ---- _L1G Index & Deck Structures ---- */
typedef struct bgm_g1l_entry_s {
    uint64_t kovs_off;
    uint32_t ogg_size;
    uint32_t loop_start;
    int      valid;
} bgm_g1l_entry_t;

typedef struct bgm_g1l_index_s {
    char            path[MAX_PATH];
    uint32_t        track_count;
    bgm_g1l_entry_t entries[BGM_MAX_TRACKS];
} bgm_g1l_index_t;

typedef struct bgm_deck_s {
    CRITICAL_SECTION ring_cs;
    int              cs_ready;

    int              track_id;
    int              is_override;
    int              loop_enabled;
    int              src_sr;
    int              out_sr;
    int64_t          total_src_samples;
    int64_t          loop_start_sample;
    int64_t          loop_end_sample;
    int64_t          init_start_sample;
    float            track_vol;
    float            pitch_oct;
    char             source_path[MAX_PATH];
    uint64_t         kovs_base_off;
    uint32_t         kovs_ogg_size;

    HANDLE           thread;
    HANDLE           ev_space;
    HANDLE           ev_stop;
    volatile LONG    run;
    volatile LONG    dec_eof;
    volatile LONG    dec_ready;

    float           *ring;
    size_t           ring_cap_frames;
    size_t           ring_r;
    size_t           ring_w;
    size_t           ring_count;

    volatile LONG    active;
    volatile LONG    stopping;
    volatile LONG    finished;
    float            fade_cur;
    float            fade_target;
    float            fade_step;
    int64_t          played_out_frames;
    int64_t          cur_src_sample_est;
} bgm_deck_t;

typedef struct bgm_state_s {
    CRITICAL_SECTION ctrl_cs;
    CRITICAL_SECTION mix_cs;
    CRITICAL_SECTION gain_cs;
    int              cs_ready;
    int              installed;
    bgm_g1l_index_t  g1l;
    char             override_dir[MAX_PATH];

    bgm_deck_t      *deck_a;
    bgm_deck_t      *deck_b;
    bgm_deck_t      *graveyard[4];
    int              graveyard_n;

    float            bus_mult_cur;
    float            bus_mult_target;
    float            bus_mult_step;
    float            slider_gain_cur;
    float            voice_duck_cur;
    int              last_mix_sr;

    int              saved_valid;
    int              saved_track_id;
    int64_t          saved_sample_pos;
    int              saved_loop;
    float            saved_vol;
    float            saved_pitch;
    int              pending_resume_exact;
    volatile LONG    loop_wraps;
} bgm_state_t;

static bgm_state_t g_bgm;

/* Extern linkage for asm stubs */
uintptr_t         g_aud_bgm_str_driver           __asm__("_g_aud_bgm_str_driver")           = 0;
volatile uint32_t g_aud_bgm_status_mask          __asm__("_g_aud_bgm_status_mask")          = 0;
void             *g_aud_bgm_tramp_load_link      __asm__("_g_aud_bgm_tramp_load_link")      = NULL;
void             *g_aud_bgm_tramp_release        __asm__("_g_aud_bgm_tramp_release")        = NULL;
void             *g_aud_bgm_tramp_tick           __asm__("_g_aud_bgm_tramp_tick")           = NULL;
void             *g_aud_bgm_tramp_stop           __asm__("_g_aud_bgm_tramp_stop")           = NULL;
void             *g_aud_bgm_tramp_wait_idle      __asm__("_g_aud_bgm_tramp_wait_idle")      = NULL;
void             *g_aud_bgm_tramp_suspend        __asm__("_g_aud_bgm_tramp_suspend")        = NULL;
void             *g_aud_bgm_tramp_resume         __asm__("_g_aud_bgm_tramp_resume")         = NULL;
void             *g_aud_bgm_tramp_pause_io       __asm__("_g_aud_bgm_tramp_pause_io")       = NULL;
void             *g_aud_bgm_tramp_get_status     __asm__("_g_aud_bgm_tramp_get_status")     = NULL;
void             *g_aud_bgm_tramp_set_mastervol  __asm__("_g_aud_bgm_tramp_set_mastervol")  = NULL;
void             *g_aud_bgm_tramp_apply_bus_gain __asm__("_g_aud_bgm_tramp_apply_bus_gain") = NULL;

/* ---- File & _L1G Helpers ---- */
static int file_exists_readable(const char *path)
{
    if (!path || !path[0]) return 0;
    DWORD attr = GetFileAttributesA(path);
    return (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY));
}

static int dir_exists(const char *path)
{
    if (!path || !path[0]) return 0;
    DWORD attr = GetFileAttributesA(path);
    return (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

static void resolve_bgm_override_dir(char *out, size_t cap)
{
    const char *cfg = g_cfg_override_dir;
    if (!cfg || !cfg[0]) {
        _snprintf(out, cap, "%s\\bgm_overrides", g_sm5_mod_dir);
    } else if ((cfg[0] && cfg[1] == ':') || (cfg[0] == '\\' && cfg[1] == '\\')) {
        lstrcpynA(out, cfg, (int)cap);
    } else {
        _snprintf(out, cap, "%s\\%s", g_sm5_mod_dir, cfg);
        out[cap - 1] = '\0';
        if (!dir_exists(out)) {
            char legacy[MAX_PATH];
            _snprintf(legacy, sizeof(legacy), "%s\\_mediamod\\%s", g_sm5_game_dir, cfg);
            legacy[sizeof(legacy) - 1] = '\0';
            if (dir_exists(legacy))
                lstrcpynA(out, legacy, (int)cap);
        }
    }
    out[cap - 1] = '\0';
}

static int bgm_g1l_load(bgm_g1l_index_t *idx, const char *path)
{
    memset(idx, 0, sizeof(*idx));
    if (!path || !path[0]) return 0;

    HANDLE hf = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        SM5_LOGW("bgm", "Failed to open g1l '%s' (err=%lu)", path, (unsigned long)GetLastError());
        return 0;
    }

    uint8_t hdr[24];
    DWORD got = 0;
    if (!ReadFile(hf, hdr, sizeof(hdr), &got, NULL) || got != sizeof(hdr) ||
        memcmp(hdr, "_L1G", 4) != 0) {
        CloseHandle(hf);
        SM5_LOGE("bgm", "Invalid _L1G header in '%s'", path);
        return 0;
    }

    uint32_t hdr_sz = 0, cnt = 0;
    memcpy(&hdr_sz, hdr + 12, 4);
    memcpy(&cnt,    hdr + 20, 4);
    if (cnt == 0u || cnt > BGM_MAX_TRACKS || hdr_sz < 24u + cnt * 4u) {
        CloseHandle(hf);
        SM5_LOGE("bgm", "Unsupported _L1G cnt=%u hdr_sz=%u in '%s'",
                 (unsigned)cnt, (unsigned)hdr_sz, path);
        return 0;
    }

    uint32_t offs[BGM_MAX_TRACKS];
    if (!ReadFile(hf, offs, cnt * 4u, &got, NULL) || got != cnt * 4u) {
        CloseHandle(hf);
        return 0;
    }

    lstrcpynA(idx->path, path, MAX_PATH);
    idx->track_count = cnt;

    uint32_t valid_cnt = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)offs[i];
        if (!SetFilePointerEx(hf, li, NULL, FILE_BEGIN)) continue;

        uint8_t kh[32];
        if (!ReadFile(hf, kh, sizeof(kh), &got, NULL) || got != sizeof(kh)) continue;
        if (memcmp(kh, "KOVS", 4) != 0) continue;

        uint32_t ogg_sz = 0, loop_s = 0;
        memcpy(&ogg_sz, kh + 4, 4);
        memcpy(&loop_s, kh + 8, 4);
        if (ogg_sz < 64u) continue;

        idx->entries[i].kovs_off   = (uint64_t)offs[i];
        idx->entries[i].ogg_size   = ogg_sz;
        idx->entries[i].loop_start = loop_s;
        idx->entries[i].valid      = 1;
        valid_cnt++;
    }

    CloseHandle(hf);
    SM5_LOGI("bgm", "Indexed '%s' (%u/%u valid KOVS tracks)",
             idx->path, (unsigned)valid_cnt, (unsigned)cnt);
    return (valid_cnt > 0u);
}

static const char *detect_active_g1l_path(void)
{
    static char s_fallback_g1l[MAX_PATH];
    if (g_va.audio.va_bgm_path_push_imm) {
        const uint8_t op = *(const uint8_t *)(g_va.audio.va_bgm_path_push_imm - 1u);
        if (op == 0x68u) {
            const char *p = *(const char * const *)g_va.audio.va_bgm_path_push_imm;
            if (sm5_is_readable(p, 4u) && file_exists_readable(p))
                return p;
        }
    }
    if (g_sm5_game_dir[0]) {
        _snprintf(s_fallback_g1l, sizeof(s_fallback_g1l), "%s\\bgm\\BGMLink.g1l", g_sm5_game_dir);
        s_fallback_g1l[sizeof(s_fallback_g1l) - 1] = '\0';
        if (file_exists_readable(s_fallback_g1l))
            return s_fallback_g1l;
    }
    if (file_exists_readable(".\\bgm\\BGMLink.g1l")) return ".\\bgm\\BGMLink.g1l";
    return s_fallback_g1l[0] ? s_fallback_g1l : "bgm\\BGMLink.g1l";
}

static int find_loose_bgm_override(int track_id, char *out_path, size_t cap)
{
    static const char *const k_exts[] = { "flac", "wav", "opus", "ogg", "mp3", "m4a", "mka" };
    if (track_id < 0 || !g_bgm.override_dir[0]) return 0;

    for (size_t e = 0; e < SM5_ARRAY_LEN(k_exts); e++) {
        _snprintf(out_path, cap, "%s\\bgm%02d.%s", g_bgm.override_dir, track_id, k_exts[e]);
        out_path[cap - 1] = '\0';
        if (file_exists_readable(out_path)) return 1;

        _snprintf(out_path, cap, "%s\\bgm%03d.%s", g_bgm.override_dir, track_id, k_exts[e]);
        out_path[cap - 1] = '\0';
        if (file_exists_readable(out_path)) return 1;
    }
    return 0;
}

/* ---- Streaming BGM Deck ---- */
static int deck_push_pcm(bgm_deck_t *d, const float *stereo_pcm, size_t frames)
{
    size_t pushed = 0;
    while (pushed < frames) {
        if (!InterlockedCompareExchange(&d->run, 0, 0)) return 0;

        EnterCriticalSection(&d->ring_cs);
        if (d->ring && d->ring_cap_frames > d->ring_count) {
            size_t space = d->ring_cap_frames - d->ring_count;
            size_t take  = (frames - pushed < space) ? (frames - pushed) : space;
            size_t first = d->ring_cap_frames - d->ring_w;
            if (first > take) first = take;
            memcpy(d->ring + d->ring_w * 2u, stereo_pcm + pushed * 2u, first * 2u * sizeof(float));
            if (take > first)
                memcpy(d->ring, stereo_pcm + (pushed + first) * 2u, (take - first) * 2u * sizeof(float));
            d->ring_w = (d->ring_w + take) % d->ring_cap_frames;
            d->ring_count += take;
            pushed += take;
        }
        LeaveCriticalSection(&d->ring_cs);

        if (pushed < frames) {
            HANDLE waits[2] = { d->ev_stop, d->ev_space };
            if (WaitForMultipleObjects(2, waits, FALSE, 15u) == WAIT_OBJECT_0) return 0;
        }
    }
    return 1;
}

static DWORD WINAPI bgm_deck_decode_thread(LPVOID arg)
{
    bgm_deck_t *d = (bgm_deck_t *)arg;
    const sm5_codecs_api_t *api = sm5_codecs_get();
    sm5_bgmdec_t *dec = NULL;
    sm5_bgmdec_info_t info;
    float pcm_buf[BGM_DEC_CHUNK * 2u];

    if (!api) goto cleanup;

    char utf8_src[MAX_PATH * 3];
    if (!sm5_ansi_to_utf8(d->source_path, utf8_src, sizeof(utf8_src))) {
        SM5_LOGW("bgm", "UTF-8 path conversion failed for track=%d (%s)", d->track_id, d->source_path);
        goto cleanup;
    }

    memset(&info, 0, sizeof(info));
    if (!d->is_override) {
        dec = api->bgmdec_open_kovs(utf8_src, d->kovs_base_off, d->kovs_ogg_size,
                                    d->out_sr, d->pitch_oct, &info);
    } else {
        dec = api->bgmdec_open_file(utf8_src, d->out_sr, d->pitch_oct, &info);
    }
    if (!dec) {
        SM5_LOGW("bgm", "Codec open failed for track=%d (%s)", d->track_id, d->source_path);
        goto cleanup;
    }

    d->src_sr            = (info.src_sample_rate > 0) ? info.src_sample_rate : 48000;
    d->total_src_samples = info.total_src_samples;

    if (d->is_override && info.has_tag_loop) {
        d->loop_start_sample = info.tag_loop_start;
        d->loop_end_sample   = info.tag_loop_end;
    }

    if (d->loop_start_sample < 0) d->loop_start_sample = 0;
    if (d->total_src_samples > 0 && d->loop_start_sample >= d->total_src_samples)
        d->loop_start_sample = 0;
    if (d->loop_end_sample > 0 && d->loop_end_sample <= d->loop_start_sample)
        d->loop_end_sample = 0;

    if (d->init_start_sample > 0) {
        int64_t tgt = d->init_start_sample;
        if (d->total_src_samples > 0 && tgt >= d->total_src_samples)
            tgt = d->loop_enabled ? d->loop_start_sample : 0;
        if (tgt > 0)
            api->bgmdec_seek_sample(dec, tgt);
    }

    SM5_LOGD("bgm", "Deck ready track=%d (%s, %s %dHz->%dHz, loop=%d lstart=%lld lend=%lld)",
             d->track_id, d->is_override ? "OVR" : "KOVS", info.codec_name,
             d->src_sr, d->out_sr, d->loop_enabled,
             (long long)d->loop_start_sample, (long long)d->loop_end_sample);

    InterlockedExchange(&d->dec_ready, 1);

    while (InterlockedCompareExchange(&d->run, 0, 0)) {
        int did_loop = 0;
        int got = api->bgmdec_read_stereo_f32(dec, pcm_buf, BGM_DEC_CHUNK,
                                              d->loop_enabled,
                                              d->loop_start_sample,
                                              d->loop_end_sample,
                                              &did_loop);
        if (did_loop) InterlockedIncrement(&g_bgm.loop_wraps);
        if (got <= 0) break;
        if (!deck_push_pcm(d, pcm_buf, (size_t)got)) break;
    }

cleanup:
    InterlockedExchange(&d->dec_eof, 1);
    InterlockedExchange(&d->dec_ready, 1);
    if (dec && api) api->bgmdec_close(dec);
    return 0;
}

static void bgm_deck_destroy(bgm_deck_t *d)
{
    if (!d) return;
    InterlockedExchange(&d->active, 0);
    InterlockedExchange(&d->run, 0);
    if (d->ev_stop)  SetEvent(d->ev_stop);
    if (d->ev_space) SetEvent(d->ev_space);
    if (d->thread) {
        WaitForSingleObject(d->thread, 3000u);
        CloseHandle(d->thread);
        d->thread = NULL;
    }
    if (d->ev_stop)  CloseHandle(d->ev_stop);
    if (d->ev_space) CloseHandle(d->ev_space);
    if (d->ring)     free(d->ring);
    if (d->cs_ready) DeleteCriticalSection(&d->ring_cs);
    free(d);
}

static bgm_deck_t *bgm_deck_create(int track_id, int loop_enabled, float track_vol,
                                   float pitch_oct, uint32_t fade_in_ms,
                                   int64_t start_sample, int out_sr)
{
    char ovr_path[MAX_PATH];
    int is_ovr = find_loose_bgm_override(track_id, ovr_path, sizeof(ovr_path));
    if (!is_ovr) {
        if (track_id < 0 || (uint32_t)track_id >= g_bgm.g1l.track_count ||
            !g_bgm.g1l.entries[track_id].valid) {
            SM5_LOGW("bgm", "Track %d unavailable (cnt=%u)", track_id, (unsigned)g_bgm.g1l.track_count);
            return NULL;
        }
    }

    bgm_deck_t *d = (bgm_deck_t *)calloc(1, sizeof(bgm_deck_t));
    if (!d) return NULL;

    InitializeCriticalSection(&d->ring_cs);
    d->cs_ready          = 1;
    d->track_id          = track_id;
    d->is_override       = is_ovr;
    d->loop_enabled      = loop_enabled ? 1 : 0;
    d->src_sr            = 48000;
    d->out_sr            = (out_sr > 8000) ? out_sr : 48000;
    d->track_vol         = (track_vol >= 0.0f && track_vol <= 2.0f) ? track_vol : aud_vol_read_bgm_base_gain();
    d->pitch_oct         = (pitch_oct >= -2.0f && pitch_oct <= 1.0f) ? pitch_oct : 0.0f;
    d->init_start_sample = (start_sample > 0) ? start_sample : 0;
    d->cur_src_sample_est = d->init_start_sample;

    if (is_ovr) {
        lstrcpynA(d->source_path, ovr_path, MAX_PATH);
    } else {
        lstrcpynA(d->source_path, g_bgm.g1l.path, MAX_PATH);
        d->kovs_base_off     = g_bgm.g1l.entries[track_id].kovs_off + 32ull;
        d->kovs_ogg_size     = g_bgm.g1l.entries[track_id].ogg_size;
        d->loop_start_sample = (int64_t)g_bgm.g1l.entries[track_id].loop_start;
    }

    d->ring_cap_frames = (size_t)d->out_sr * BGM_RING_SECONDS;
    d->ring     = (float *)malloc(d->ring_cap_frames * 2u * sizeof(float));
    d->ev_space = CreateEventW(NULL, FALSE, FALSE, NULL);
    d->ev_stop  = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!d->ring || !d->ev_space || !d->ev_stop) {
        bgm_deck_destroy(d);
        return NULL;
    }

    if (fade_in_ms > 0u) {
        d->fade_cur    = 0.0f;
        d->fade_target = 1.0f;
        d->fade_step   = (float)(1.0 / ((double)fade_in_ms * 0.001 * (double)d->out_sr));
    } else {
        d->fade_cur    = 1.0f;
        d->fade_target = 1.0f;
        d->fade_step   = 0.0f;
    }

    InterlockedExchange(&d->run, 1);
    InterlockedExchange(&d->active, 1);
    d->thread = CreateThread(NULL, 0, bgm_deck_decode_thread, d, 0, NULL);
    if (!d->thread) {
        bgm_deck_destroy(d);
        return NULL;
    }
    return d;
}

static void bgm_deck_begin_fade_out(bgm_deck_t *d, uint32_t fade_ms)
{
    if (!d) return;
    if (fade_ms < BGM_MICRO_FADE_MS) fade_ms = BGM_MICRO_FADE_MS;
    EnterCriticalSection(&d->ring_cs);
    d->fade_target = 0.0f;
    d->fade_step   = (float)(-1.0 / ((double)fade_ms * 0.001 * (double)d->out_sr));
    InterlockedExchange(&d->stopping, 1);
    LeaveCriticalSection(&d->ring_cs);
}

/* ---- Real-Time Dual-Deck Mixer Callback ---- */
static void bgm_update_status_mask_locked(void)
{
    bgm_deck_t *a = g_bgm.deck_a;
    if (a && InterlockedCompareExchange(&a->active, 0, 0) &&
        !InterlockedCompareExchange(&a->finished, 0, 0)) {
        uint32_t m = 1u;
        if (a->loop_enabled) m |= 4u;
        g_aud_bgm_status_mask = m;
    } else {
        g_aud_bgm_status_mask = 0u;
    }
}

static void bgm_mix_one_deck(bgm_deck_t *d, float *mix_lr, size_t n_frames,
                             const float *master_gains, int is_primary)
{
    float tmp[BGM_MIX_CHUNK * 2u];
    if (!d || !InterlockedCompareExchange(&d->active, 0, 0) ||
        InterlockedCompareExchange(&d->finished, 0, 0))
        return;

    size_t done = 0;
    while (done < n_frames) {
        size_t chunk = n_frames - done;
        if (chunk > BGM_MIX_CHUNK) chunk = BGM_MIX_CHUNK;

        size_t avail = 0;
        int eof_empty = 0;
        float f_cur, f_tgt, f_step;
        int stopping;

        EnterCriticalSection(&d->ring_cs);
        f_cur    = d->fade_cur;
        f_tgt    = d->fade_target;
        f_step   = d->fade_step;
        stopping = (int)InterlockedCompareExchange(&d->stopping, 0, 0);

        if (d->ring && d->ring_count > 0) {
            avail = (d->ring_count < chunk) ? d->ring_count : chunk;
            size_t first = d->ring_cap_frames - d->ring_r;
            if (first > avail) first = avail;
            memcpy(tmp, d->ring + d->ring_r * 2u, first * 2u * sizeof(float));
            if (avail > first)
                memcpy(tmp + first * 2u, d->ring, (avail - first) * 2u * sizeof(float));
            d->ring_r = (d->ring_r + avail) % d->ring_cap_frames;
            d->ring_count -= avail;
        }
        eof_empty = (InterlockedCompareExchange(&d->dec_eof, 0, 0) && d->ring_count == 0);
        LeaveCriticalSection(&d->ring_cs);

        if (avail > 0 && d->ev_space) SetEvent(d->ev_space);

        float tv = d->track_vol;
        int hit_zero = 0;

        for (size_t i = 0; i < avail; i++) {
            if (f_step > 0.0f) {
                f_cur += f_step;
                if (f_cur >= f_tgt) { f_cur = f_tgt; f_step = 0.0f; }
            } else if (f_step < 0.0f) {
                f_cur += f_step;
                if (f_cur <= f_tgt) { f_cur = f_tgt; f_step = 0.0f; }
            }
            float eff = master_gains[done + i] * tv * (f_cur * f_cur);
            mix_lr[(done + i) * 2u + 0u] += tmp[i * 2u + 0u] * eff;
            mix_lr[(done + i) * 2u + 1u] += tmp[i * 2u + 1u] * eff;
            if (stopping && f_cur <= 1e-5f) { hit_zero = 1; break; }
        }

        if (stopping && avail < chunk && !hit_zero) {
            size_t rem = chunk - avail;
            if (f_step < 0.0f) {
                f_cur += f_step * (float)rem;
                if (f_cur <= 1e-5f) { f_cur = 0.0f; f_step = 0.0f; hit_zero = 1; }
            } else if (f_cur <= 1e-5f) {
                hit_zero = 1;
            }
        }

        EnterCriticalSection(&d->ring_cs);
        d->fade_cur  = f_cur;
        d->fade_step = f_step;
        LeaveCriticalSection(&d->ring_cs);

        d->played_out_frames += (int64_t)avail;
        if (avail > 0 && d->out_sr > 0) {
            int64_t src_adv = (d->src_sr == d->out_sr)
                                  ? (int64_t)avail
                                  : (int64_t)(((int64_t)avail * (int64_t)d->src_sr) / (int64_t)d->out_sr);
            d->cur_src_sample_est += src_adv;
            if (d->loop_enabled) {
                int64_t end_s = (d->loop_end_sample > d->loop_start_sample)
                                    ? d->loop_end_sample
                                    : d->total_src_samples;
                if (end_s > d->loop_start_sample && d->cur_src_sample_est >= end_s) {
                    int64_t span = end_s - d->loop_start_sample;
                    d->cur_src_sample_est = d->loop_start_sample +
                                            ((d->cur_src_sample_est - d->loop_start_sample) % span);
                }
            }
        }

        if (hit_zero || (eof_empty && avail == 0)) {
            InterlockedExchange(&d->finished, 1);
            InterlockedExchange(&d->active, 0);
            if (is_primary) g_aud_bgm_status_mask = 0u;
            break;
        }

        done += chunk;
        if (avail < chunk) break;
    }
}

static void bgm_audio_mix_callback(float *mix_lr, size_t n_frames, int mix_sr, void *user_ctx)
{
    float master_gains[BGM_MIX_CHUNK];
    (void)user_ctx;
    if (n_frames == 0) return;
    if (mix_sr < 8000) mix_sr = 48000;

    uint32_t slider = aud_vol_read_bgm_slider();
    double   cap    = aud_vol_read_master_cap();
    float    target_slider = (slider == 0u) ? 0.0f : (float)(((double)slider / 15.0) * cap);
    /* Cache transcendental gains/smoothing constants across 10ms callbacks (P2-B4-L1) */
    static float s_cached_trim_db   = -9999.0f;
    static float s_cached_trim_lin  = 1.0f;
    static float s_cached_duck_db   = -9999.0f;
    static float s_cached_duck_lin  = 1.0f;
    static int   s_cached_sr        = 0;
    static float s_cached_sl_alpha  = 0.0f;
    static float s_cached_duck_att  = 0.0f;
    static float s_cached_duck_rel  = 0.0f;

    float cfg_trim = g_cfg_gain_trim_db;
    if (cfg_trim != s_cached_trim_db) {
        s_cached_trim_db  = cfg_trim;
        s_cached_trim_lin = (cfg_trim != 0.0f) ? (float)pow(10.0, (double)cfg_trim / 20.0) : 1.0f;
    }
    float trim_lin = s_cached_trim_lin;

    float voice_duck_tgt = 1.0f;
    float cfg_duck = g_cfg_voice_duck_db;
    if (cfg_duck < -0.05f && aud_vol_is_voice_playing()) {
        if (g_bgm.bus_mult_target >= 0.95f) {
            if (cfg_duck != s_cached_duck_db) {
                s_cached_duck_db  = cfg_duck;
                s_cached_duck_lin = (float)pow(10.0, (double)cfg_duck / 20.0);
            }
            voice_duck_tgt = s_cached_duck_lin;
        }
    }

    if (mix_sr != s_cached_sr) {
        s_cached_sr       = mix_sr;
        s_cached_sl_alpha = (float)(1.0 - exp(-1.0 / (0.008 * (double)mix_sr)));
        s_cached_duck_att = (float)(1.0 - exp(-1.0 / (0.080 * (double)mix_sr)));
        s_cached_duck_rel = (float)(1.0 - exp(-1.0 / (0.350 * (double)mix_sr)));
    }
    float slider_alpha = s_cached_sl_alpha;
    float duck_att     = s_cached_duck_att;
    float duck_rel     = s_cached_duck_rel;

    EnterCriticalSection(&g_bgm.mix_cs);
    EnterCriticalSection(&g_bgm.gain_cs);
    bgm_deck_t *da = g_bgm.deck_a;
    bgm_deck_t *db = g_bgm.deck_b;
    float bm_cur   = g_bgm.bus_mult_cur;
    float bm_tgt   = g_bgm.bus_mult_target;
    float bm_step  = g_bgm.bus_mult_step;
    float sg_cur   = g_bgm.slider_gain_cur;
    float vd_cur   = g_bgm.voice_duck_cur;
    LeaveCriticalSection(&g_bgm.gain_cs);

    size_t done = 0;
    while (done < n_frames) {
        size_t chunk = n_frames - done;
        if (chunk > BGM_MIX_CHUNK) chunk = BGM_MIX_CHUNK;

        for (size_t i = 0; i < chunk; i++) {
            sg_cur += slider_alpha * (target_slider - sg_cur);
            if (bm_step > 0.0f) {
                bm_cur += bm_step;
                if (bm_cur >= bm_tgt) { bm_cur = bm_tgt; bm_step = 0.0f; }
            } else if (bm_step < 0.0f) {
                bm_cur += bm_step;
                if (bm_cur <= bm_tgt) { bm_cur = bm_tgt; bm_step = 0.0f; }
            } else {
                bm_cur = bm_tgt;
            }
            float vd_a = (voice_duck_tgt < vd_cur) ? duck_att : duck_rel;
            vd_cur += vd_a * (voice_duck_tgt - vd_cur);
            master_gains[i] = sg_cur * bm_cur * vd_cur * trim_lin;
        }

        if (da) bgm_mix_one_deck(da, mix_lr + done * 2u, chunk, master_gains, 1);
        if (db) bgm_mix_one_deck(db, mix_lr + done * 2u, chunk, master_gains, 0);
        done += chunk;
    }

    EnterCriticalSection(&g_bgm.gain_cs);
    g_bgm.bus_mult_cur    = bm_cur;
    g_bgm.bus_mult_step   = bm_step;
    g_bgm.slider_gain_cur = sg_cur;
    g_bgm.voice_duck_cur  = vd_cur;
    g_bgm.last_mix_sr     = mix_sr;
    LeaveCriticalSection(&g_bgm.gain_cs);
    LeaveCriticalSection(&g_bgm.mix_cs);
}

static void bgm_reap_decks_locked(int force_all)
{
    bgm_deck_t *to_free[6];
    int n_free = 0;

    EnterCriticalSection(&g_bgm.mix_cs);
    EnterCriticalSection(&g_bgm.gain_cs);
    if (g_bgm.deck_b && (force_all || InterlockedCompareExchange(&g_bgm.deck_b->finished, 0, 0))) {
        to_free[n_free++] = g_bgm.deck_b;
        g_bgm.deck_b = NULL;
    }
    if (force_all && g_bgm.deck_a) {
        to_free[n_free++] = g_bgm.deck_a;
        g_bgm.deck_a = NULL;
    }
    while (g_bgm.graveyard_n > 0 && n_free < 6)
        to_free[n_free++] = g_bgm.graveyard[--g_bgm.graveyard_n];
    bgm_update_status_mask_locked();
    LeaveCriticalSection(&g_bgm.gain_cs);
    LeaveCriticalSection(&g_bgm.mix_cs);

    if (force_all) aud_out_set_bgm_active(0);
    for (int i = 0; i < n_free; i++)
        bgm_deck_destroy(to_free[i]);
}

static void bgm_retire_deck_to_graveyard_locked(bgm_deck_t *d)
{
    if (!d) return;
    InterlockedExchange(&d->active, 0);
    InterlockedExchange(&d->run, 0);
    if (d->ev_stop) SetEvent(d->ev_stop);
    if (g_bgm.graveyard_n < 4) {
        g_bgm.graveyard[g_bgm.graveyard_n++] = d;
    } else {
        bgm_deck_t *old = g_bgm.graveyard[0];
        memmove(&g_bgm.graveyard[0], &g_bgm.graveyard[1], 3u * sizeof(bgm_deck_t *));
        g_bgm.graveyard[3] = d;
        LeaveCriticalSection(&g_bgm.gain_cs);
        LeaveCriticalSection(&g_bgm.mix_cs);
        bgm_deck_destroy(old);
        EnterCriticalSection(&g_bgm.mix_cs);
        EnterCriticalSection(&g_bgm.gain_cs);
    }
}

static void bgm_set_bus_mult_ramp(float target_mult, uint32_t fade_ms)
{
    if (!(target_mult >= 0.0f && target_mult <= 1.5f)) target_mult = 1.0f;
    if (fade_ms > 30000u) fade_ms = 30000u;

    EnterCriticalSection(&g_bgm.gain_cs);
    int sr = (g_bgm.last_mix_sr > 8000) ? g_bgm.last_mix_sr : aud_out_get_mix_sample_rate();
    g_bgm.bus_mult_target = target_mult;
    if (fade_ms <= 1u) {
        g_bgm.bus_mult_cur  = target_mult;
        g_bgm.bus_mult_step = 0.0f;
    } else {
        double samples = (double)fade_ms * 0.001 * (double)sr;
        g_bgm.bus_mult_step = (samples >= 1.0)
                                  ? (float)((target_mult - g_bgm.bus_mult_cur) / samples)
                                  : 0.0f;
    }
    LeaveCriticalSection(&g_bgm.gain_cs);
}

static void bgm_refresh_str_driver_ptr(uint8_t *p_bgm)
{
    if (!sm5_is_valid_ptr(p_bgm)) return;
    uint8_t *p_player = *(uint8_t **)(p_bgm + SM5_OFF_BGM_STREAM_PLAYER);
    if (!sm5_is_valid_ptr(p_player)) return;
    uintptr_t drv = *(uintptr_t *)(p_player + 0x0Cu);
    if (drv) g_aud_bgm_str_driver = drv;
}

static void bgm_ensure_g1l_indexed(uint8_t *p_bgm)
{
    bgm_refresh_str_driver_ptr(p_bgm);
    if (g_bgm.g1l.track_count == 0u) {
        const char *path = detect_active_g1l_path();
        bgm_g1l_load(&g_bgm.g1l, path);
    }
}

static void bgm_reset_mgr_slots(uint8_t *p_bgm)
{
    float base_vol = aud_vol_read_bgm_base_gain();
    *(int32_t  *)(p_bgm + SM5_OFF_BGM_PLAYING_ID)  = -1;
    *(int32_t  *)(p_bgm + SM5_OFF_BGM_CUR_ID)      = -1;
    *(float    *)(p_bgm + SM5_OFF_BGM_CUR_VOL)     = base_vol;
    *(float    *)(p_bgm + SM5_OFF_BGM_CUR_PITCH)   = 0.0f;
    *(uint32_t *)(p_bgm + SM5_OFF_BGM_CUR_FADE_IN) = 0u;
    *(uint8_t  *)(p_bgm + SM5_OFF_BGM_CUR_FLAGS)   = 0u;
    *(int32_t  *)(p_bgm + SM5_OFF_BGM_PEND_ID)     = -1;
    *(float    *)(p_bgm + SM5_OFF_BGM_PEND_VOL)    = base_vol;
    *(float    *)(p_bgm + SM5_OFF_BGM_PEND_PITCH)  = 0.0f;
    *(uint32_t *)(p_bgm + SM5_OFF_BGM_PEND_FADE_IN)= 0u;
    *(uint8_t  *)(p_bgm + SM5_OFF_BGM_PEND_FLAGS)  = 0u;
    *(int32_t  *)(p_bgm + SM5_OFF_BGM_SAVED_ID)    = -1;
    *(float    *)(p_bgm + SM5_OFF_BGM_SAVED_VOL)   = base_vol;
    *(float    *)(p_bgm + SM5_OFF_BGM_SAVED_PITCH) = 0.0f;
    *(uint8_t  *)(p_bgm + SM5_OFF_BGM_SAVED_FLAGS) = 0u;
    *(uint32_t *)(p_bgm + SM5_OFF_BGM_SAVED_POS)   = 0u;
}

/* ---- C Hook Callbacks ---- */
void __cdecl __attribute__((used, noinline)) aud_bgm_c_after_load_link(uint8_t *p_bgm)
    __asm__("_aud_bgm_c_after_load_link");
void __cdecl __attribute__((used, noinline)) aud_bgm_c_after_load_link(uint8_t *p_bgm)
{
    if (!g_bgm.cs_ready || !sm5_is_valid_ptr(p_bgm)) return;
    EnterCriticalSection(&g_bgm.ctrl_cs);
    g_bgm.g1l.track_count = 0u;
    bgm_ensure_g1l_indexed(p_bgm);
    SM5_LOGI("bgm", "LoadLink hooked (p_bgm=%p str_driver=0x%08X tracks=%u)",
             (void *)p_bgm, (unsigned)g_aud_bgm_str_driver, (unsigned)g_bgm.g1l.track_count);
    LeaveCriticalSection(&g_bgm.ctrl_cs);
}

void __cdecl __attribute__((used, noinline)) aud_bgm_c_before_release(uint8_t *p_bgm)
    __asm__("_aud_bgm_c_before_release");
void __cdecl __attribute__((used, noinline)) aud_bgm_c_before_release(uint8_t *p_bgm)
{
    (void)p_bgm;
    if (!g_bgm.cs_ready) return;
    EnterCriticalSection(&g_bgm.ctrl_cs);
    bgm_reap_decks_locked(1);
    g_aud_bgm_str_driver  = 0;
    g_aud_bgm_status_mask = 0;
    SM5_LOGD("bgm", "Release stopped all decks");
    LeaveCriticalSection(&g_bgm.ctrl_cs);
}

uint32_t __cdecl __attribute__((used, noinline)) aud_bgm_c_stop_and_reset(uint32_t fade_ms, uint8_t *p_bgm)
    __asm__("_aud_bgm_c_stop_and_reset");
uint32_t __cdecl __attribute__((used, noinline)) aud_bgm_c_stop_and_reset(uint32_t fade_ms, uint8_t *p_bgm)
{
    if (!g_bgm.cs_ready || !sm5_is_valid_ptr(p_bgm)) return 0u;
    EnterCriticalSection(&g_bgm.ctrl_cs);
    bgm_ensure_g1l_indexed(p_bgm);

    EnterCriticalSection(&g_bgm.mix_cs);
    EnterCriticalSection(&g_bgm.gain_cs);
    bgm_deck_t *da = g_bgm.deck_a;
    if (da) {
        if (fade_ms == 0u) {
            if (g_bgm.deck_b) bgm_retire_deck_to_graveyard_locked(g_bgm.deck_b);
            g_bgm.deck_b = da;
            g_bgm.deck_a = NULL;
            bgm_deck_begin_fade_out(da, BGM_MICRO_FADE_MS);
            g_aud_bgm_status_mask = 0u;
        } else {
            if (fade_ms > 30000u) fade_ms = 30000u;
            bgm_deck_begin_fade_out(da, fade_ms);
        }
    } else {
        g_aud_bgm_status_mask = 0u;
    }
    LeaveCriticalSection(&g_bgm.gain_cs);
    LeaveCriticalSection(&g_bgm.mix_cs);

    bgm_reset_mgr_slots(p_bgm);
    g_bgm.saved_valid = 0;
    g_bgm.pending_resume_exact = 0;
    LeaveCriticalSection(&g_bgm.ctrl_cs);
    return 0u;
}

uint32_t __cdecl __attribute__((used, noinline)) aud_bgm_c_tick(uint8_t *p_bgm)
    __asm__("_aud_bgm_c_tick");
uint32_t __cdecl __attribute__((used, noinline)) aud_bgm_c_tick(uint8_t *p_bgm)
{
    if (!g_bgm.cs_ready || !sm5_is_valid_ptr(p_bgm)) return 0u;

    EnterCriticalSection(&g_bgm.ctrl_cs);
    bgm_ensure_g1l_indexed(p_bgm);
    bgm_reap_decks_locked(0);

    uint32_t max_tracks = (g_bgm.g1l.track_count > 0u) ? g_bgm.g1l.track_count : 40u;
    uint32_t pend_id    = *(const uint32_t *)(p_bgm + SM5_OFF_BGM_PEND_ID);
    int32_t  cur_id     = *(const int32_t  *)(p_bgm + SM5_OFF_BGM_CUR_ID);

    int deck_a_running = 0, deck_a_fading_out = 0;
    EnterCriticalSection(&g_bgm.gain_cs);
    if (g_bgm.deck_a && InterlockedCompareExchange(&g_bgm.deck_a->active, 0, 0) &&
        !InterlockedCompareExchange(&g_bgm.deck_a->finished, 0, 0)) {
        deck_a_running    = 1;
        deck_a_fading_out = (int)InterlockedCompareExchange(&g_bgm.deck_a->stopping, 0, 0);
    }
    LeaveCriticalSection(&g_bgm.gain_cs);

    int can_start = (!deck_a_running) || (deck_a_fading_out && g_cfg_crossfade_ms > 0);
    if (pend_id < max_tracks && (int32_t)pend_id != cur_id && can_start) {
        float    p_vol     = *(const float    *)(p_bgm + SM5_OFF_BGM_PEND_VOL);
        float    p_pitch   = *(const float    *)(p_bgm + SM5_OFF_BGM_PEND_PITCH);
        uint32_t p_fade_in = *(const uint32_t *)(p_bgm + SM5_OFF_BGM_PEND_FADE_IN);
        uint8_t  p_flags   = *(const uint8_t  *)(p_bgm + SM5_OFF_BGM_PEND_FLAGS);
        uint32_t p_pos_raw = *(const uint32_t *)(p_bgm + SM5_OFF_BGM_PEND_POS);
        int      loop_en   = (p_flags & 1u) != 0u;

        int64_t start_sample = 0;
        if (g_bgm.pending_resume_exact && (p_flags & 8u) != 0u && g_bgm.saved_track_id == (int)pend_id) {
            start_sample = g_bgm.saved_sample_pos;
            g_bgm.pending_resume_exact = 0;
        } else if ((p_flags & 8u) != 0u) {
            float norm = 0.0f;
            memcpy(&norm, &p_pos_raw, sizeof(norm));
            if (norm > 0.0f && norm < 1.0f) start_sample = (int64_t)(norm * 48000.0f * 180.0f);
        } else if ((p_flags & 2u) != 0u && p_pos_raw > 0u) {
            start_sample = (int64_t)p_pos_raw;
        }

        uint32_t eff_fade_in = p_fade_in;
        if (deck_a_fading_out && g_cfg_crossfade_ms > 0 && eff_fade_in < (uint32_t)g_cfg_crossfade_ms)
            eff_fade_in = (uint32_t)g_cfg_crossfade_ms;

        {
            uint32_t sl = aud_vol_read_bgm_slider();
            double cap  = aud_vol_read_master_cap();
            float bm    = aud_vol_read_bgm_bus_multipliers();
            EnterCriticalSection(&g_bgm.gain_cs);
            g_bgm.slider_gain_cur = (sl == 0u) ? 0.0f : (float)(((double)sl / 15.0) * cap);
            g_bgm.bus_mult_cur    = bm;
            g_bgm.bus_mult_target = bm;
            g_bgm.bus_mult_step   = 0.0f;
            if (g_bgm.voice_duck_cur <= 0.01f) g_bgm.voice_duck_cur = 1.0f;
            LeaveCriticalSection(&g_bgm.gain_cs);
        }

        aud_out_set_bgm_active(1);
        int mix_sr = aud_out_get_mix_sample_rate();

        bgm_deck_t *nd = bgm_deck_create((int)pend_id, loop_en, p_vol, p_pitch,
                                         eff_fade_in, start_sample, mix_sr);
        if (nd) {
            EnterCriticalSection(&g_bgm.mix_cs);
            EnterCriticalSection(&g_bgm.gain_cs);
            if (g_bgm.deck_a) {
                if (g_bgm.deck_b) bgm_retire_deck_to_graveyard_locked(g_bgm.deck_b);
                g_bgm.deck_b = g_bgm.deck_a;
                if (!InterlockedCompareExchange(&g_bgm.deck_b->stopping, 0, 0)) {
                    uint32_t xf = (g_cfg_crossfade_ms > 0) ? (uint32_t)g_cfg_crossfade_ms : BGM_MICRO_FADE_MS;
                    bgm_deck_begin_fade_out(g_bgm.deck_b, xf);
                }
            }
            g_bgm.deck_a = nd;
            bgm_update_status_mask_locked();
            LeaveCriticalSection(&g_bgm.gain_cs);
            LeaveCriticalSection(&g_bgm.mix_cs);

            float base_vol = aud_vol_read_bgm_base_gain();
            *(int32_t  *)(p_bgm + SM5_OFF_BGM_PLAYING_ID)  = (int32_t)pend_id;
            *(int32_t  *)(p_bgm + SM5_OFF_BGM_CUR_ID)      = (int32_t)pend_id;
            *(float    *)(p_bgm + SM5_OFF_BGM_CUR_VOL)     = p_vol;
            *(float    *)(p_bgm + SM5_OFF_BGM_CUR_PITCH)   = p_pitch;
            *(uint32_t *)(p_bgm + SM5_OFF_BGM_CUR_FADE_IN) = p_fade_in;
            *(uint8_t  *)(p_bgm + SM5_OFF_BGM_CUR_FLAGS)   = p_flags;
            *(uint32_t *)(p_bgm + SM5_OFF_BGM_CUR_POS)     = p_pos_raw;
            *(DWORD    *)(p_bgm + SM5_OFF_BGM_START_TICK)  = GetTickCount();

            *(int32_t  *)(p_bgm + SM5_OFF_BGM_PEND_ID)     = -1;
            *(float    *)(p_bgm + SM5_OFF_BGM_PEND_VOL)    = base_vol;
            *(float    *)(p_bgm + SM5_OFF_BGM_PEND_PITCH)  = 0.0f;
            *(uint32_t *)(p_bgm + SM5_OFF_BGM_PEND_FADE_IN)= 0u;
            *(uint8_t  *)(p_bgm + SM5_OFF_BGM_PEND_FLAGS)  = 0u;

            SM5_LOGI("bgm", "Play track=%u loop=%d vol=%.3f pitch=%.2f fadeIn=%ums xfade=%d ovr=%d",
                     (unsigned)pend_id, loop_en, (double)p_vol, (double)p_pitch,
                     (unsigned)eff_fade_in, deck_a_fading_out, nd->is_override);
        } else {
            *(int32_t *)(p_bgm + SM5_OFF_BGM_PEND_ID) = -1;
        }
    }

    EnterCriticalSection(&g_bgm.mix_cs);
    EnterCriticalSection(&g_bgm.gain_cs);
    if (g_bgm.deck_a && InterlockedCompareExchange(&g_bgm.deck_a->finished, 0, 0)) {
        bgm_retire_deck_to_graveyard_locked(g_bgm.deck_a);
        g_bgm.deck_a = NULL;
        bgm_update_status_mask_locked();
        LeaveCriticalSection(&g_bgm.gain_cs);
        LeaveCriticalSection(&g_bgm.mix_cs);

        float base_vol = aud_vol_read_bgm_base_gain();
        *(int32_t  *)(p_bgm + SM5_OFF_BGM_CUR_ID)      = -1;
        *(float    *)(p_bgm + SM5_OFF_BGM_CUR_VOL)     = base_vol;
        *(float    *)(p_bgm + SM5_OFF_BGM_CUR_PITCH)   = 0.0f;
        *(uint32_t *)(p_bgm + SM5_OFF_BGM_CUR_FADE_IN) = 0u;
        *(uint8_t  *)(p_bgm + SM5_OFF_BGM_CUR_FLAGS)   = 0u;
        *(int32_t  *)(p_bgm + SM5_OFF_BGM_PLAYING_ID)  = -1;
    } else {
        int cur_mix_sr = aud_out_get_mix_sample_rate();
        int need_resr = (g_bgm.deck_a && !InterlockedCompareExchange(&g_bgm.deck_a->stopping, 0, 0) &&
                         g_bgm.deck_a->out_sr != cur_mix_sr);
        int rs_tid = 0, rs_loop = 0;
        float rs_vol = 0.0f, rs_pitch = 0.0f;
        int64_t rs_pos = 0;
        if (need_resr) {
            rs_tid   = g_bgm.deck_a->track_id;
            rs_loop  = g_bgm.deck_a->loop_enabled;
            rs_vol   = g_bgm.deck_a->track_vol;
            rs_pitch = g_bgm.deck_a->pitch_oct;
            rs_pos   = g_bgm.deck_a->cur_src_sample_est;
        }
        bgm_update_status_mask_locked();
        LeaveCriticalSection(&g_bgm.gain_cs);
        LeaveCriticalSection(&g_bgm.mix_cs);

        if (need_resr) {
            bgm_deck_t *rd = bgm_deck_create(rs_tid, rs_loop, rs_vol, rs_pitch, 50u, rs_pos, cur_mix_sr);
            if (rd) {
                EnterCriticalSection(&g_bgm.mix_cs);
                EnterCriticalSection(&g_bgm.gain_cs);
                if (g_bgm.deck_a) bgm_retire_deck_to_graveyard_locked(g_bgm.deck_a);
                g_bgm.deck_a = rd;
                bgm_update_status_mask_locked();
                LeaveCriticalSection(&g_bgm.gain_cs);
                LeaveCriticalSection(&g_bgm.mix_cs);
                SM5_LOGI("bgm", "Adapted track=%d to new mix rate %dHz @ sample=%lld",
                         rs_tid, cur_mix_sr, (long long)rs_pos);
            }
        }
    }

    uint32_t ret_mask = g_aud_bgm_status_mask;
    LeaveCriticalSection(&g_bgm.ctrl_cs);
    return ret_mask;
}

void __cdecl __attribute__((used, noinline)) aud_bgm_c_wait_idle(uint8_t *p_bgm)
    __asm__("_aud_bgm_c_wait_idle");
void __cdecl __attribute__((used, noinline)) aud_bgm_c_wait_idle(uint8_t *p_bgm)
{
    (void)p_bgm;
    if (!g_bgm.cs_ready) return;
    EnterCriticalSection(&g_bgm.ctrl_cs);
    bgm_reap_decks_locked(1);
    LeaveCriticalSection(&g_bgm.ctrl_cs);
}

void __cdecl __attribute__((used, noinline)) aud_bgm_c_suspend_for_movie(uint8_t *p_bgm)
    __asm__("_aud_bgm_c_suspend_for_movie");
void __cdecl __attribute__((used, noinline)) aud_bgm_c_suspend_for_movie(uint8_t *p_bgm)
{
    if (!g_bgm.cs_ready || !sm5_is_valid_ptr(p_bgm)) return;
    EnterCriticalSection(&g_bgm.ctrl_cs);

    int have_active = 0, tid = -1, loop_en = 0;
    float vol = aud_vol_read_bgm_base_gain(), pitch = 0.0f, norm_pos = 0.0f;
    int64_t sample_pos = 0;

    EnterCriticalSection(&g_bgm.mix_cs);
    EnterCriticalSection(&g_bgm.gain_cs);
    bgm_deck_t *da = g_bgm.deck_a;
    if (da && InterlockedCompareExchange(&da->active, 0, 0) &&
        !InterlockedCompareExchange(&da->finished, 0, 0)) {
        have_active = 1;
        tid         = da->track_id;
        loop_en     = da->loop_enabled;
        vol         = da->track_vol;
        pitch       = da->pitch_oct;
        sample_pos  = da->cur_src_sample_est;
        if (da->total_src_samples > 0 && sample_pos > 0) {
            norm_pos = (float)((double)sample_pos / (double)da->total_src_samples);
            if (norm_pos >= 1.0f) norm_pos = 0.0f;
        }
        if (g_bgm.deck_b) bgm_retire_deck_to_graveyard_locked(g_bgm.deck_b);
        g_bgm.deck_b = da;
        g_bgm.deck_a = NULL;
        bgm_deck_begin_fade_out(da, 200u);
        g_aud_bgm_status_mask = 0u;
    }
    LeaveCriticalSection(&g_bgm.gain_cs);
    LeaveCriticalSection(&g_bgm.mix_cs);

    if (have_active) {
        bgm_reset_mgr_slots(p_bgm);
        *(int32_t *)(p_bgm + SM5_OFF_BGM_SAVED_ID)    = tid;
        *(float   *)(p_bgm + SM5_OFF_BGM_SAVED_VOL)   = vol;
        *(float   *)(p_bgm + SM5_OFF_BGM_SAVED_PITCH) = pitch;
        *(uint8_t *)(p_bgm + SM5_OFF_BGM_SAVED_FLAGS) = (uint8_t)(loop_en ? 1u : 0u);
        *(float   *)(p_bgm + SM5_OFF_BGM_SAVED_POS)   = norm_pos;

        g_bgm.saved_valid      = 1;
        g_bgm.saved_track_id   = tid;
        g_bgm.saved_sample_pos = sample_pos;
        g_bgm.saved_loop       = loop_en;
        g_bgm.saved_vol        = vol;
        g_bgm.saved_pitch      = pitch;
        SM5_LOGD("bgm", "Suspend for movie (saved track=%d sample=%lld, 0ms stall)",
                 tid, (long long)sample_pos);
    }
    LeaveCriticalSection(&g_bgm.ctrl_cs);
}

uint32_t __cdecl __attribute__((used, noinline)) aud_bgm_c_resume_from_movie(uint8_t *p_bgm)
    __asm__("_aud_bgm_c_resume_from_movie");
uint32_t __cdecl __attribute__((used, noinline)) aud_bgm_c_resume_from_movie(uint8_t *p_bgm)
{
    if (!g_bgm.cs_ready || !sm5_is_valid_ptr(p_bgm)) return 0u;
    EnterCriticalSection(&g_bgm.ctrl_cs);

    uint32_t max_tracks = (g_bgm.g1l.track_count > 0u) ? g_bgm.g1l.track_count : 40u;
    uint32_t saved_id   = *(const uint32_t *)(p_bgm + SM5_OFF_BGM_SAVED_ID);
    if (saved_id < max_tracks) {
        float    s_vol   = *(const float    *)(p_bgm + SM5_OFF_BGM_SAVED_VOL);
        float    s_pitch = *(const float    *)(p_bgm + SM5_OFF_BGM_SAVED_PITCH);
        uint8_t  s_flags = *(const uint8_t  *)(p_bgm + SM5_OFF_BGM_SAVED_FLAGS);
        uint32_t s_pos   = *(const uint32_t *)(p_bgm + SM5_OFF_BGM_SAVED_POS);
        float    base_v  = aud_vol_read_bgm_base_gain();

        *(int32_t  *)(p_bgm + SM5_OFF_BGM_PEND_ID)     = (int32_t)saved_id;
        *(float    *)(p_bgm + SM5_OFF_BGM_PEND_VOL)    = s_vol;
        *(float    *)(p_bgm + SM5_OFF_BGM_PEND_PITCH)  = s_pitch;
        *(uint32_t *)(p_bgm + SM5_OFF_BGM_PEND_FADE_IN)= 200u;
        *(uint8_t  *)(p_bgm + SM5_OFF_BGM_PEND_FLAGS)  = (uint8_t)((s_flags & 1u) | 8u);
        *(uint32_t *)(p_bgm + SM5_OFF_BGM_PEND_POS)    = s_pos;

        *(int32_t  *)(p_bgm + SM5_OFF_BGM_SAVED_ID)    = -1;
        *(float    *)(p_bgm + SM5_OFF_BGM_SAVED_VOL)   = base_v;
        *(float    *)(p_bgm + SM5_OFF_BGM_SAVED_PITCH) = 0.0f;
        *(uint8_t  *)(p_bgm + SM5_OFF_BGM_SAVED_FLAGS) = 0u;
        *(uint32_t *)(p_bgm + SM5_OFF_BGM_SAVED_POS)   = 0u;

        if (g_bgm.saved_valid && g_bgm.saved_track_id == (int)saved_id)
            g_bgm.pending_resume_exact = 1;
    }
    LeaveCriticalSection(&g_bgm.ctrl_cs);
    return saved_id;
}

void __cdecl __attribute__((used, noinline)) aud_bgm_c_set_master_vol(float f_vol, uint32_t fade_ms)
    __asm__("_aud_bgm_c_set_master_vol");
void __cdecl __attribute__((used, noinline)) aud_bgm_c_set_master_vol(float f_vol, uint32_t fade_ms)
{
    (void)f_vol;
    bgm_set_bus_mult_ramp(aud_vol_read_bgm_bus_multipliers(), fade_ms);
}

void __cdecl __attribute__((used, noinline)) aud_bgm_c_on_bus_gain_applied(const uint8_t *p_bsm, uint32_t fade_ms)
    __asm__("_aud_bgm_c_on_bus_gain_applied");
void __cdecl __attribute__((used, noinline)) aud_bgm_c_on_bus_gain_applied(const uint8_t *p_bsm, uint32_t fade_ms)
{
    float mult = 1.0f;
    if (sm5_is_valid_ptr(p_bsm)) {
        float m_dlg = *(const float *)(p_bsm + SM5_OFF_BSM_BGM_DUCK_DLG);
        float m_sys = *(const float *)(p_bsm + SM5_OFF_BSM_BGM_DUCK_SYS);
        if (!(m_dlg >= 0.0f && m_dlg <= 1.5f)) m_dlg = 1.0f;
        if (!(m_sys >= 0.0f && m_sys <= 1.5f)) m_sys = 1.0f;
        mult = m_dlg * m_sys;
    }
    bgm_set_bus_mult_ramp(mult, fade_ms);
}

/* ---- Naked x86 Assembly Stubs (IDA CFG + depth<=10 LTCG: 0 live XMM conflicts) ---- */
extern void aud_stub_bgm_load_link(void);
extern void aud_stub_bgm_release(void);
extern void aud_stub_bgm_tick(void);
extern void aud_stub_bgm_stop(void);
extern void aud_stub_bgm_wait_idle(void);
extern void aud_stub_bgm_suspend(void);
extern void aud_stub_bgm_resume(void);
extern void aud_stub_bgm_pause_io(void);
extern void aud_stub_bgm_get_status(void);
extern void aud_stub_bgm_set_mastervol(void);
extern void aud_stub_bgm_apply_bus_gain(void);

__asm__(
    /* 1) RG_CBGMManager_LoadLink_R158: esi=p_bgm, retn */
    ".globl _aud_stub_bgm_load_link\n"
    "_aud_stub_bgm_load_link:\n"
    "  push esi\n"
    "  call dword ptr [_g_aud_bgm_tramp_load_link]\n"
    "  pop  esi\n"
    "  push eax\n"
    "  push ecx\n"
    "  push edx\n"
    "  push esi\n"
    "  call _aud_bgm_c_after_load_link\n"
    "  add  esp, 4\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  pop  eax\n"
    "  ret\n"

    /* 2) RG_CBGMManager_Release_R158: eax=p_bgm, retn */
    ".globl _aud_stub_bgm_release\n"
    "_aud_stub_bgm_release:\n"
    "  push eax\n"
    "  push ecx\n"
    "  push edx\n"
    "  push eax\n"
    "  call _aud_bgm_c_before_release\n"
    "  add  esp, 4\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  pop  eax\n"
    "  jmp  dword ptr [_g_aud_bgm_tramp_release]\n"

    /* 3) RG_CBGMManager_Tick_R158: eax=p_bgm -> eax, retn */
    ".globl _aud_stub_bgm_tick\n"
    "_aud_stub_bgm_tick:\n"
    "  push ecx\n"
    "  push edx\n"
    "  push eax\n"
    "  call _aud_bgm_c_tick\n"
    "  add  esp, 4\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  ret\n"

    /* 4) RG_CBGMManager_StopAndReset_R158: eax=fade_ms, edi=p_bgm -> eax=0, retn */
    ".globl _aud_stub_bgm_stop\n"
    "_aud_stub_bgm_stop:\n"
    "  push ecx\n"
    "  push edx\n"
    "  push edi\n"
    "  push eax\n"
    "  call _aud_bgm_c_stop_and_reset\n"
    "  add  esp, 8\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  ret\n"

    /* 5) RG_CBGMManager_WaitIdle_R158: __stdcall(p_bgm), retn 4 */
    ".globl _aud_stub_bgm_wait_idle\n"
    "_aud_stub_bgm_wait_idle:\n"
    "  mov  eax, [esp+4]\n"
    "  push ecx\n"
    "  push edx\n"
    "  push eax\n"
    "  call _aud_bgm_c_wait_idle\n"
    "  add  esp, 4\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  ret  4\n"

    /* 6) RG_CBGMManager_SuspendForMovie_S255: eax=p_bgm, retn */
    ".globl _aud_stub_bgm_suspend\n"
    "_aud_stub_bgm_suspend:\n"
    "  push ecx\n"
    "  push edx\n"
    "  push eax\n"
    "  call _aud_bgm_c_suspend_for_movie\n"
    "  add  esp, 4\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  ret\n"

    /* 7) RG_CBGMManager_ResumeFromMovie_R255: esi=p_bgm -> eax, retn */
    ".globl _aud_stub_bgm_resume\n"
    "_aud_stub_bgm_resume:\n"
    "  push ecx\n"
    "  push edx\n"
    "  push esi\n"
    "  call _aud_bgm_c_resume_from_movie\n"
    "  add  esp, 4\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  ret\n"

    /* 8) RG_CBGMManager_PauseSpoolerForFileIO_S255: __stdcall(p_bgm) -> 0, retn 4 */
    ".globl _aud_stub_bgm_pause_io\n"
    "_aud_stub_bgm_pause_io:\n"
    "  xor  eax, eax\n"
    "  ret  4\n"

    /* 9) GG_KslStrDriver_GetStatusFlags_R255: eax=p_str_driver -> eax, retn */
    ".globl _aud_stub_bgm_get_status\n"
    "_aud_stub_bgm_get_status:\n"
    "  cmp  eax, dword ptr [_g_aud_bgm_str_driver]\n"
    "  jne  .L_aud_bgm_status_pass\n"
    "  mov  eax, dword ptr [_g_aud_bgm_status_mask]\n"
    "  ret\n"
    ".L_aud_bgm_status_pass:\n"
    "  jmp  dword ptr [_g_aud_bgm_tramp_get_status]\n"

    /* 10) GG_KslStrDriver_SetMasterVolume_R251: esi=drv, [esp+4]=f_vol, [esp+8]=fade, retn 8 */
    ".globl _aud_stub_bgm_set_mastervol\n"
    "_aud_stub_bgm_set_mastervol:\n"
    "  cmp  esi, dword ptr [_g_aud_bgm_str_driver]\n"
    "  jne  .L_aud_bgm_mvol_pass\n"
    "  push ecx\n"
    "  push edx\n"
    "  mov  eax, [esp+16]\n"
    "  mov  ecx, [esp+12]\n"
    "  push eax\n"
    "  push ecx\n"
    "  call _aud_bgm_c_set_master_vol\n"
    "  add  esp, 8\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  xor  eax, eax\n"
    "  ret  8\n"
    ".L_aud_bgm_mvol_pass:\n"
    "  jmp  dword ptr [_g_aud_bgm_tramp_set_mastervol]\n"

    /* 11) RG_Audio_ApplyBusGainMultipliers_S253: eax=p_bsm, [esp+4]=fade_ms, retn 4 */
    ".globl _aud_stub_bgm_apply_bus_gain\n"
    "_aud_stub_bgm_apply_bus_gain:\n"
    "  push ebx\n"
    "  push esi\n"
    "  mov  ebx, eax\n"
    "  mov  esi, [esp+12]\n"
    "  push esi\n"
    "  call dword ptr [_g_aud_bgm_tramp_apply_bus_gain]\n"
    "  push eax\n"
    "  push ecx\n"
    "  push edx\n"
    "  push esi\n"
    "  push ebx\n"
    "  call _aud_bgm_c_on_bus_gain_applied\n"
    "  add  esp, 8\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  pop  eax\n"
    "  pop  esi\n"
    "  pop  ebx\n"
    "  ret  4\n"
);

/* ---- Install / Shutdown ---- */
int aud_bgm_install(void)
{
    if (!g_cfg_enable) {
        SM5_LOGI("bgm", "Disabled by config (BGM.Enable=0)");
        return 1;
    }
    if (!g_va.audio.fn_bgm_load_link || !g_va.audio.fn_bgm_release ||
        !g_va.audio.fn_bgm_tick || !g_va.audio.fn_bgm_stop ||
        !g_va.audio.fn_bgm_wait_idle || !g_va.audio.fn_bgm_suspend ||
        !g_va.audio.fn_bgm_resume || !g_va.audio.fn_bgm_pause_spooler ||
        !g_va.audio.fn_bgm_str_get_status || !g_va.audio.fn_bgm_str_set_mvol ||
        !g_va.audio.fn_audio_apply_bus_gain) {
        SM5_LOGW("bgm", "Audio BGM VAs not populated for this EXE profile -> skipped");
        return 0;
    }
    if (!sm5_codecs_get()) {
        SM5_LOGW("bgm", "sm5codecs.dll unavailable -> BGM takeover skipped");
        return 0;
    }

    if (!g_bgm.cs_ready) {
        memset(&g_bgm, 0, sizeof(g_bgm));
        InitializeCriticalSection(&g_bgm.ctrl_cs);
        InitializeCriticalSection(&g_bgm.mix_cs);
        InitializeCriticalSection(&g_bgm.gain_cs);
        g_bgm.cs_ready        = 1;
        g_bgm.bus_mult_cur    = 1.0f;
        g_bgm.bus_mult_target = 1.0f;
        g_bgm.voice_duck_cur  = 1.0f;
        g_bgm.saved_track_id  = -1;
        resolve_bgm_override_dir(g_bgm.override_dir, sizeof(g_bgm.override_dir));
    }

    aud_out_register_bgm_source(bgm_audio_mix_callback, NULL);

    static const uint8_t e_load[7] = { 0x6A, 0xFF, 0x68, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t m_load[7] = { 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t e_rel[6]  = { 0x57, 0x8B, 0xF8, 0x8B, 0x47, 0x04 };
    static const uint8_t e_tick[5] = { 0x83, 0xEC, 0x34, 0x53, 0x55 };
    static const uint8_t e_stop[5] = { 0x53, 0x55, 0x8B, 0x6F, 0x04 };
    static const uint8_t e_wait[5] = { 0x83, 0xEC, 0x08, 0x53, 0x55 };
    static const uint8_t e_susp[6] = { 0x83, 0xEC, 0x64, 0x53, 0x55, 0x56 };
    static const uint8_t e_resm[6] = { 0x51, 0x8B, 0x46, 0x40, 0x85, 0xC0 };
    static const uint8_t e_pio[6]  = { 0x81, 0xEC, 0x98, 0x00, 0x00, 0x00 };
    static const uint8_t e_stat[6] = { 0x53, 0x55, 0x56, 0x8B, 0xF0, 0x57 };
    static const uint8_t e_mvol[6] = { 0x53, 0x8B, 0x5C, 0x24, 0x0C, 0x57 };
    static const uint8_t e_busg[5] = { 0x53, 0x8B, 0x5C, 0x24, 0x08 };

    int ok = 1;
    ok &= sm5_hook_install_detour(g_va.audio.fn_bgm_load_link, e_load, m_load, sizeof(e_load),
                                  (void *)aud_stub_bgm_load_link, &g_aud_bgm_tramp_load_link, "bgm.load_link");
    ok &= sm5_hook_install_detour(g_va.audio.fn_bgm_release, e_rel, NULL, sizeof(e_rel),
                                  (void *)aud_stub_bgm_release, &g_aud_bgm_tramp_release, "bgm.release");
    ok &= sm5_hook_install_detour(g_va.audio.fn_bgm_tick, e_tick, NULL, sizeof(e_tick),
                                  (void *)aud_stub_bgm_tick, &g_aud_bgm_tramp_tick, "bgm.tick");
    ok &= sm5_hook_install_detour(g_va.audio.fn_bgm_stop, e_stop, NULL, sizeof(e_stop),
                                  (void *)aud_stub_bgm_stop, &g_aud_bgm_tramp_stop, "bgm.stop");
    ok &= sm5_hook_install_detour(g_va.audio.fn_bgm_wait_idle, e_wait, NULL, sizeof(e_wait),
                                  (void *)aud_stub_bgm_wait_idle, &g_aud_bgm_tramp_wait_idle, "bgm.wait_idle");
    ok &= sm5_hook_install_detour(g_va.audio.fn_bgm_suspend, e_susp, NULL, sizeof(e_susp),
                                  (void *)aud_stub_bgm_suspend, &g_aud_bgm_tramp_suspend, "bgm.suspend");
    ok &= sm5_hook_install_detour(g_va.audio.fn_bgm_resume, e_resm, NULL, sizeof(e_resm),
                                  (void *)aud_stub_bgm_resume, &g_aud_bgm_tramp_resume, "bgm.resume");
    ok &= sm5_hook_install_detour(g_va.audio.fn_bgm_pause_spooler, e_pio, NULL, sizeof(e_pio),
                                  (void *)aud_stub_bgm_pause_io, &g_aud_bgm_tramp_pause_io, "bgm.pause_io");
    ok &= sm5_hook_install_detour(g_va.audio.fn_bgm_str_get_status, e_stat, NULL, sizeof(e_stat),
                                  (void *)aud_stub_bgm_get_status, &g_aud_bgm_tramp_get_status, "bgm.str_status");
    ok &= sm5_hook_install_detour(g_va.audio.fn_bgm_str_set_mvol, e_mvol, NULL, sizeof(e_mvol),
                                  (void *)aud_stub_bgm_set_mastervol, &g_aud_bgm_tramp_set_mastervol, "bgm.str_mvol");
    ok &= sm5_hook_install_detour(g_va.audio.fn_audio_apply_bus_gain, e_busg, NULL, sizeof(e_busg),
                                  (void *)aud_stub_bgm_apply_bus_gain, &g_aud_bgm_tramp_apply_bus_gain, "bgm.bus_gain");

    if (ok && g_va.audio.dat_bgm_mgr_ptr) {
        uint8_t *p_bgm = *(uint8_t **)g_va.audio.dat_bgm_mgr_ptr;
        if (sm5_is_valid_ptr(p_bgm)) {
            EnterCriticalSection(&g_bgm.ctrl_cs);
            bgm_ensure_g1l_indexed(p_bgm);
            LeaveCriticalSection(&g_bgm.ctrl_cs);
        }
    }

    g_bgm.installed = ok;
    SM5_LOGI("bgm", "Installed (ok=%d xfade=%dms trim=%+.1fdB duck=%+.1fdB ovr='%s')",
             ok, g_cfg_crossfade_ms, (double)g_cfg_gain_trim_db, (double)g_cfg_voice_duck_db,
             g_bgm.override_dir);
    return ok;
}

void aud_bgm_shutdown(int process_terminating)
{
    g_aud_bgm_status_mask = 0u;
    g_aud_bgm_str_driver  = 0u;
    if (!g_bgm.cs_ready) return;
    if (process_terminating) {
        g_bgm.installed = 0;
        g_bgm.cs_ready  = 0;
        return;
    }

    aud_out_register_bgm_source(NULL, NULL);
    EnterCriticalSection(&g_bgm.ctrl_cs);
    bgm_reap_decks_locked(1);
    LeaveCriticalSection(&g_bgm.ctrl_cs);

    DeleteCriticalSection(&g_bgm.gain_cs);
    DeleteCriticalSection(&g_bgm.mix_cs);
    DeleteCriticalSection(&g_bgm.ctrl_cs);
    g_bgm.cs_ready = 0;
    SM5_LOGI("bgm", "Shutdown");
}
