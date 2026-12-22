/* ============================================================================
 * audio_voice.c - Expanded Multi-Slot Voice Engine (CVoiceManager / KslIms)
 *
 * Replaces vanilla 2-slot DirectSound8 / KslImsPlayerCore voice playback with
 * an expanded 2..8-slot (default 6) Float32 engine routed into audio_out:
 *   - Reads LINKDATA voice entry via sm5_exe_get_info()->profile->linkdata_voice_id
 *     and optional voice_ext.bin via stateless OVERLAPPED ReadFile (zero AsyncIO
 *     contention), plus pre-indexed loose voice_overrides/.
 *   - Decodes KOVS (XOR-256 Vorbis) & loose files via sm5codecs.dll on a single
 *     persistent worker thread backed by a 16-entry / 6 MB LRU PCM cache.
 *   - Slot 0 reserved for Battle Dialogue / Victory Quotes / Narration;
 *     Slots 1..N-1 handle concurrent 2D/3D officer shouts with Catmull-Rom
 *     cubic pitch shift, constant-power 3D spatialization, and 8 ms fade tails.
 *
 * XMM audit (IDA CFG + depth <= 10 LTCG): 0 live XMM conflicts across all 11
 * hooked CVoiceManager / KslImsPlayer sites -> zero runtime XMM save overhead.
 * ============================================================================ */
#include "audio_voice.h"
#include "audio_out.h"
#include "audio_volume.h"
#include "sm5_codecs.h"
#include "sm5_exe_detect.h"
#include "sm5_hook.h"
#include "sm5_io.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VOICE_MAX_SLOTS       8u
#define VOICE_FADEOUT_TAILS   4u
#define VOICE_FADEOUT_MS      8u
#define VOICE_JOB_QUEUE_CAP   32u
#define VOICE_LRU_MAX_ENTRIES 16u
#define VOICE_LRU_MAX_BYTES   (6u * 1024u * 1024u)
#define VOICE_CLIP_MAX_FRAMES (48000u * 60u)
#define VOICE_PI_HALF         1.5707963267948966f
#define VOICE_SQRT2           1.4142135623730951f

/* ---- Runtime Parameters ---- */
static int   g_cfg_enable       = 1;
static int   g_cfg_max_slots    = 6;
static float g_cfg_gain_trim_db = 0.0f;
static int   g_cfg_3d_spatial   = 1;
static char  g_cfg_override_dir[MAX_PATH] = "voice_overrides";
static char  g_explicit_ext_path[MAX_PATH] = "";

static const sm5_param_t k_voice_params[] = {
    { "Voice", "Enable",       "SM5MEDIA_VOICE",        "Enable Voice Takeover",
      "Expand CVoiceManager to 2..8 concurrent Float32 WASAPI slots",
      SM5_PARAM_BOOL,   SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_enable, 0, 1.0, 0.0, 1.0, 1.0,
      NULL, NULL, 0, "Modules.Audio", NULL, NULL },
    { "Voice", "MaxVoiceSlots","SM5MEDIA_VOICE_SLOTS",  "Concurrent Voice Slots",
      "Concurrent voice channels (vanilla=2, range 2..8, recommended=6)",
      SM5_PARAM_INT,    SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_max_slots, 0, 6.0, 2.0, 8.0, 1.0,
      NULL, NULL, 0, "Voice.Enable", NULL, NULL },
    { "Voice", "GainTrimDb",   "SM5MEDIA_VOICE_DB",     "Voice Loudness Trim (dB)",
      "Overall voice loudness trim (-24..+24 dB, 0 = vanilla/combat mix)",
      SM5_PARAM_FLOAT,  SM5_APPLY_LIVE,    SM5_PF_NONE, &g_cfg_gain_trim_db, 0, 0.0, -24.0, 24.0, 0.5,
      NULL, NULL, 0, "Voice.Enable", NULL, NULL },
    { "Voice", "Voice3DSpatial","SM5MEDIA_VOICE_3D",    "3D Spatial Voice",
      "1 = constant-power azimuth + rear warmth, 0 = simple linear pan",
      SM5_PARAM_BOOL,   SM5_APPLY_LIVE,    SM5_PF_NONE, &g_cfg_3d_spatial, 0, 1.0, 0.0, 1.0, 1.0,
      NULL, NULL, 0, "Voice.Enable", NULL, NULL },
    { "Voice", "OverrideDir",  "SM5MEDIA_VOICE_DIR",    "Voice Override Directory",
      "Folder for loose voiceNNNN.{flac,wav,opus,ogg,mp3,m4a,mka} overrides",
      SM5_PARAM_STRING, SM5_APPLY_RESTART, SM5_PF_NO_BULK_RESET, g_cfg_override_dir, sizeof(g_cfg_override_dir),
      0.0, 0.0, 0.0, 0.0, "voice_overrides", NULL, 0, "Voice.Enable", NULL, NULL },
};

void aud_voice_register_params(void)
{
    sm5_param_register_list(k_voice_params, SM5_ARRAY_LEN(k_voice_params));
}

int aud_voice_is_enabled(void)
{
    return g_cfg_enable;
}

void aud_voice_set_ext_archive(const char *path)
{
    if (path && path[0])
        lstrcpynA(g_explicit_ext_path, path, MAX_PATH);
    else
        g_explicit_ext_path[0] = '\0';
}

/* ---- Internal Structures ---- */
typedef struct voice_clip_s {
    volatile LONG refcnt;
    uint32_t      voice_id;
    int           src_sr;
    int           channels;
    size_t        n_frames;
    size_t        byte_size;
    int           is_override;
    int           is_ext;
    float        *pcm; /* allocated by sm5codecs.dll -> free via api->free_pcm */
} voice_clip_t;

typedef struct voice_override_entry_s {
    uint32_t voice_id;
    char     path[MAX_PATH];
} voice_override_entry_t;

typedef struct voice_listener_s {
    int   valid;
    float pos[3];
    float fwd[3];
    float right[3];
    float rolloff;
    float min_dist;
    float max_dist;
} voice_listener_t;

typedef struct voice_job_s {
    uint32_t slot_idx;
    uint32_t generation;
    uint32_t voice_id;
    uint32_t arch_offset;
    uint32_t arch_size;
} voice_job_t;

typedef enum voice_slot_state_e {
    VSLOT_IDLE    = 0,
    VSLOT_LOADING = 1,
    VSLOT_PLAYING = 2
} voice_slot_state_t;

typedef struct voice_slot_s {
    int           state;
    uint32_t      generation;
    int32_t       voice_id;
    int           params_ready;
    int           load_failed;
    uint32_t      start_seq;
    voice_clip_t *ready_clip;

    int           is_3d;
    int           high_prio;
    float         vol;
    float         pitch_oct;
    double        pitch_ratio;
    float         pan_2d;
    float         pos_3d[3];

    voice_clip_t *active_clip;
    double        play_pos;
    int           playing;
    int           finished;
    int           gain_inited;
    float         cur_gl;
    float         cur_gr;
    float         lpf_l;
    float         lpf_r;
} voice_slot_t;

typedef struct voice_fadeout_s {
    voice_clip_t *clip;
    double        play_pos;
    double        pitch_ratio;
    float         gl;
    float         gr;
    float         fade_cur;
    float         fade_step;
    int           active;
    int           finished;
} voice_fadeout_t;

typedef struct voice_lru_entry_s {
    voice_clip_t *clip;
    uint64_t      last_use;
} voice_lru_entry_t;

typedef struct voice_engine_s {
    CRITICAL_SECTION ctrl_cs;
    CRITICAL_SECTION mix_cs;
    CRITICAL_SECTION job_cs;
    CRITICAL_SECTION cache_cs;
    CRITICAL_SECTION io_cs;
    int              cs_ready;
    int              installed;
    int              bound;
    int              max_slots;
    uint32_t         voice_entry_id;   /* profile->linkdata_voice_id (TW=1570) */
    int32_t          idle_link_id;     /* profile->linkdata_entry_count (TW=1571) */

    uint8_t         *p_vmgr;
    const uint32_t  *p_idx_tbl;
    uint32_t         voice_count;

    HANDLE           h_linkdata;
    uint64_t         stock_bin_off;
    uint32_t         stock_voice_size;
    int              stock_direct_ok;
    HANDLE           h_voice_ext;
    uint32_t         voice_ext_size;
    char             linkdata_path[MAX_PATH];
    char             voice_ext_path[MAX_PATH];

    voice_override_entry_t *overrides;
    uint32_t                override_count;

    HANDLE           worker_thread;
    HANDLE           ev_job;
    HANDLE           ev_stop;
    volatile LONG    worker_run;
    voice_job_t      job_q[VOICE_JOB_QUEUE_CAP];
    uint32_t         job_r;
    uint32_t         job_w;
    uint32_t         job_count;

    voice_slot_t     slots[VOICE_MAX_SLOTS];
    voice_fadeout_t  tails[VOICE_FADEOUT_TAILS];
    uint32_t         seq_counter;
    voice_listener_t listener;
    float            cur_master_gain;
    int              master_gain_inited;
    int              bus_active;
    volatile LONG    has_audio;
    uint32_t         idle_ticks;

    voice_lru_entry_t lru[VOICE_LRU_MAX_ENTRIES];
    size_t            lru_bytes;
    uint64_t          lru_clock;
} voice_engine_t;

static voice_engine_t g_vox;

/* Extern linkage for asm stubs */
void          *g_aud_vox_tramp_load_bank __asm__("_g_aud_vox_tramp_load_bank") = NULL;
void          *g_aud_vox_tramp_release   __asm__("_g_aud_vox_tramp_release")   = NULL;
void          *g_aud_vox_tramp_update    __asm__("_g_aud_vox_tramp_update")    = NULL;
void          *g_aud_vox_tramp_stop_slot __asm__("_g_aud_vox_tramp_stop_slot") = NULL;
void          *g_aud_vox_tramp_stop_all  __asm__("_g_aud_vox_tramp_stop_all")  = NULL;
void          *g_aud_vox_tramp_set_mvol  __asm__("_g_aud_vox_tramp_set_mvol")  = NULL;
void          *g_aud_vox_tramp_cancel    __asm__("_g_aud_vox_tramp_cancel")    = NULL;
void          *g_aud_vox_tramp_submit    __asm__("_g_aud_vox_tramp_submit")    = NULL;
void          *g_aud_vox_tramp_play_2d   __asm__("_g_aud_vox_tramp_play_2d")   = NULL;
void          *g_aud_vox_tramp_play_3d   __asm__("_g_aud_vox_tramp_play_3d")   = NULL;
void          *g_aud_vox_tramp_get_entry __asm__("_g_aud_vox_tramp_get_entry") = NULL;
uintptr_t      g_aud_vox_ims_player      __asm__("_g_aud_vox_ims_player")      = 0u;
volatile LONG  g_aud_vox_playing_mask    __asm__("_g_aud_vox_playing_mask")    = 0;

static int voice_is_playing_probe(void)
{
    return (InterlockedCompareExchange(&g_aud_vox_playing_mask, 0, 0) != 0);
}

/* ---- Clip Refcounting & LRU Cache ---- */
static void clip_addref(voice_clip_t *c)
{
    if (c) InterlockedIncrement(&c->refcnt);
}

static void clip_release(voice_clip_t *c)
{
    if (!c) return;
    if (InterlockedDecrement(&c->refcnt) == 0) {
        if (c->pcm) {
            const sm5_codecs_api_t *api = sm5_codecs_get();
            if (api && api->free_pcm) api->free_pcm(c->pcm);
        }
        free(c);
    }
}

static voice_clip_t *lru_lookup(uint32_t voice_id)
{
    voice_clip_t *hit = NULL;
    EnterCriticalSection(&g_vox.cache_cs);
    for (uint32_t i = 0; i < VOICE_LRU_MAX_ENTRIES; i++) {
        if (g_vox.lru[i].clip && g_vox.lru[i].clip->voice_id == voice_id) {
            g_vox.lru[i].last_use = ++g_vox.lru_clock;
            hit = g_vox.lru[i].clip;
            clip_addref(hit);
            break;
        }
    }
    LeaveCriticalSection(&g_vox.cache_cs);
    return hit;
}

static void lru_insert(voice_clip_t *c)
{
    if (!c || c->byte_size > (VOICE_LRU_MAX_BYTES / 2u)) return;

    voice_clip_t *evicted[VOICE_LRU_MAX_ENTRIES];
    uint32_t n_evict = 0;

    EnterCriticalSection(&g_vox.cache_cs);
    for (uint32_t i = 0; i < VOICE_LRU_MAX_ENTRIES; i++) {
        if (g_vox.lru[i].clip && g_vox.lru[i].clip->voice_id == c->voice_id) {
            g_vox.lru[i].last_use = ++g_vox.lru_clock;
            LeaveCriticalSection(&g_vox.cache_cs);
            return;
        }
    }

    while (g_vox.lru_bytes + c->byte_size > VOICE_LRU_MAX_BYTES) {
        int victim = -1;
        uint64_t best_age = ~0ull;
        for (uint32_t i = 0; i < VOICE_LRU_MAX_ENTRIES; i++) {
            if (g_vox.lru[i].clip && g_vox.lru[i].last_use < best_age) {
                best_age = g_vox.lru[i].last_use;
                victim = (int)i;
            }
        }
        if (victim < 0) break;
        g_vox.lru_bytes -= g_vox.lru[victim].clip->byte_size;
        evicted[n_evict++] = g_vox.lru[victim].clip;
        g_vox.lru[victim].clip = NULL;
        g_vox.lru[victim].last_use = 0;
    }

    int dst = -1;
    uint64_t best_age = ~0ull;
    for (uint32_t i = 0; i < VOICE_LRU_MAX_ENTRIES; i++) {
        if (!g_vox.lru[i].clip) { dst = (int)i; break; }
        if (g_vox.lru[i].last_use < best_age) { best_age = g_vox.lru[i].last_use; dst = (int)i; }
    }
    if (dst >= 0) {
        if (g_vox.lru[dst].clip) {
            g_vox.lru_bytes -= g_vox.lru[dst].clip->byte_size;
            evicted[n_evict++] = g_vox.lru[dst].clip;
        }
        clip_addref(c);
        g_vox.lru[dst].clip     = c;
        g_vox.lru[dst].last_use = ++g_vox.lru_clock;
        g_vox.lru_bytes        += c->byte_size;
    }
    LeaveCriticalSection(&g_vox.cache_cs);

    for (uint32_t i = 0; i < n_evict; i++) clip_release(evicted[i]);
}

static void lru_clear(void)
{
    voice_clip_t *evicted[VOICE_LRU_MAX_ENTRIES];
    uint32_t n_evict = 0;

    EnterCriticalSection(&g_vox.cache_cs);
    for (uint32_t i = 0; i < VOICE_LRU_MAX_ENTRIES; i++) {
        if (g_vox.lru[i].clip) {
            evicted[n_evict++] = g_vox.lru[i].clip;
            g_vox.lru[i].clip = NULL;
            g_vox.lru[i].last_use = 0;
        }
    }
    g_vox.lru_bytes = 0;
    LeaveCriticalSection(&g_vox.cache_cs);

    for (uint32_t i = 0; i < n_evict; i++) clip_release(evicted[i]);
}

/* ---- Override Directory Indexing ---- */
static int is_supported_audio_ext(const char *ext)
{
    if (!ext || ext[0] != '.') return 0;
    return (_stricmp(ext, ".flac") == 0 || _stricmp(ext, ".wav")  == 0 ||
            _stricmp(ext, ".opus") == 0 || _stricmp(ext, ".ogg")  == 0 ||
            _stricmp(ext, ".mp3")  == 0 || _stricmp(ext, ".m4a")  == 0 ||
            _stricmp(ext, ".mka")  == 0);
}

static int parse_override_voice_id(const char *filename, uint32_t *out_id)
{
    const char *p = filename;
    if (_strnicmp(p, "voice", 5) == 0) {
        p += 5;
        if (*p == '_' || *p == '-') p++;
    }
    if (!isdigit((unsigned char)*p)) return 0;

    char *endp = NULL;
    unsigned long val = strtoul(p, &endp, 10);
    if (!endp || endp == p || val > 0xFFFFul) return 0;
    if (*endp != '.' && *endp != '_' && *endp != '-') return 0;

    const char *dot = strrchr(filename, '.');
    if (!dot || !is_supported_audio_ext(dot)) return 0;

    *out_id = (uint32_t)val;
    return 1;
}

static int cmp_override_entry(const void *a, const void *b)
{
    const voice_override_entry_t *ea = (const voice_override_entry_t *)a;
    const voice_override_entry_t *eb = (const voice_override_entry_t *)b;
    return (ea->voice_id < eb->voice_id) ? -1 : ((ea->voice_id > eb->voice_id) ? 1 : 0);
}

static int dir_exists_v(const char *path)
{
    DWORD a = GetFileAttributesA(path);
    return (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

static void scan_voice_overrides(void)
{
    char dir_path[MAX_PATH];
    char pattern[MAX_PATH];

    if (g_vox.overrides) {
        free(g_vox.overrides);
        g_vox.overrides = NULL;
        g_vox.override_count = 0;
    }

    const char *cfg_dir = g_cfg_override_dir;
    if (!cfg_dir || !cfg_dir[0]) return;

    if ((cfg_dir[0] && cfg_dir[1] == ':') || (cfg_dir[0] == '\\' && cfg_dir[1] == '\\')) {
        lstrcpynA(dir_path, cfg_dir, MAX_PATH);
    } else {
        _snprintf(dir_path, sizeof(dir_path), "%s\\%s", g_sm5_mod_dir, cfg_dir);
        dir_path[sizeof(dir_path) - 1] = '\0';
        if (!dir_exists_v(dir_path)) {
            char legacy[MAX_PATH];
            _snprintf(legacy, sizeof(legacy), "%s\\_mediamod\\%s", g_sm5_game_dir, cfg_dir);
            legacy[sizeof(legacy) - 1] = '\0';
            if (dir_exists_v(legacy))
                lstrcpynA(dir_path, legacy, MAX_PATH);
        }
    }

    _snprintf(pattern, sizeof(pattern), "%s\\*", dir_path);
    pattern[sizeof(pattern) - 1] = '\0';

    WIN32_FIND_DATAA fd;
    HANDLE hf = FindFirstFileA(pattern, &fd);
    if (hf == INVALID_HANDLE_VALUE) return;

    uint32_t cap = 64u, cnt = 0u;
    voice_override_entry_t *arr = (voice_override_entry_t *)malloc(cap * sizeof(*arr));
    if (!arr) { FindClose(hf); return; }

    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        uint32_t vid = 0;
        if (!parse_override_voice_id(fd.cFileName, &vid)) continue;
        if (cnt >= cap) {
            cap *= 2u;
            voice_override_entry_t *narr = (voice_override_entry_t *)realloc(arr, cap * sizeof(*arr));
            if (!narr) break;
            arr = narr;
        }
        arr[cnt].voice_id = vid;
        _snprintf(arr[cnt].path, sizeof(arr[cnt].path), "%s\\%s", dir_path, fd.cFileName);
        arr[cnt].path[sizeof(arr[cnt].path) - 1] = '\0';
        cnt++;
    } while (FindNextFileA(hf, &fd));

    FindClose(hf);
    if (cnt == 0u) { free(arr); return; }
    qsort(arr, cnt, sizeof(*arr), cmp_override_entry);
    g_vox.overrides      = arr;
    g_vox.override_count = cnt;
    SM5_LOGI("voice", "Indexed %u loose override(s) in '%s'", (unsigned)cnt, dir_path);
}

static const char *lookup_voice_override(uint32_t voice_id)
{
    if (g_vox.override_count == 0u || !g_vox.overrides) return NULL;
    uint32_t lo = 0u, hi = g_vox.override_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint32_t mid_id = g_vox.overrides[mid].voice_id;
        if (mid_id == voice_id) return g_vox.overrides[mid].path;
        if (mid_id < voice_id) lo = mid + 1u;
        else                   hi = mid;
    }
    return NULL;
}

/* ---- Direct Archive I/O (LINKDATA voice entry + voice_ext.bin) ---- */
static void open_archive_handles(void)
{
    EnterCriticalSection(&g_vox.io_cs);
    if (g_vox.h_linkdata != INVALID_HANDLE_VALUE) {
        CloseHandle(g_vox.h_linkdata);
        g_vox.h_linkdata = INVALID_HANDLE_VALUE;
    }
    if (g_vox.h_voice_ext != INVALID_HANDLE_VALUE) {
        CloseHandle(g_vox.h_voice_ext);
        g_vox.h_voice_ext = INVALID_HANDLE_VALUE;
    }
    g_vox.stock_direct_ok  = 0;
    g_vox.stock_bin_off    = 0;
    g_vox.stock_voice_size = 0u;
    g_vox.voice_ext_size   = 0;
    g_vox.linkdata_path[0] = '\0';
    g_vox.voice_ext_path[0]= '\0';

    if (g_va.audio.dat_linkdata_arch_ptr) {
        const uint8_t *arch = *(const uint8_t * const *)g_va.audio.dat_linkdata_arch_ptr;
        if (sm5_is_valid_ptr(arch)) {
            const char *arch_path = (const char *)(arch + SM5_OFF_ARCH_PATH);
            const uint32_t *ent = (const uint32_t *)(arch + SM5_OFF_ARCH_ENTRIES +
                                                     g_vox.voice_entry_id * SM5_ARCH_ENTRY_STRIDE);
            uint32_t uncomp  = ent[0];
            uint32_t bin_off = ent[1];
            uint32_t comp    = ent[2];

            if (uncomp > 0u) g_vox.stock_voice_size = uncomp;
            if (arch_path[0] && bin_off > 0u && comp == 0u) {
                HANDLE hf = CreateFileA(arch_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
                if (hf == INVALID_HANDLE_VALUE) {
                    char full[MAX_PATH];
                    const char *rel = arch_path;
                    if (rel[0] == '.' && (rel[1] == '/' || rel[1] == '\\')) rel += 2;
                    _snprintf(full, sizeof(full), "%s\\%s", g_sm5_game_dir, rel);
                    full[sizeof(full) - 1] = '\0';
                    hf = CreateFileA(full, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                     NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
                    if (hf != INVALID_HANDLE_VALUE)
                        lstrcpynA(g_vox.linkdata_path, full, MAX_PATH);
                } else {
                    lstrcpynA(g_vox.linkdata_path, arch_path, MAX_PATH);
                }
                if (hf != INVALID_HANDLE_VALUE) {
                    g_vox.h_linkdata      = hf;
                    g_vox.stock_bin_off   = (uint64_t)bin_off;
                    g_vox.stock_direct_ok = 1;
                }
            }
        }
    }

    /* Locate voice_ext.bin strictly via explicit vfs_portpak injection
     * (honors VFS.EnableVoiceExt=0 and per-language packs_<lang>/voice_ext.bin isolation). */
    char env_vext[32];
    int vext_enabled = 1;
    if (GetEnvironmentVariableA("SM5PORT_VOICE_EXT", env_vext, sizeof(env_vext)) > 0)
        vext_enabled = (strtol(env_vext, NULL, 0) != 0);

    if (vext_enabled && g_explicit_ext_path[0]) {
        HANDLE hv = CreateFileA(g_explicit_ext_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hv != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER vsz;
            if (GetFileSizeEx(hv, &vsz) && vsz.QuadPart > 0) {
                g_vox.h_voice_ext    = hv;
                g_vox.voice_ext_size = (uint32_t)vsz.QuadPart;
                lstrcpynA(g_vox.voice_ext_path, g_explicit_ext_path, MAX_PATH);
            } else {
                CloseHandle(hv);
            }
        }
    }

    SM5_LOGI("voice", "Archives: linkdata=%s (id=%u off=0x%llX sz=%u ok=%d) voice_ext=%s (sz=%u)",
             g_vox.linkdata_path[0] ? g_vox.linkdata_path : "<none>",
             (unsigned)g_vox.voice_entry_id,
             (unsigned long long)g_vox.stock_bin_off,
             (unsigned)g_vox.stock_voice_size,
             g_vox.stock_direct_ok,
             g_vox.voice_ext_path[0] ? g_vox.voice_ext_path : "<none>",
             (unsigned)g_vox.voice_ext_size);
    LeaveCriticalSection(&g_vox.io_cs);
}

/* ---- Clip Decoding via sm5codecs.dll ---- */
static voice_clip_t *wrap_decoded_clip(const sm5_pcm_clip_t *src, uint32_t voice_id,
                                       int is_override, int is_ext)
{
    voice_clip_t *clip = (voice_clip_t *)calloc(1, sizeof(*clip));
    if (!clip) {
        const sm5_codecs_api_t *api = sm5_codecs_get();
        if (api && api->free_pcm && src->pcm) api->free_pcm(src->pcm);
        return NULL;
    }
    clip->refcnt      = 1;
    clip->voice_id    = voice_id;
    clip->src_sr      = src->sample_rate;
    clip->channels    = src->channels;
    clip->n_frames    = src->n_frames;
    clip->byte_size   = src->n_frames * (size_t)src->channels * sizeof(float);
    clip->is_override = is_override;
    clip->is_ext      = is_ext;
    clip->pcm         = src->pcm;
    return clip;
}

static voice_clip_t *load_and_decode_voice(uint32_t voice_id, uint32_t arch_off, uint32_t arch_size)
{
    const sm5_codecs_api_t *api = sm5_codecs_get();
    if (!api) return NULL;

    voice_clip_t *cached = lru_lookup(voice_id);
    if (cached) return cached;

    const char *ovr_path = lookup_voice_override(voice_id);
    if (ovr_path) {
        char utf8_ovr[MAX_PATH * 3];
        sm5_pcm_clip_t raw_clip;
        if (sm5_ansi_to_utf8(ovr_path, utf8_ovr, sizeof(utf8_ovr)) &&
            api->decode_clip_file(utf8_ovr, VOICE_CLIP_MAX_FRAMES, &raw_clip)) {
            voice_clip_t *clip = wrap_decoded_clip(&raw_clip, voice_id, 1, 0);
            if (clip) { lru_insert(clip); return clip; }
        }
        SM5_LOGW("voice", "Override decode failed '%s', falling back to archive", ovr_path);
    }

    if (arch_size <= 32u || arch_size > (8u * 1024u * 1024u)) return NULL;
    uint8_t *raw = (uint8_t *)malloc(arch_size);
    if (!raw) return NULL;

    int is_ext = 0, read_ok = 0;
    EnterCriticalSection(&g_vox.io_cs);
    if (g_vox.stock_voice_size > 0u && arch_off >= g_vox.stock_voice_size) {
        uint32_t ext_off = arch_off - g_vox.stock_voice_size;
        is_ext = 1;
        if (g_vox.h_voice_ext != INVALID_HANDLE_VALUE &&
            ext_off < g_vox.voice_ext_size &&
            arch_size <= g_vox.voice_ext_size - ext_off) {
            read_ok = sm5_io_pread_exact(g_vox.h_voice_ext, (uint64_t)ext_off, raw, arch_size);
        }
    } else if (g_vox.stock_direct_ok && g_vox.h_linkdata != INVALID_HANDLE_VALUE) {
        read_ok = sm5_io_pread_exact(g_vox.h_linkdata,
                                     g_vox.stock_bin_off + (uint64_t)arch_off,
                                     raw, arch_size);
    }
    LeaveCriticalSection(&g_vox.io_cs);

    voice_clip_t *clip = NULL;
    if (read_ok) {
        sm5_pcm_clip_t raw_clip;
        if (api->decode_clip_kovs_mem(raw, arch_size, VOICE_CLIP_MAX_FRAMES, &raw_clip)) {
            clip = wrap_decoded_clip(&raw_clip, voice_id, 0, is_ext);
            if (clip) lru_insert(clip);
        }
    } else {
        SM5_LOGW("voice", "Archive read failed id=%u off=0x%X sz=%u ext=%d",
                 (unsigned)voice_id, (unsigned)arch_off, (unsigned)arch_size, is_ext);
    }
    free(raw);
    return clip;
}

/* ---- Background Decode Worker Thread ---- */
static DWORD WINAPI voice_worker_thread(LPVOID arg)
{
    HANDLE waits[2] = { g_vox.ev_stop, g_vox.ev_job };
    (void)arg;

    while (InterlockedCompareExchange(&g_vox.worker_run, 0, 0)) {
        voice_job_t job;
        int has_job = 0;

        EnterCriticalSection(&g_vox.job_cs);
        if (g_vox.job_count > 0u) {
            job = g_vox.job_q[g_vox.job_r];
            g_vox.job_r = (g_vox.job_r + 1u) % VOICE_JOB_QUEUE_CAP;
            g_vox.job_count--;
            has_job = 1;
        }
        LeaveCriticalSection(&g_vox.job_cs);

        if (!has_job) {
            if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0) break;
            continue;
        }

        int stale = 0;
        EnterCriticalSection(&g_vox.job_cs);
        if (job.slot_idx >= VOICE_MAX_SLOTS ||
            g_vox.slots[job.slot_idx].generation != job.generation ||
            g_vox.slots[job.slot_idx].state != VSLOT_LOADING)
            stale = 1;
        LeaveCriticalSection(&g_vox.job_cs);
        if (stale) continue;

        voice_clip_t *clip = load_and_decode_voice(job.voice_id, job.arch_offset, job.arch_size);

        voice_clip_t *old_ready = NULL;
        EnterCriticalSection(&g_vox.job_cs);
        if (job.slot_idx < VOICE_MAX_SLOTS &&
            g_vox.slots[job.slot_idx].generation == job.generation &&
            g_vox.slots[job.slot_idx].state == VSLOT_LOADING) {
            old_ready = g_vox.slots[job.slot_idx].ready_clip;
            g_vox.slots[job.slot_idx].ready_clip  = clip;
            g_vox.slots[job.slot_idx].load_failed = (clip == NULL) ? 1 : 0;
            clip = NULL;
        }
        LeaveCriticalSection(&g_vox.job_cs);

        if (old_ready) clip_release(old_ready);
        if (clip)      clip_release(clip);
    }
    return 0;
}

static void enqueue_decode_job(uint32_t slot_idx, uint32_t gen, uint32_t voice_id,
                               uint32_t arch_off, uint32_t arch_sz)
{
    EnterCriticalSection(&g_vox.job_cs);
    if (g_vox.job_count < VOICE_JOB_QUEUE_CAP) {
        voice_job_t *j = &g_vox.job_q[g_vox.job_w];
        j->slot_idx    = slot_idx;
        j->generation  = gen;
        j->voice_id    = voice_id;
        j->arch_offset = arch_off;
        j->arch_size   = arch_sz;
        g_vox.job_w = (g_vox.job_w + 1u) % VOICE_JOB_QUEUE_CAP;
        g_vox.job_count++;
    }
    LeaveCriticalSection(&g_vox.job_cs);
    if (g_vox.ev_job) SetEvent(g_vox.ev_job);
}

/* ---- Real-Time WASAPI Mix Callback ---- */
static float clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float sample_cubic_ch(const float *pcm, size_t n_frames, int ch, int c,
                             size_t idx, float frac)
{
    size_t i0 = (idx > 0u) ? (idx - 1u) : 0u;
    size_t i1 = idx;
    size_t i2 = (idx + 1u < n_frames) ? (idx + 1u) : (n_frames - 1u);
    size_t i3 = (idx + 2u < n_frames) ? (idx + 2u) : (n_frames - 1u);

    float y0 = pcm[i0 * (size_t)ch + (size_t)c];
    float y1 = pcm[i1 * (size_t)ch + (size_t)c];
    float y2 = pcm[i2 * (size_t)ch + (size_t)c];
    float y3 = pcm[i3 * (size_t)ch + (size_t)c];

    float a0 = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3;
    float a1 =        y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    float a2 = -0.5f * y0             + 0.5f * y2;
    return ((a0 * frac + a1) * frac + a2) * frac + y1;
}

static void compute_slot_spatial_gains(const voice_slot_t *s, const voice_listener_t *lis,
                                       float master_gain, int mix_sr,
                                       float *out_gl, float *out_gr, float *out_lpf_a)
{
    float base = clampf(s->vol, 0.0f, 2.0f) * master_gain;
    *out_lpf_a = 1.0f;

    if (!s->is_3d || !lis->valid) {
        float pan = clampf(s->pan_2d, -1.0f, 1.0f);
        *out_gl = ((pan > 0.0f) ? (1.0f - pan) : 1.0f) * base;
        *out_gr = ((pan < 0.0f) ? (1.0f + pan) : 1.0f) * base;
        return;
    }

    float rx = s->pos_3d[0] - lis->pos[0];
    float ry = s->pos_3d[1] - lis->pos[1];
    float rz = s->pos_3d[2] - lis->pos[2];
    float dist = sqrtf(rx * rx + ry * ry + rz * rz);

    float min_d = (lis->min_dist > 1.0f) ? lis->min_dist : 500.0f;
    float max_d = (lis->max_dist > min_d) ? lis->max_dist : 10000.0f;
    float roll  = clampf(lis->rolloff, 0.0f, 10.0f);

    float d_clamp = clampf(dist, min_d, max_d);
    float denom   = min_d + roll * (d_clamp - min_d);
    float atten   = (denom > 1e-3f) ? (min_d / denom) : 1.0f;
    if (dist > max_d)
        atten *= (1.0f - clampf((dist - max_d) / (0.5f * max_d), 0.0f, 1.0f));

    float inv_d = (dist > 1e-3f) ? (1.0f / dist) : 0.0f;
    float x_r   = (rx * lis->right[0] + ry * lis->right[1] + rz * lis->right[2]) * inv_d;
    float z_f   = (rx * lis->fwd[0]   + ry * lis->fwd[1]   + rz * lis->fwd[2])   * inv_d;
    float pan   = clampf(x_r * ((dist < min_d) ? (dist / min_d) : 1.0f), -1.0f, 1.0f);

    if (g_cfg_3d_spatial) {
        float theta = (pan * 0.5f + 0.5f) * VOICE_PI_HALF;
        *out_gl = cosf(theta) * VOICE_SQRT2 * atten * base;
        *out_gr = sinf(theta) * VOICE_SQRT2 * atten * base;
        if (z_f < -0.05f && dist > min_d * 0.5f) {
            float behind = clampf(-z_f, 0.0f, 1.0f);
            float fc = 20000.0f - 13500.0f * behind;
            float alpha = 1.0f - expf(-6.2831853f * fc / (float)((mix_sr > 8000) ? mix_sr : 48000));
            *out_lpf_a = clampf(alpha, 0.25f, 1.0f);
        }
    } else {
        *out_gl = ((pan > 0.0f) ? (1.0f - pan) : 1.0f) * atten * base;
        *out_gr = ((pan < 0.0f) ? (1.0f + pan) : 1.0f) * atten * base;
    }
}

static void voice_mix_callback(float *mix_lr, size_t n_frames, int mix_sr, void *user_ctx)
{
    (void)user_ctx;
    if (n_frames == 0u) return;
    if (InterlockedCompareExchange(&g_vox.has_audio, 0, 0) == 0) return;

    float sr_f = (mix_sr > 8000) ? (float)mix_sr : 48000.0f;
    float smooth_a = 1.0f - expf(-1.0f / (0.005f * sr_f));
    float target_master = aud_vol_compute_voice_master_gain(g_cfg_gain_trim_db);

    EnterCriticalSection(&g_vox.mix_cs);
    if (!g_vox.master_gain_inited) {
        g_vox.cur_master_gain = target_master;
        g_vox.master_gain_inited = 1;
    }

    uint32_t live_mask = 0u;
    int max_slots = g_vox.max_slots;

    for (int i = 0; i < max_slots; i++) {
        voice_slot_t *s = &g_vox.slots[i];
        if (!s->playing || !s->active_clip) continue;

        const voice_clip_t *c = s->active_clip;
        double step = ((double)c->src_sr / (double)sr_f) * s->pitch_ratio;
        int fast_1to1 = (fabs(step - 1.0) < 1e-5);

        float eff_master = g_vox.cur_master_gain + 0.5f * (target_master - g_vox.cur_master_gain);
        float tgt_gl = 0.0f, tgt_gr = 0.0f, lpf_a = 1.0f;
        compute_slot_spatial_gains(s, &g_vox.listener, eff_master, mix_sr,
                                   &tgt_gl, &tgt_gr, &lpf_a);
        if (!s->gain_inited) {
            s->cur_gl = tgt_gl;
            s->cur_gr = tgt_gr;
            s->gain_inited = 1;
        }

        int use_lpf = (lpf_a < 0.99f);
        size_t n_src = c->n_frames;
        int ch = c->channels;
        const float *pcm = c->pcm;

        for (size_t f = 0; f < n_frames; f++) {
            size_t idx = (size_t)s->play_pos;
            if (idx >= n_src) { s->playing = 0; s->finished = 1; break; }

            float sl, sr;
            if (fast_1to1) {
                if (ch == 1) { sl = sr = pcm[idx]; }
                else         { sl = pcm[idx * 2u + 0u]; sr = pcm[idx * 2u + 1u]; }
            } else {
                float frac = (float)(s->play_pos - (double)idx);
                if (ch == 1) { sl = sr = sample_cubic_ch(pcm, n_src, 1, 0, idx, frac); }
                else {
                    sl = sample_cubic_ch(pcm, n_src, 2, 0, idx, frac);
                    sr = sample_cubic_ch(pcm, n_src, 2, 1, idx, frac);
                }
            }
            if (use_lpf) {
                s->lpf_l += lpf_a * (sl - s->lpf_l);
                s->lpf_r += lpf_a * (sr - s->lpf_r);
                sl = s->lpf_l; sr = s->lpf_r;
            }
            s->cur_gl += smooth_a * (tgt_gl - s->cur_gl);
            s->cur_gr += smooth_a * (tgt_gr - s->cur_gr);
            mix_lr[f * 2u + 0u] += sl * s->cur_gl;
            mix_lr[f * 2u + 1u] += sr * s->cur_gr;
            s->play_pos += step;
        }
        if (s->playing) live_mask |= (1u << (uint32_t)i);
    }

    {
        float block_a = 1.0f - expf(-(float)n_frames / (0.005f * sr_f));
        g_vox.cur_master_gain += block_a * (target_master - g_vox.cur_master_gain);
    }

    int any_tail = 0;
    for (uint32_t t = 0; t < VOICE_FADEOUT_TAILS; t++) {
        voice_fadeout_t *ft = &g_vox.tails[t];
        if (!ft->active || !ft->clip) continue;
        const voice_clip_t *c = ft->clip;
        double step = ((double)c->src_sr / (double)sr_f) * ft->pitch_ratio;
        size_t n_src = c->n_frames;
        int ch = c->channels;
        const float *pcm = c->pcm;

        for (size_t f = 0; f < n_frames; f++) {
            size_t idx = (size_t)ft->play_pos;
            if (idx >= n_src || ft->fade_cur <= 1e-4f) {
                ft->active = 0; ft->finished = 1; break;
            }
            float sl = (ch == 1) ? pcm[idx] : pcm[idx * 2u + 0u];
            float sr = (ch == 1) ? sl       : pcm[idx * 2u + 1u];
            float env = ft->fade_cur * ft->fade_cur;
            mix_lr[f * 2u + 0u] += sl * ft->gl * env;
            mix_lr[f * 2u + 1u] += sr * ft->gr * env;
            ft->fade_cur -= ft->fade_step;
            ft->play_pos += step;
        }
        if (ft->active) any_tail = 1;
    }

    InterlockedExchange(&g_aud_vox_playing_mask, (LONG)live_mask);
    if (live_mask == 0u && !any_tail)
        InterlockedExchange(&g_vox.has_audio, 0);
    LeaveCriticalSection(&g_vox.mix_cs);
}

/* ---- Slot Lifecycle (Main Thread Under ctrl_cs) ---- */
static void ensure_voice_bus_on_locked(void)
{
    if (!g_vox.bus_active && aud_out_set_voice_active(1))
        g_vox.bus_active = 1;
}

static void snapshot_listener_from_engine(void)
{
    voice_listener_t lis;
    memset(&lis, 0, sizeof(lis));
    lis.rolloff  = 1.0f;
    lis.min_dist = 500.0f;
    lis.max_dist = 10000.0f;

    if (sm5_is_valid_ptr(g_vox.p_vmgr)) {
        float md = *(const float *)(g_vox.p_vmgr + SM5_OFF_VMGR_MIN_DIST);
        float xd = *(const float *)(g_vox.p_vmgr + SM5_OFF_VMGR_MAX_DIST);
        if (md > 1.0f && md < 1e7f) lis.min_dist = md;
        if (xd > md   && xd < 1e8f) lis.max_dist = xd;
    }

    if (g_va.audio.dat_sound_dev_tbl) {
        const uint8_t *sdev = *(const uint8_t * const *)g_va.audio.dat_sound_dev_tbl;
        if (sm5_is_valid_ptr(sdev)) {
            const uint8_t *core = *(const uint8_t * const *)(sdev + SM5_OFF_SDEV_CORE);
            if (sm5_is_valid_ptr(core)) {
                const float *pos = (const float *)(core + SM5_OFF_CORE_LISTENER_POS);
                const float *fwd = (const float *)(core + SM5_OFF_CORE_LISTENER_FWD);
                const float *top = (const float *)(core + SM5_OFF_CORE_LISTENER_TOP);
                float roll = *(const float *)(core + SM5_OFF_CORE_ROLLOFF);

                float flen = sqrtf(fwd[0]*fwd[0] + fwd[1]*fwd[1] + fwd[2]*fwd[2]);
                if (flen > 1e-4f) {
                    float fx = fwd[0] / flen, fy = fwd[1] / flen, fz = fwd[2] / flen;
                    float rx = fy * top[2] - fz * top[1];
                    float ry = fz * top[0] - fx * top[2];
                    float rz = fx * top[1] - fy * top[0];
                    float rlen = sqrtf(rx*rx + ry*ry + rz*rz);
                    if (rlen > 1e-4f) {
                        lis.pos[0]   = pos[0]; lis.pos[1] = pos[1]; lis.pos[2] = pos[2];
                        lis.fwd[0]   = fx;     lis.fwd[1] = fy;     lis.fwd[2] = fz;
                        lis.right[0] = rx / rlen;
                        lis.right[1] = ry / rlen;
                        lis.right[2] = rz / rlen;
                        if (roll >= 0.0f && roll <= 10.0f) lis.rolloff = roll;
                        lis.valid = 1;
                    }
                }
            }
        }
    }

    EnterCriticalSection(&g_vox.mix_cs);
    g_vox.listener = lis;
    LeaveCriticalSection(&g_vox.mix_cs);
}

static uint8_t *vmgr_slot_ptr(uint8_t *p_vmgr, uint32_t slot_idx)
{
    if (!sm5_is_valid_ptr(p_vmgr) || slot_idx > 1u) return NULL;
    return p_vmgr + SM5_OFF_VMGR_SLOT0_BASE + slot_idx * SM5_OFF_VMGR_SLOT_STRIDE;
}

static void reclaim_finished_tails_locked(void)
{
    voice_clip_t *to_free[VOICE_FADEOUT_TAILS];
    uint32_t n_free = 0u;

    EnterCriticalSection(&g_vox.mix_cs);
    for (uint32_t t = 0; t < VOICE_FADEOUT_TAILS; t++) {
        if (!g_vox.tails[t].active && g_vox.tails[t].clip) {
            to_free[n_free++] = g_vox.tails[t].clip;
            g_vox.tails[t].clip = NULL;
            g_vox.tails[t].finished = 0;
        }
    }
    LeaveCriticalSection(&g_vox.mix_cs);

    for (uint32_t i = 0; i < n_free; i++) clip_release(to_free[i]);
}

static void stop_slot_locked(uint32_t slot_idx, int with_fadeout)
{
    if (slot_idx >= (uint32_t)g_vox.max_slots) return;
    voice_slot_t *s = &g_vox.slots[slot_idx];
    voice_clip_t *drop_ready = NULL, *drop_active = NULL, *drop_tail = NULL;

    EnterCriticalSection(&g_vox.job_cs);
    s->generation++;
    s->state        = VSLOT_IDLE;
    s->voice_id     = -1;
    s->params_ready = 0;
    s->load_failed  = 0;
    drop_ready      = s->ready_clip;
    s->ready_clip   = NULL;
    LeaveCriticalSection(&g_vox.job_cs);

    int mix_sr = aud_out_get_mix_sample_rate();
    float fade_samples = (float)mix_sr * ((float)VOICE_FADEOUT_MS / 1000.0f);
    if (fade_samples < 32.0f) fade_samples = 32.0f;

    EnterCriticalSection(&g_vox.mix_cs);
    if (s->active_clip) {
        if (with_fadeout && s->playing && s->play_pos < (double)s->active_clip->n_frames &&
            (s->cur_gl > 1e-4f || s->cur_gr > 1e-4f)) {
            uint32_t best_t = 0u;
            float best_f = 2.0f;
            for (uint32_t t = 0; t < VOICE_FADEOUT_TAILS; t++) {
                if (!g_vox.tails[t].active) { best_t = t; break; }
                if (g_vox.tails[t].fade_cur < best_f) { best_f = g_vox.tails[t].fade_cur; best_t = t; }
            }
            drop_tail = g_vox.tails[best_t].clip;
            g_vox.tails[best_t].clip        = s->active_clip;
            g_vox.tails[best_t].play_pos    = s->play_pos;
            g_vox.tails[best_t].pitch_ratio = s->pitch_ratio;
            g_vox.tails[best_t].gl          = s->cur_gl;
            g_vox.tails[best_t].gr          = s->cur_gr;
            g_vox.tails[best_t].fade_cur    = 1.0f;
            g_vox.tails[best_t].fade_step   = 1.0f / fade_samples;
            g_vox.tails[best_t].active      = 1;
            g_vox.tails[best_t].finished    = 0;
            InterlockedExchange(&g_vox.has_audio, 1);
        } else {
            drop_active = s->active_clip;
        }
        s->active_clip = NULL;
    }
    s->playing  = 0;
    s->finished = 0;
    InterlockedExchange(&g_aud_vox_playing_mask, g_aud_vox_playing_mask & ~(LONG)(1u << slot_idx));
    LeaveCriticalSection(&g_vox.mix_cs);

    if (slot_idx < 2u && sm5_is_valid_ptr(g_vox.p_vmgr)) {
        uint8_t *vs = vmgr_slot_ptr(g_vox.p_vmgr, slot_idx);
        if (vs) {
            *(uint32_t *)(vs + SM5_OFF_VSLOT_FLAGS) &= ~(2u | 4u | 8u);
            *(int32_t  *)(vs + SM5_OFF_VSLOT_VOICE_ID) = -1;
        }
    }

    if (drop_ready)  clip_release(drop_ready);
    if (drop_active) clip_release(drop_active);
    if (drop_tail)   clip_release(drop_tail);
}

static void start_slot_playback_locked(uint32_t slot_idx, voice_clip_t *clip)
{
    voice_slot_t *s = &g_vox.slots[slot_idx];
    double pitch = (double)clampf(s->pitch_oct, -2.0f, 1.0f);
    s->pitch_ratio = pow(2.0, pitch);
    s->start_seq   = ++g_vox.seq_counter;

    voice_clip_t *old_active = NULL;
    EnterCriticalSection(&g_vox.mix_cs);
    old_active     = s->active_clip;
    s->active_clip = clip;
    s->play_pos    = 0.0;
    s->playing     = 1;
    s->finished    = 0;
    s->gain_inited = 0;
    s->lpf_l       = 0.0f;
    s->lpf_r       = 0.0f;
    InterlockedExchange(&g_aud_vox_playing_mask, g_aud_vox_playing_mask | (LONG)(1u << slot_idx));
    InterlockedExchange(&g_vox.has_audio, 1);
    LeaveCriticalSection(&g_vox.mix_cs);

    g_vox.idle_ticks = 0u;
    EnterCriticalSection(&g_vox.job_cs);
    s->state = VSLOT_PLAYING;
    LeaveCriticalSection(&g_vox.job_cs);

    ensure_voice_bus_on_locked();
    if (old_active) clip_release(old_active);
}

static int lookup_voice_archive_entry(uint32_t voice_id, uint32_t *out_off, uint32_t *out_sz)
{
    if (!g_vox.p_idx_tbl || voice_id >= g_vox.voice_count) return 0;
    *out_off = g_vox.p_idx_tbl[2u + voice_id * 2u + 0u];
    *out_sz  = g_vox.p_idx_tbl[2u + voice_id * 2u + 1u];
    return (*out_sz > 0u);
}

static int alloc_expanded_slot_locked(int is_3d, int high_prio)
{
    int max_s = g_vox.max_slots;
    int first = (max_s >= 3) ? 1 : 0;

    if (max_s >= 3) {
        for (int i = 2; i < max_s; i++)
            if (g_vox.slots[i].state == VSLOT_IDLE) return i;
    }
    for (int i = first; i < max_s; i++)
        if (g_vox.slots[i].state == VSLOT_IDLE) return i;

    int victim = -1, victim_score = 0x7FFFFFFF;
    uint32_t victim_seq = 0xFFFFFFFFu;
    int my_score = (!is_3d ? 2 : 0) + (high_prio ? 1 : 0);

    for (int i = first; i < max_s; i++) {
        int s_score = (!g_vox.slots[i].is_3d ? 2 : 0) + (g_vox.slots[i].high_prio ? 1 : 0);
        if (s_score > my_score) continue;
        if (s_score < victim_score ||
            (s_score == victim_score && g_vox.slots[i].start_seq < victim_seq)) {
            victim_score = s_score;
            victim_seq   = g_vox.slots[i].start_seq;
            victim       = i;
        }
    }
    if (victim >= 0) stop_slot_locked((uint32_t)victim, 1);
    return victim;
}

static void voice_bind_manager_locked(uint8_t *p_vmgr)
{
    if (!sm5_is_valid_ptr(p_vmgr)) return;

    g_vox.p_vmgr = p_vmgr;
    const uint8_t *p_sp = *(const uint8_t * const *)(p_vmgr + SM5_OFF_VMGR_STREAM_PLAYER);
    if (sm5_is_valid_ptr(p_sp))
        g_aud_vox_ims_player = *(const uintptr_t *)(p_sp + 0x0Cu);

    const uint32_t *tbl = *(const uint32_t * const *)(p_vmgr + SM5_OFF_VMGR_INDEX_TABLE);
    if (sm5_is_valid_ptr(tbl)) {
        uint32_t cnt = tbl[0];
        if (cnt > 0u && cnt <= 65536u) {
            g_vox.p_idx_tbl   = tbl;
            g_vox.voice_count = cnt;
        }
    }

    open_archive_handles();
    scan_voice_overrides();

    *(int32_t *)(p_vmgr + SM5_OFF_VMGR_ASYNC_LINK_ID) = g_vox.idle_link_id;
    *(uint8_t *)(p_vmgr + SM5_OFF_VMGR_ASYNC_FAIL)    = 0;
    g_vox.bound = 1;

    SM5_LOGI("voice", "Bound CVoiceManager=%p ims_player=0x%08X count=%u max_slots=%d",
             (void *)p_vmgr, (unsigned)g_aud_vox_ims_player,
             (unsigned)g_vox.voice_count, g_vox.max_slots);
}

/* ---- C Hook Callbacks ---- */
void __cdecl __attribute__((used, noinline)) aud_vox_c_after_load_bank(uint8_t *p_vmgr)
    __asm__("_aud_vox_c_after_load_bank");
void __cdecl __attribute__((used, noinline)) aud_vox_c_after_load_bank(uint8_t *p_vmgr)
{
    if (!g_vox.cs_ready || !sm5_is_valid_ptr(p_vmgr)) return;
    EnterCriticalSection(&g_vox.ctrl_cs);
    voice_bind_manager_locked(p_vmgr);
    LeaveCriticalSection(&g_vox.ctrl_cs);
}

void __cdecl __attribute__((used, noinline)) aud_vox_c_before_release(uint8_t *p_vmgr)
    __asm__("_aud_vox_c_before_release");
void __cdecl __attribute__((used, noinline)) aud_vox_c_before_release(uint8_t *p_vmgr)
{
    (void)p_vmgr;
    if (!g_vox.cs_ready) return;
    EnterCriticalSection(&g_vox.ctrl_cs);
    for (int i = 0; i < g_vox.max_slots; i++) stop_slot_locked((uint32_t)i, 0);
    reclaim_finished_tails_locked();
    if (g_vox.bus_active) { aud_out_set_voice_active(0); g_vox.bus_active = 0; }
    EnterCriticalSection(&g_vox.io_cs);
    if (g_vox.h_linkdata != INVALID_HANDLE_VALUE) { CloseHandle(g_vox.h_linkdata); g_vox.h_linkdata = INVALID_HANDLE_VALUE; }
    if (g_vox.h_voice_ext != INVALID_HANDLE_VALUE) { CloseHandle(g_vox.h_voice_ext); g_vox.h_voice_ext = INVALID_HANDLE_VALUE; }
    g_vox.stock_direct_ok = 0;
    LeaveCriticalSection(&g_vox.io_cs);
    g_vox.p_vmgr      = NULL;
    g_vox.p_idx_tbl   = NULL;
    g_vox.voice_count = 0u;
    g_vox.bound       = 0;
    g_aud_vox_ims_player = 0u;
    InterlockedExchange(&g_aud_vox_playing_mask, 0);
    LeaveCriticalSection(&g_vox.ctrl_cs);
    lru_clear();
    SM5_LOGD("voice", "ReleaseBank stopped all slots");
}

uint32_t __cdecl __attribute__((used, noinline)) aud_vox_c_submit_stream(uint32_t slot_idx,
                                                                         uint8_t *p_vmgr,
                                                                         uint32_t voice_id)
    __asm__("_aud_vox_c_submit_stream");
uint32_t __cdecl __attribute__((used, noinline)) aud_vox_c_submit_stream(uint32_t slot_idx,
                                                                         uint8_t *p_vmgr,
                                                                         uint32_t voice_id)
{
    if (!g_vox.cs_ready || !sm5_is_valid_ptr(p_vmgr) || slot_idx > 1u) return 0u;

    EnterCriticalSection(&g_vox.ctrl_cs);
    if (!g_vox.bound) voice_bind_manager_locked(p_vmgr);
    if (voice_id >= g_vox.voice_count) { LeaveCriticalSection(&g_vox.ctrl_cs); return 0u; }

    uint32_t arch_off = 0u, arch_sz = 0u;
    int has_override = (lookup_voice_override(voice_id) != NULL);
    if (!lookup_voice_archive_entry(voice_id, &arch_off, &arch_sz) && !has_override) {
        LeaveCriticalSection(&g_vox.ctrl_cs);
        return 0u;
    }

    stop_slot_locked(slot_idx, 1);

    voice_slot_t *s = &g_vox.slots[slot_idx];
    voice_clip_t *cached = lru_lookup(voice_id);

    EnterCriticalSection(&g_vox.job_cs);
    uint32_t gen    = ++s->generation;
    s->state        = VSLOT_LOADING;
    s->voice_id     = (int32_t)voice_id;
    s->params_ready = 0;
    s->load_failed  = 0;
    s->ready_clip   = cached;
    LeaveCriticalSection(&g_vox.job_cs);

    if (!cached)
        enqueue_decode_job(slot_idx, gen, voice_id, arch_off, arch_sz);

    uint8_t *vs = vmgr_slot_ptr(p_vmgr, slot_idx);
    if (vs) {
        *(uint32_t *)(vs + SM5_OFF_VSLOT_FLAGS)     |= 2u;
        *(uint32_t *)(vs + SM5_OFF_VSLOT_ENTRY_SIZE) = arch_sz;
        *(int32_t  *)(vs + SM5_OFF_VSLOT_VOICE_ID)   = (int32_t)voice_id;
    }
    LeaveCriticalSection(&g_vox.ctrl_cs);
    return 1u;
}

uint32_t __cdecl __attribute__((used, noinline)) aud_vox_c_play_2d(uint32_t voice_id, uint32_t b_flag16,
                                                                   float vol, float pan, float pitch)
    __asm__("_aud_vox_c_play_2d");
uint32_t __cdecl __attribute__((used, noinline)) aud_vox_c_play_2d(uint32_t voice_id, uint32_t b_flag16,
                                                                   float vol, float pan, float pitch)
{
    uint8_t *p_vmgr = g_va.audio.dat_voice_mgr_ptr ? *(uint8_t **)g_va.audio.dat_voice_mgr_ptr : NULL;
    if (!g_vox.cs_ready || !sm5_is_valid_ptr(p_vmgr)) return 0u;

    EnterCriticalSection(&g_vox.ctrl_cs);
    if (!g_vox.bound) voice_bind_manager_locked(p_vmgr);
    if (voice_id >= g_vox.voice_count) { LeaveCriticalSection(&g_vox.ctrl_cs); return 0u; }

    uint32_t arch_off = 0u, arch_sz = 0u;
    int has_override = (lookup_voice_override(voice_id) != NULL);
    if (!lookup_voice_archive_entry(voice_id, &arch_off, &arch_sz) && !has_override) {
        LeaveCriticalSection(&g_vox.ctrl_cs);
        return 0u;
    }

    int slot_idx = alloc_expanded_slot_locked(0, (b_flag16 != 0u));
    if (slot_idx < 0) { LeaveCriticalSection(&g_vox.ctrl_cs); return 0u; }

    voice_slot_t *s = &g_vox.slots[slot_idx];
    s->is_3d     = 0;
    s->high_prio = (b_flag16 != 0u) ? 1 : 0;
    s->vol       = vol;
    s->pan_2d    = pan;
    s->pitch_oct = pitch;

    voice_clip_t *cached = lru_lookup(voice_id);
    if (cached) {
        EnterCriticalSection(&g_vox.job_cs);
        s->generation++;
        s->voice_id     = (int32_t)voice_id;
        s->params_ready = 1;
        s->load_failed  = 0;
        LeaveCriticalSection(&g_vox.job_cs);

        if (slot_idx < 2) {
            uint8_t *vs = vmgr_slot_ptr(p_vmgr, (uint32_t)slot_idx);
            if (vs) {
                uint32_t fl = *(uint32_t *)(vs + SM5_OFF_VSLOT_FLAGS);
                fl = (fl & ~(1u | 2u | 8u | 16u)) | 4u | (s->high_prio ? 16u : 0u);
                *(uint32_t *)(vs + SM5_OFF_VSLOT_FLAGS)      = fl;
                *(uint32_t *)(vs + SM5_OFF_VSLOT_ENTRY_SIZE) = arch_sz;
                *(int32_t  *)(vs + SM5_OFF_VSLOT_VOICE_ID)   = (int32_t)voice_id;
                *(float    *)(vs + SM5_OFF_VSLOT_VOLUME)     = vol;
                *(float    *)(vs + SM5_OFF_VSLOT_PITCH)      = pitch;
                *(float    *)(vs + SM5_OFF_VSLOT_PAN_OR_POS) = pan;
            }
        }
        start_slot_playback_locked((uint32_t)slot_idx, cached);
    } else {
        EnterCriticalSection(&g_vox.job_cs);
        uint32_t gen    = ++s->generation;
        s->state        = VSLOT_LOADING;
        s->voice_id     = (int32_t)voice_id;
        s->params_ready = 1;
        s->load_failed  = 0;
        s->ready_clip   = NULL;
        LeaveCriticalSection(&g_vox.job_cs);

        if (slot_idx < 2) {
            uint8_t *vs = vmgr_slot_ptr(p_vmgr, (uint32_t)slot_idx);
            if (vs) {
                uint32_t fl = *(uint32_t *)(vs + SM5_OFF_VSLOT_FLAGS);
                fl = (fl & ~(1u | 8u | 16u)) | 2u | (s->high_prio ? 16u : 0u);
                *(uint32_t *)(vs + SM5_OFF_VSLOT_FLAGS)      = fl;
                *(uint32_t *)(vs + SM5_OFF_VSLOT_ENTRY_SIZE) = arch_sz;
                *(int32_t  *)(vs + SM5_OFF_VSLOT_VOICE_ID)   = (int32_t)voice_id;
                *(float    *)(vs + SM5_OFF_VSLOT_VOLUME)     = vol;
                *(float    *)(vs + SM5_OFF_VSLOT_PITCH)      = pitch;
                *(float    *)(vs + SM5_OFF_VSLOT_PAN_OR_POS) = pan;
            }
        }
        enqueue_decode_job((uint32_t)slot_idx, gen, voice_id, arch_off, arch_sz);
    }

    LeaveCriticalSection(&g_vox.ctrl_cs);
    return 1u;
}

uint32_t __cdecl __attribute__((used, noinline)) aud_vox_c_play_3d(uint32_t voice_id, const float *p_pos4,
                                                                   float vol, float pitch)
    __asm__("_aud_vox_c_play_3d");
uint32_t __cdecl __attribute__((used, noinline)) aud_vox_c_play_3d(uint32_t voice_id, const float *p_pos4,
                                                                   float vol, float pitch)
{
    uint8_t *p_vmgr = g_va.audio.dat_voice_mgr_ptr ? *(uint8_t **)g_va.audio.dat_voice_mgr_ptr : NULL;
    if (!g_vox.cs_ready || !sm5_is_valid_ptr(p_vmgr) || !sm5_is_valid_ptr(p_pos4)) return 0u;

    EnterCriticalSection(&g_vox.ctrl_cs);
    if (!g_vox.bound) voice_bind_manager_locked(p_vmgr);
    if (voice_id >= g_vox.voice_count) { LeaveCriticalSection(&g_vox.ctrl_cs); return 0u; }

    uint32_t arch_off = 0u, arch_sz = 0u;
    int has_override = (lookup_voice_override(voice_id) != NULL);
    if (!lookup_voice_archive_entry(voice_id, &arch_off, &arch_sz) && !has_override) {
        LeaveCriticalSection(&g_vox.ctrl_cs);
        return 0u;
    }

    int slot_idx = alloc_expanded_slot_locked(1, 0);
    if (slot_idx < 0) { LeaveCriticalSection(&g_vox.ctrl_cs); return 0u; }

    voice_slot_t *s = &g_vox.slots[slot_idx];
    s->is_3d     = 1;
    s->high_prio = 0;
    s->vol       = vol;
    s->pitch_oct = pitch;
    s->pos_3d[0] = p_pos4[0];
    s->pos_3d[1] = p_pos4[1];
    s->pos_3d[2] = p_pos4[2];

    voice_clip_t *cached = lru_lookup(voice_id);
    if (cached) {
        EnterCriticalSection(&g_vox.job_cs);
        s->generation++;
        s->voice_id     = (int32_t)voice_id;
        s->params_ready = 1;
        s->load_failed  = 0;
        LeaveCriticalSection(&g_vox.job_cs);

        if (slot_idx < 2) {
            uint8_t *vs = vmgr_slot_ptr(p_vmgr, (uint32_t)slot_idx);
            if (vs) {
                uint32_t fl = *(uint32_t *)(vs + SM5_OFF_VSLOT_FLAGS);
                fl = (fl & ~(2u | 8u)) | 1u | 4u;
                *(uint32_t *)(vs + SM5_OFF_VSLOT_FLAGS)      = fl;
                *(uint32_t *)(vs + SM5_OFF_VSLOT_ENTRY_SIZE) = arch_sz;
                *(int32_t  *)(vs + SM5_OFF_VSLOT_VOICE_ID)   = (int32_t)voice_id;
                *(float    *)(vs + SM5_OFF_VSLOT_VOLUME)     = vol;
                *(float    *)(vs + SM5_OFF_VSLOT_PITCH)      = pitch;
                memcpy(vs + SM5_OFF_VSLOT_PAN_OR_POS, p_pos4, 16u);
            }
        }
        start_slot_playback_locked((uint32_t)slot_idx, cached);
    } else {
        EnterCriticalSection(&g_vox.job_cs);
        uint32_t gen    = ++s->generation;
        s->state        = VSLOT_LOADING;
        s->voice_id     = (int32_t)voice_id;
        s->params_ready = 1;
        s->load_failed  = 0;
        s->ready_clip   = NULL;
        LeaveCriticalSection(&g_vox.job_cs);

        if (slot_idx < 2) {
            uint8_t *vs = vmgr_slot_ptr(p_vmgr, (uint32_t)slot_idx);
            if (vs) {
                uint32_t fl = *(uint32_t *)(vs + SM5_OFF_VSLOT_FLAGS);
                fl = (fl & ~8u) | 1u | 2u;
                *(uint32_t *)(vs + SM5_OFF_VSLOT_FLAGS)      = fl;
                *(uint32_t *)(vs + SM5_OFF_VSLOT_ENTRY_SIZE) = arch_sz;
                *(int32_t  *)(vs + SM5_OFF_VSLOT_VOICE_ID)   = (int32_t)voice_id;
                *(float    *)(vs + SM5_OFF_VSLOT_VOLUME)     = vol;
                *(float    *)(vs + SM5_OFF_VSLOT_PITCH)      = pitch;
                memcpy(vs + SM5_OFF_VSLOT_PAN_OR_POS, p_pos4, 16u);
            }
        }
        enqueue_decode_job((uint32_t)slot_idx, gen, voice_id, arch_off, arch_sz);
    }

    LeaveCriticalSection(&g_vox.ctrl_cs);
    return 1u;
}

void __cdecl __attribute__((used, noinline)) aud_vox_c_update_slots(uint8_t *p_vmgr)
    __asm__("_aud_vox_c_update_slots");
void __cdecl __attribute__((used, noinline)) aud_vox_c_update_slots(uint8_t *p_vmgr)
{
    if (!g_vox.cs_ready || !sm5_is_valid_ptr(p_vmgr)) return;

    EnterCriticalSection(&g_vox.ctrl_cs);
    if (!g_vox.bound) voice_bind_manager_locked(p_vmgr);

    snapshot_listener_from_engine();
    reclaim_finished_tails_locked();

    int max_s = g_vox.max_slots;
    for (int i = 0; i < max_s; i++) {
        voice_slot_t *s = &g_vox.slots[i];
        uint8_t *vs = (i < 2) ? vmgr_slot_ptr(p_vmgr, (uint32_t)i) : NULL;

        if (vs && ((*(uint32_t *)(vs + SM5_OFF_VSLOT_FLAGS)) & 8u) != 0u)
            continue;

        if (s->state == VSLOT_LOADING) {
            voice_clip_t *ready = NULL;
            int failed = 0;
            EnterCriticalSection(&g_vox.job_cs);
            ready  = s->ready_clip;
            failed = s->load_failed;
            if (ready) s->ready_clip = NULL;
            LeaveCriticalSection(&g_vox.job_cs);

            if (ready) {
                if (!s->params_ready && vs) {
                    uint32_t fl  = *(uint32_t *)(vs + SM5_OFF_VSLOT_FLAGS);
                    s->is_3d     = (fl & 1u) ? 1 : 0;
                    s->high_prio = (fl & 16u) ? 1 : 0;
                    s->vol       = *(float *)(vs + SM5_OFF_VSLOT_VOLUME);
                    s->pitch_oct = *(float *)(vs + SM5_OFF_VSLOT_PITCH);
                    if (s->is_3d) {
                        const float *p3 = (const float *)(vs + SM5_OFF_VSLOT_PAN_OR_POS);
                        s->pos_3d[0] = p3[0]; s->pos_3d[1] = p3[1]; s->pos_3d[2] = p3[2];
                    } else {
                        s->pan_2d = *(float *)(vs + SM5_OFF_VSLOT_PAN_OR_POS);
                    }
                    s->params_ready = 1;
                }
                if (vs) {
                    uint32_t fl = *(uint32_t *)(vs + SM5_OFF_VSLOT_FLAGS);
                    *(uint32_t *)(vs + SM5_OFF_VSLOT_FLAGS) = (fl & ~2u) | 4u;
                }
                start_slot_playback_locked((uint32_t)i, ready);
            } else if (failed) {
                stop_slot_locked((uint32_t)i, 0);
            }
        } else if (s->state == VSLOT_PLAYING) {
            int done = 0;
            voice_clip_t *drop_clip = NULL;
            EnterCriticalSection(&g_vox.mix_cs);
            if (!s->playing || s->finished) {
                done = 1;
                drop_clip = s->active_clip;
                s->active_clip = NULL;
                s->playing     = 0;
                s->finished    = 0;
            }
            LeaveCriticalSection(&g_vox.mix_cs);

            if (done) {
                EnterCriticalSection(&g_vox.job_cs);
                s->state        = VSLOT_IDLE;
                s->voice_id     = -1;
                s->params_ready = 0;
                LeaveCriticalSection(&g_vox.job_cs);
                if (vs) {
                    *(uint32_t *)(vs + SM5_OFF_VSLOT_FLAGS) &= ~(2u | 4u);
                    *(int32_t  *)(vs + SM5_OFF_VSLOT_VOICE_ID) = -1;
                }
                if (drop_clip) clip_release(drop_clip);
            }
        }
    }

    if (g_vox.bus_active) {
        int any_busy = (InterlockedCompareExchange(&g_vox.has_audio, 0, 0) != 0);
        if (!any_busy) {
            for (int i = 0; i < max_s; i++)
                if (g_vox.slots[i].state != VSLOT_IDLE) { any_busy = 1; break; }
        }
        if (any_busy) {
            g_vox.idle_ticks = 0u;
        } else if (++g_vox.idle_ticks > 120u) {
            aud_out_set_voice_active(0);
            g_vox.bus_active = 0;
            g_vox.idle_ticks = 0u;
        }
    }
    LeaveCriticalSection(&g_vox.ctrl_cs);
}

void __cdecl __attribute__((used, noinline)) aud_vox_c_stop_slot(uint32_t slot_idx, uint8_t *p_vmgr)
    __asm__("_aud_vox_c_stop_slot");
void __cdecl __attribute__((used, noinline)) aud_vox_c_stop_slot(uint32_t slot_idx, uint8_t *p_vmgr)
{
    (void)p_vmgr;
    if (!g_vox.cs_ready) return;
    EnterCriticalSection(&g_vox.ctrl_cs);
    stop_slot_locked(slot_idx, 1);
    LeaveCriticalSection(&g_vox.ctrl_cs);
}

void __cdecl __attribute__((used, noinline)) aud_vox_c_stop_all(uint8_t *p_vmgr)
    __asm__("_aud_vox_c_stop_all");
void __cdecl __attribute__((used, noinline)) aud_vox_c_stop_all(uint8_t *p_vmgr)
{
    (void)p_vmgr;
    if (!g_vox.cs_ready) return;
    EnterCriticalSection(&g_vox.ctrl_cs);
    for (int i = 0; i < g_vox.max_slots; i++) stop_slot_locked((uint32_t)i, 1);
    LeaveCriticalSection(&g_vox.ctrl_cs);
}

void __cdecl __attribute__((used, noinline)) aud_vox_c_cancel_async(uint32_t slot_idx, uint8_t *p_vmgr)
    __asm__("_aud_vox_c_cancel_async");
void __cdecl __attribute__((used, noinline)) aud_vox_c_cancel_async(uint32_t slot_idx, uint8_t *p_vmgr)
{
    if (!g_vox.cs_ready) return;
    EnterCriticalSection(&g_vox.ctrl_cs);
    if (slot_idx < (uint32_t)g_vox.max_slots && g_vox.slots[slot_idx].state == VSLOT_LOADING)
        stop_slot_locked(slot_idx, 0);
    if (sm5_is_valid_ptr(p_vmgr)) {
        *(int32_t *)(p_vmgr + SM5_OFF_VMGR_ASYNC_LINK_ID) = g_vox.idle_link_id;
        *(uint8_t *)(p_vmgr + SM5_OFF_VMGR_ASYNC_FAIL)    = 0;
    }
    LeaveCriticalSection(&g_vox.ctrl_cs);
}

void __cdecl __attribute__((used, noinline)) aud_vox_c_set_master_vol(float f_scale, uint8_t *p_vmgr)
    __asm__("_aud_vox_c_set_master_vol");
void __cdecl __attribute__((used, noinline)) aud_vox_c_set_master_vol(float f_scale, uint8_t *p_vmgr)
{
    if (sm5_is_valid_ptr(p_vmgr))
        *(float *)(p_vmgr + SM5_OFF_VMGR_MASTER_VOL) = f_scale;
}

/* ---- Naked x86 Assembly Stubs (IDA CFG + depth<=10 LTCG: 0 live XMM conflicts) ---- */
extern void aud_stub_vox_load_bank(void);
extern void aud_stub_vox_release(void);
extern void aud_stub_vox_update(void);
extern void aud_stub_vox_stop_slot(void);
extern void aud_stub_vox_stop_all(void);
extern void aud_stub_vox_set_mvol(void);
extern void aud_stub_vox_cancel(void);
extern void aud_stub_vox_submit(void);
extern void aud_stub_vox_play_2d(void);
extern void aud_stub_vox_play_3d(void);
extern void aud_stub_vox_get_entry(void);

__asm__(
    ".globl _aud_stub_vox_load_bank\n"
    "_aud_stub_vox_load_bank:\n"
    "  mov  eax, [esp+4]\n"
    "  push eax\n"
    "  push eax\n"
    "  call dword ptr [_g_aud_vox_tramp_load_bank]\n"
    "  pop  edx\n"
    "  push eax\n"
    "  push ecx\n"
    "  push edx\n"
    "  call _aud_vox_c_after_load_bank\n"
    "  add  esp, 4\n"
    "  pop  ecx\n"
    "  pop  eax\n"
    "  ret  4\n"

    ".globl _aud_stub_vox_release\n"
    "_aud_stub_vox_release:\n"
    "  mov  eax, [esp+4]\n"
    "  push eax\n"
    "  push ecx\n"
    "  push edx\n"
    "  push eax\n"
    "  call _aud_vox_c_before_release\n"
    "  add  esp, 4\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  pop  eax\n"
    "  jmp  dword ptr [_g_aud_vox_tramp_release]\n"

    ".globl _aud_stub_vox_update\n"
    "_aud_stub_vox_update:\n"
    "  mov  eax, [esp+4]\n"
    "  push ecx\n"
    "  push edx\n"
    "  push eax\n"
    "  call _aud_vox_c_update_slots\n"
    "  add  esp, 4\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  xor  eax, eax\n"
    "  ret  4\n"

    ".globl _aud_stub_vox_stop_slot\n"
    "_aud_stub_vox_stop_slot:\n"
    "  push ecx\n"
    "  push edx\n"
    "  push ecx\n"
    "  push eax\n"
    "  call _aud_vox_c_stop_slot\n"
    "  add  esp, 8\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  mov  al, 1\n"
    "  ret\n"

    ".globl _aud_stub_vox_stop_all\n"
    "_aud_stub_vox_stop_all:\n"
    "  push ecx\n"
    "  push edx\n"
    "  push eax\n"
    "  call _aud_vox_c_stop_all\n"
    "  add  esp, 4\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  mov  al, 1\n"
    "  ret\n"

    ".globl _aud_stub_vox_set_mvol\n"
    "_aud_stub_vox_set_mvol:\n"
    "  mov  eax, [esp+4]\n"
    "  push ecx\n"
    "  push edx\n"
    "  push eax\n"
    "  sub  esp, 4\n"
    "  movss dword ptr [esp], xmm0\n"
    "  call _aud_vox_c_set_master_vol\n"
    "  add  esp, 8\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  mov  al, 1\n"
    "  ret  4\n"

    ".globl _aud_stub_vox_cancel\n"
    "_aud_stub_vox_cancel:\n"
    "  push ecx\n"
    "  push edx\n"
    "  push edi\n"
    "  push eax\n"
    "  call _aud_vox_c_cancel_async\n"
    "  add  esp, 8\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  xor  eax, eax\n"
    "  ret\n"

    ".globl _aud_stub_vox_submit\n"
    "_aud_stub_vox_submit:\n"
    "  mov  edx, [esp+4]\n"
    "  push ecx\n"
    "  push edx\n"
    "  push esi\n"
    "  push eax\n"
    "  call _aud_vox_c_submit_stream\n"
    "  add  esp, 12\n"
    "  pop  ecx\n"
    "  ret  4\n"

    ".globl _aud_stub_vox_play_2d\n"
    "_aud_stub_vox_play_2d:\n"
    "  jmp  _aud_vox_c_play_2d\n"

    ".globl _aud_stub_vox_play_3d\n"
    "_aud_stub_vox_play_3d:\n"
    "  jmp  _aud_vox_c_play_3d\n"

    ".globl _aud_stub_vox_get_entry\n"
    "_aud_stub_vox_get_entry:\n"
    "  mov  eax, [esp+4]\n"
    "  test eax, eax\n"
    "  jz   .L_aud_vox_ge_pass\n"
    "  cmp  eax, dword ptr [_g_aud_vox_ims_player]\n"
    "  jne  .L_aud_vox_ge_pass\n"
    "  test edi, edi\n"
    "  jz   .L_aud_vox_ge_err\n"
    "  xor  edx, edx\n"
    "  mov  [edi], edx\n"
    "  mov  [edi+4], edx\n"
    "  cmp  ecx, 31\n"
    "  ja   .L_aud_vox_ge_ok\n"
    "  mov  eax, dword ptr [_g_aud_vox_playing_mask]\n"
    "  bt   eax, ecx\n"
    "  jnc  .L_aud_vox_ge_ok\n"
    "  mov  dword ptr [edi], 1\n"
    ".L_aud_vox_ge_ok:\n"
    "  xor  eax, eax\n"
    "  ret  4\n"
    ".L_aud_vox_ge_err:\n"
    "  mov  eax, -5\n"
    "  ret  4\n"
    ".L_aud_vox_ge_pass:\n"
    "  jmp  dword ptr [_g_aud_vox_tramp_get_entry]\n"
);

/* ---- Install / Shutdown ---- */
int aud_voice_install(void)
{
    if (!g_cfg_enable) {
        SM5_LOGI("voice", "Disabled by config (Voice.Enable=0)");
        return 1;
    }
    if (!g_va.audio.fn_voice_load_bank || !g_va.audio.fn_voice_release_bank ||
        !g_va.audio.fn_voice_update_slots || !g_va.audio.fn_voice_stop_slot ||
        !g_va.audio.fn_voice_stop_all || !g_va.audio.fn_voice_set_mvol ||
        !g_va.audio.fn_voice_cancel_async || !g_va.audio.fn_voice_submit_stream ||
        !g_va.audio.fn_voice_play_2d || !g_va.audio.fn_voice_play_3d ||
        !g_va.audio.fn_voice_ims_get_status || !g_va.audio.dat_voice_mgr_ptr) {
        SM5_LOGW("voice", "Voice VAs not populated for this EXE profile -> skipped");
        return 0;
    }
    if (!sm5_codecs_get()) {
        SM5_LOGW("voice", "sm5codecs.dll unavailable -> Voice takeover skipped");
        return 0;
    }

    static const uint8_t e_load[7]   = { 0x6A, 0xFF, 0x68, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t m_seh7[7]   = { 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t e_rel[5]    = { 0x53, 0x8B, 0x5C, 0x24, 0x08 };
    static const uint8_t e_upd[6]    = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8 };
    static const uint8_t e_stops[6]  = { 0x51, 0x83, 0xF8, 0x01, 0x56, 0x57 };
    static const uint8_t e_stopa[6]  = { 0x83, 0xEC, 0x08, 0x53, 0x56, 0x57 };
    static const uint8_t e_mvol[6]   = { 0x53, 0x55, 0x8B, 0x6C, 0x24, 0x0C };
    static const uint8_t e_cancel[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8 };
    static const uint8_t e_submit[6] = { 0x83, 0xEC, 0x0C, 0x53, 0x55, 0x57 };
    static const uint8_t e_play2d[9] = { 0x51, 0x53, 0x56, 0x8B, 0x35, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t m_play2d[9] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t e_play3d[8] = { 0x53, 0x56, 0x8B, 0x35, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t m_play3d[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };

    /* Verify static operands BEFORE creating worker thread, events, or bus callbacks. */
    if (!sm5_hook_verify_abs32_operand(g_va.audio.fn_voice_play_2d, 5, g_va.audio.dat_voice_mgr_ptr) ||
        !sm5_hook_verify_abs32_operand(g_va.audio.fn_voice_play_3d, 4, g_va.audio.dat_voice_mgr_ptr)) {
        SM5_LOGE("voice", "dat_voice_mgr_ptr operand verification failed -> aborting");
        return 0;
    }

    if (!g_vox.cs_ready) {
        const sm5_exe_info_t *exe = sm5_exe_get_info();
        memset(&g_vox, 0, sizeof(g_vox));
        InitializeCriticalSection(&g_vox.ctrl_cs);
        InitializeCriticalSection(&g_vox.mix_cs);
        InitializeCriticalSection(&g_vox.job_cs);
        InitializeCriticalSection(&g_vox.cache_cs);
        InitializeCriticalSection(&g_vox.io_cs);
        g_vox.cs_ready       = 1;
        g_vox.h_linkdata     = INVALID_HANDLE_VALUE;
        g_vox.h_voice_ext    = INVALID_HANDLE_VALUE;
        g_vox.voice_entry_id = (exe && exe->profile && exe->profile->linkdata_voice_id > 0u)
                                   ? exe->profile->linkdata_voice_id : 1570u;
        g_vox.idle_link_id   = (exe && exe->profile && exe->profile->linkdata_entry_count > 0u)
                                   ? (int32_t)exe->profile->linkdata_entry_count : 1571;
        g_vox.max_slots      = g_cfg_max_slots;
        if (g_vox.max_slots < 2) g_vox.max_slots = 2;
        if (g_vox.max_slots > (int)VOICE_MAX_SLOTS) g_vox.max_slots = (int)VOICE_MAX_SLOTS;
        for (uint32_t i = 0; i < VOICE_MAX_SLOTS; i++)
            g_vox.slots[i].voice_id = -1;
    }

    g_vox.ev_job  = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_vox.ev_stop = CreateEventW(NULL, TRUE,  FALSE, NULL);
    if (!g_vox.ev_job || !g_vox.ev_stop) {
        SM5_LOGE("voice", "Failed to create voice worker events");
        aud_voice_shutdown(0);
        return 0;
    }
    InterlockedExchange(&g_vox.worker_run, 1);
    g_vox.worker_thread = CreateThread(NULL, 0, voice_worker_thread, NULL, 0, NULL);
    if (!g_vox.worker_thread) {
        SM5_LOGE("voice", "Failed to create voice decode worker thread");
        aud_voice_shutdown(0);
        return 0;
    }

    aud_out_register_voice_source(voice_mix_callback, NULL);
    aud_vol_set_voice_playing_probe(voice_is_playing_probe);

    int ok = 1;
    ok &= sm5_hook_install_detour(g_va.audio.fn_voice_load_bank, e_load, m_seh7, sizeof(e_load),
                                  (void *)aud_stub_vox_load_bank, &g_aud_vox_tramp_load_bank, "voice.load_bank");
    ok &= sm5_hook_install_detour(g_va.audio.fn_voice_release_bank, e_rel, NULL, sizeof(e_rel),
                                  (void *)aud_stub_vox_release, &g_aud_vox_tramp_release, "voice.release_bank");
    ok &= sm5_hook_install_detour(g_va.audio.fn_voice_update_slots, e_upd, NULL, sizeof(e_upd),
                                  (void *)aud_stub_vox_update, &g_aud_vox_tramp_update, "voice.update_slots");
    ok &= sm5_hook_install_detour(g_va.audio.fn_voice_stop_slot, e_stops, NULL, sizeof(e_stops),
                                  (void *)aud_stub_vox_stop_slot, &g_aud_vox_tramp_stop_slot, "voice.stop_slot");
    ok &= sm5_hook_install_detour(g_va.audio.fn_voice_stop_all, e_stopa, NULL, sizeof(e_stopa),
                                  (void *)aud_stub_vox_stop_all, &g_aud_vox_tramp_stop_all, "voice.stop_all");
    ok &= sm5_hook_install_detour(g_va.audio.fn_voice_set_mvol, e_mvol, NULL, sizeof(e_mvol),
                                  (void *)aud_stub_vox_set_mvol, &g_aud_vox_tramp_set_mvol, "voice.set_mvol");
    ok &= sm5_hook_install_detour(g_va.audio.fn_voice_cancel_async, e_cancel, NULL, sizeof(e_cancel),
                                  (void *)aud_stub_vox_cancel, &g_aud_vox_tramp_cancel, "voice.cancel_async");
    ok &= sm5_hook_install_detour(g_va.audio.fn_voice_submit_stream, e_submit, NULL, sizeof(e_submit),
                                  (void *)aud_stub_vox_submit, &g_aud_vox_tramp_submit, "voice.submit_stream");
    ok &= sm5_hook_install_detour(g_va.audio.fn_voice_play_2d, e_play2d, m_play2d, sizeof(e_play2d),
                                  (void *)aud_stub_vox_play_2d, &g_aud_vox_tramp_play_2d, "voice.play_2d");
    ok &= sm5_hook_install_detour(g_va.audio.fn_voice_play_3d, e_play3d, m_play3d, sizeof(e_play3d),
                                  (void *)aud_stub_vox_play_3d, &g_aud_vox_tramp_play_3d, "voice.play_3d");
    ok &= sm5_hook_install_detour(g_va.audio.fn_voice_ims_get_status, e_load, m_seh7, sizeof(e_load),
                                  (void *)aud_stub_vox_get_entry, &g_aud_vox_tramp_get_entry, "voice.ims_status");

    g_vox.installed = ok;
    if (ok && g_va.audio.dat_voice_mgr_ptr) {
        uint8_t *existing_vmgr = *(uint8_t **)g_va.audio.dat_voice_mgr_ptr;
        if (sm5_is_valid_ptr(existing_vmgr) &&
            *(void **)(existing_vmgr + SM5_OFF_VMGR_INDEX_TABLE) != NULL) {
            EnterCriticalSection(&g_vox.ctrl_cs);
            voice_bind_manager_locked(existing_vmgr);
            LeaveCriticalSection(&g_vox.ctrl_cs);
        }
    }

    SM5_LOGI("voice", "Installed (ok=%d slots=%d trim=%+.1fdB spatial3d=%d ovr='%s')",
             ok, g_vox.max_slots, (double)g_cfg_gain_trim_db, g_cfg_3d_spatial, g_cfg_override_dir);
    return ok;
}

void aud_voice_shutdown(int process_terminating)
{
    if (!g_vox.cs_ready) return;
    if (process_terminating) {
        InterlockedExchange(&g_vox.worker_run, 0);
        InterlockedExchange(&g_aud_vox_playing_mask, 0);
        g_aud_vox_ims_player = 0u;
        g_vox.bus_active     = 0;
        g_vox.installed      = 0;
        g_vox.cs_ready       = 0;
        return;
    }
    aud_vol_set_voice_playing_probe(NULL);
    aud_out_register_voice_source(NULL, NULL);
    g_vox.bus_active = 0;

    InterlockedExchange(&g_vox.worker_run, 0);
    if (g_vox.ev_stop) SetEvent(g_vox.ev_stop);
    if (g_vox.worker_thread) {
        WaitForSingleObject(g_vox.worker_thread, 2000u);
        CloseHandle(g_vox.worker_thread);
        g_vox.worker_thread = NULL;
    }
    if (g_vox.ev_job)  { CloseHandle(g_vox.ev_job);  g_vox.ev_job  = NULL; }
    if (g_vox.ev_stop) { CloseHandle(g_vox.ev_stop); g_vox.ev_stop = NULL; }

    EnterCriticalSection(&g_vox.ctrl_cs);
    for (int i = 0; i < g_vox.max_slots; i++) stop_slot_locked((uint32_t)i, 0);
    reclaim_finished_tails_locked();
    EnterCriticalSection(&g_vox.io_cs);
    if (g_vox.h_linkdata != INVALID_HANDLE_VALUE) { CloseHandle(g_vox.h_linkdata); g_vox.h_linkdata = INVALID_HANDLE_VALUE; }
    if (g_vox.h_voice_ext != INVALID_HANDLE_VALUE) { CloseHandle(g_vox.h_voice_ext); g_vox.h_voice_ext = INVALID_HANDLE_VALUE; }
    g_vox.stock_direct_ok = 0;
    LeaveCriticalSection(&g_vox.io_cs);
    if (g_vox.overrides) { free(g_vox.overrides); g_vox.overrides = NULL; g_vox.override_count = 0u; }
    g_aud_vox_ims_player = 0u;
    InterlockedExchange(&g_aud_vox_playing_mask, 0);
    LeaveCriticalSection(&g_vox.ctrl_cs);

    lru_clear();
    DeleteCriticalSection(&g_vox.io_cs);
    DeleteCriticalSection(&g_vox.cache_cs);
    DeleteCriticalSection(&g_vox.job_cs);
    DeleteCriticalSection(&g_vox.mix_cs);
    DeleteCriticalSection(&g_vox.ctrl_cs);
    g_vox.cs_ready = 0;
    SM5_LOGI("voice", "Shutdown");
}
