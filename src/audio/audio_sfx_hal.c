/* ============================================================================
 * audio_sfx_hal.c - Native KslSeDriver HAL Takeover (228 Voices, HRTF, Reverb)
 *
 * Hooks strictly at the KslSeDriver / KslSeManagerCore HAL boundary (5 atomic hooks):
 *   fn_se_mgr_update_params : GG_KslSeManagerCore_CommitVoiceParams_S258
 *   fn_se_drv_commit_flush  : GG_KslSeDriver_CommitAndFlush_S258
 *   fn_se_mgr_update_states : GG_KslSeManagerCore_UpdateVoiceStates_R258
 *   fn_se_drv_stop_bank     : GG_KslSeDriver_StopBankVoices_S258
 *   fn_se_drv_release       : GG_KslSeDriver_ReleaseBuffers_R258
 *
 * XMM audit (IDA CFG + depth <= 10 LTCG): 0 live XMM conflicts across all 5
 * hooked SE HAL sites -> zero runtime XMM save overhead needed.
 * ============================================================================ */
#include "audio_sfx_hal.h"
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

#define SFX_MAX_VOICES          228u
#define SFX_MAX_WAVES_PER_VOICE 4u
#define SFX_MAX_FADE_TAILS      16u
#define SFX_ITD_BUF_LEN         64u
#define SFX_ITD_BUF_MASK        (SFX_ITD_BUF_LEN - 1u)
#define SFX_OV_LRU_MAX_ENTRIES  64u
#define SFX_OV_LRU_MAX_BYTES    (16u * 1024u * 1024u)
#define SFX_RETIRED_CAP         64u
#define SFX_IDLE_SLEEP_TICKS    120u
#define SFX_MAX_RESOLVERS       8u

#define SFX_PI                  3.14159265358979323846f
#define SFX_INV_32768           (1.0f / 32768.0f)
#define SFX_INV_128             (1.0f / 128.0f)

/* ---- Runtime Parameters ---- */
static int   g_cfg_enable       = 1;
static int   g_cfg_spatial_mode = AUD_SE_SPATIAL_HRTF;
static float g_cfg_reverb_wet   = 0.08f;
static float g_cfg_gain_trim_db = 0.0f;
static char  g_cfg_override_dir[MAX_PATH] = "sfx_overrides";

static const char *const k_spatial_names[] = { "legacy", "stereo3d", "hrtf" };

static const sm5_param_t k_se_params[] = {
    { "SE", "Enable",       "SM5MEDIA_SE",         "Enable SE HAL Takeover",
      "Replace DirectSound8 KslSeDriver with 228-voice Float32 WASAPI + HRTF + reverb",
      SM5_PARAM_BOOL,   SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_enable, 0, 1.0, 0.0, 1.0, 1.0,
      NULL, NULL, 0, "Modules.Audio", NULL, NULL },
    { "SE", "SpatialMode",  "SM5MEDIA_SE_SPATIAL", "3D Spatialization Mode",
      "hrtf = Binaural Woodworth ITD + Brown-Duda ILD, stereo3d = Speaker pan, legacy = Simple pan",
      SM5_PARAM_ENUM,   SM5_APPLY_LIVE,    SM5_PF_NONE, &g_cfg_spatial_mode, 0, 2.0, 0.0, 2.0, 1.0,
      NULL, k_spatial_names, 3, "SE.Enable", NULL, NULL },
    { "SE", "ReverbWet",    "SM5MEDIA_SE_REVERB",  "Battlefield Reverb Wet",
      "Shared Schroeder outdoor battlefield ambience send (0.0 = dry .. 0.5, UI menus always dry)",
      SM5_PARAM_FLOAT,  SM5_APPLY_LIVE,    SM5_PF_NONE, &g_cfg_reverb_wet, 0, 0.08, 0.0, 0.5, 0.01,
      NULL, NULL, 0, "SE.Enable", NULL, NULL },
    { "SE", "GainTrimDb",   "SM5MEDIA_SE_DB",      "SE Loudness Trim (dB)",
      "Overall SE loudness trim (-24..+24 dB, 0 = exact vanilla/combat mix)",
      SM5_PARAM_FLOAT,  SM5_APPLY_LIVE,    SM5_PF_NONE, &g_cfg_gain_trim_db, 0, 0.0, -24.0, 24.0, 0.5,
      NULL, NULL, 0, "SE.Enable", NULL, NULL },
    { "SE", "OverrideDir",  "SM5MEDIA_SE_DIR",     "SE Override Directory",
      "Folder for loose seNNNN.* or bankBB_progPP.* HD overrides",
      SM5_PARAM_STRING, SM5_APPLY_RESTART, SM5_PF_NO_BULK_RESET, g_cfg_override_dir, sizeof(g_cfg_override_dir),
      0.0, 0.0, 0.0, 0.0, "sfx_overrides", NULL, 0, "SE.Enable", NULL, NULL },
};

void aud_sfx_register_params(void)
{
    sm5_param_register_list(k_se_params, SM5_ARRAY_LEN(k_se_params));
}

int aud_sfx_is_enabled(void)
{
    return g_cfg_enable;
}

/* ---- IMA-ADPCM Tables (identical to game engine) ---- */
static const int16_t k_ima_step_table[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31,
    34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143,
    157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658,
    724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024,
    3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};
static const int8_t k_ima_index_adj[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };

/* ---- Internal Structures ---- */
typedef struct sfx_owned_clip_s {
    volatile LONG refcount;
    float        *pcm;
    uint32_t      frames;
    uint32_t      channels;
    uint32_t      sample_rate;
    uint32_t      bytes;
    int           in_lru;
    int           from_codecs; /* 1 = freed via sm5codecs free_pcm, 0 = local free() */
    struct sfx_owned_clip_s *next_retired;
} sfx_owned_clip_t;

#define SFX_OV_KEY_SE(se_id)            ((uint32_t)(se_id))
#define SFX_OV_KEY_BP(bank_id, prog_id) (0x80000000u | (((uint32_t)(bank_id) & 0xFFFFu) << 8) | ((uint32_t)(prog_id) & 0xFFu))

typedef struct sfx_override_entry_s {
    uint32_t          key;
    char              path[MAX_PATH];
    sfx_owned_clip_t *cached;
    uint64_t          lru_stamp;
} sfx_override_entry_t;

typedef enum sfx_pcm_fmt_e {
    SFX_PCM_NONE = 0,
    SFX_PCM_S16  = 1,
    SFX_PCM_U8   = 2,
    SFX_PCM_F32  = 3
} sfx_pcm_fmt_t;

typedef struct sfx_wave_s {
    int               active;
    int               fmt;
    const void       *pcm_ptr;
    sfx_owned_clip_t *owned_clip;
    uint32_t          n_frames;
    uint32_t          channels;
    uint32_t          sample_rate;
    uint32_t          loop_start;
    int               looping;
    float             wave_gain;
    int               wave_pan_mb;
    double            pos;

    float             itd_buf[SFX_ITD_BUF_LEN];
    uint32_t          itd_wr;
    float             hs_x1_l, hs_y1_l;
    float             hs_x1_r, hs_y1_r;
    float             rear_lp_state;
} sfx_wave_t;

typedef struct sfx_voice_s {
    volatile LONG     playing;
    int               is_3d;
    uint8_t           port;
    uint8_t           sub;
    uint8_t           prog;
    uint8_t           prio;
    int32_t           se_id;
    uint32_t          n_waves;

    float             target_vol;
    float             cur_vol;
    float             pitch_oct;
    float             pitch_ratio;
    float             pan_2d;
    float             pos_3d[3];
    float             vel_3d[3];
    float             min_dist;
    float             max_dist;

    int               fading_out;
    float             fade_rem_sec;
    float             fade_total_sec;

    int               spatial_inited;
    float             sm_dist_gain;
    float             sm_x_right;
    float             sm_z_front;
    float             sm_itd_samples;

    sfx_wave_t        waves[SFX_MAX_WAVES_PER_VOICE];
} sfx_voice_t;

typedef struct sfx_fade_tail_s {
    int               active;
    uint8_t           port;
    uint8_t           sub;
    float             gain_l;
    float             gain_r;
    float             step;
    uint32_t          rem_frames;
    uint32_t          total_frames;
    int               fmt;
    const void       *pcm_ptr;
    sfx_owned_clip_t *owned_clip;
    uint32_t          n_frames;
    uint32_t          channels;
    uint32_t          loop_start;
    int               looping;
    double            pos;
} sfx_fade_tail_t;

#define SFX_REV_NUM_COMBS   4u
#define SFX_REV_NUM_ALLPASS 2u
#define SFX_REV_MAX_COMB    2400u
#define SFX_REV_MAX_AP      700u

typedef struct sfx_reverb_s {
    int      inited_sr;
    int      active;
    float    comb_buf_l[SFX_REV_NUM_COMBS][SFX_REV_MAX_COMB];
    float    comb_buf_r[SFX_REV_NUM_COMBS][SFX_REV_MAX_COMB];
    uint32_t comb_len_l[SFX_REV_NUM_COMBS];
    uint32_t comb_len_r[SFX_REV_NUM_COMBS];
    uint32_t comb_idx_l[SFX_REV_NUM_COMBS];
    uint32_t comb_idx_r[SFX_REV_NUM_COMBS];
    float    comb_lp_l[SFX_REV_NUM_COMBS];
    float    comb_lp_r[SFX_REV_NUM_COMBS];

    float    ap_buf_l[SFX_REV_NUM_ALLPASS][SFX_REV_MAX_AP];
    float    ap_buf_r[SFX_REV_NUM_ALLPASS][SFX_REV_MAX_AP];
    uint32_t ap_len_l[SFX_REV_NUM_ALLPASS];
    uint32_t ap_len_r[SFX_REV_NUM_ALLPASS];
    uint32_t ap_idx_l[SFX_REV_NUM_ALLPASS];
    uint32_t ap_idx_r[SFX_REV_NUM_ALLPASS];

    float    fb;
    float    damp1;
    float    damp2;
    float    energy;
    uint32_t tail_hold_frames;
} sfx_reverb_t;

typedef struct sfx_listener_s {
    float pos[3];
    float fwd[3];
    float top[3];
    float right[3];
    float rolloff;
    int   valid;
} sfx_listener_t;

typedef void (__stdcall *pfn_ksl_release_voice_t)(void *p_se_mgr, void *p_voice);

typedef struct sfx_state_s {
    CRITICAL_SECTION      cs;
    int                   cs_ready;
    int                   installed;
    int                   bus_running;
    uint32_t              idle_ticks;

    uint8_t              *p_se_mgr;
    uint8_t              *p_driver;
    uint8_t              *p_core;

    volatile LONG         has_audio;
    float                 target_master_vol;
    float                 cur_master_vol;
    sfx_listener_t        listener;

    sfx_voice_t           voices[SFX_MAX_VOICES];
    sfx_fade_tail_t       tails[SFX_MAX_FADE_TAILS];
    uint32_t              next_tail_slot;
    sfx_reverb_t          reverb;

    sfx_override_entry_t *overrides;
    size_t                ov_count;
    size_t                ov_cap;
    uint64_t              lru_clock;
    uint32_t              lru_entries;
    uint32_t              lru_bytes;

    sfx_owned_clip_t     *retired_head;
    volatile LONG         retired_count;
} sfx_state_t;

static sfx_state_t         g_sfx;
/* Stored outside g_sfx so aud_sfx_install()'s memset(&g_sfx, 0) preserves
 * Phase 3 resolvers registered before aud_sfx_install(). */
static aud_se_resolve_cb_t g_sfx_resolvers[SFX_MAX_RESOLVERS];
static uint32_t            g_sfx_resolver_count = 0u;

void *g_aud_sfx_tramp_update_params __asm__("_g_aud_sfx_tramp_update_params") = NULL;
void *g_aud_sfx_tramp_commit_flush  __asm__("_g_aud_sfx_tramp_commit_flush")  = NULL;
void *g_aud_sfx_tramp_update_states __asm__("_g_aud_sfx_tramp_update_states") = NULL;
void *g_aud_sfx_tramp_stop_bank     __asm__("_g_aud_sfx_tramp_stop_bank")     = NULL;
void *g_aud_sfx_tramp_drv_release   __asm__("_g_aud_sfx_tramp_drv_release")   = NULL;

static pfn_ksl_release_voice_t g_sfx_fn_release_voice = NULL;

int aud_sfx_register_se_resolver(aud_se_resolve_cb_t cb)
{
    if (!cb || g_sfx_resolver_count >= SFX_MAX_RESOLVERS) return 0;
    g_sfx_resolvers[g_sfx_resolver_count++] = cb;
    return 1;
}

/* ---- Refcounted Clip GC (unbounded intrusive singly-linked list) ---- */
static void sfx_clip_addref(sfx_owned_clip_t *c)
{
    if (c) InterlockedIncrement(&c->refcount);
}

static void sfx_clip_retire_locked(sfx_owned_clip_t *c)
{
    if (!c) return;
    if (InterlockedDecrement(&c->refcount) == 0) {
        c->next_retired    = g_sfx.retired_head;
        g_sfx.retired_head = c;
        InterlockedIncrement(&g_sfx.retired_count);
    }
}

static void sfx_gc_retired_clips(void)
{
    sfx_owned_clip_t *head = NULL;

    if (!g_sfx.cs_ready) return;
    EnterCriticalSection(&g_sfx.cs);
    head = g_sfx.retired_head;
    g_sfx.retired_head = NULL;
    InterlockedExchange(&g_sfx.retired_count, 0);
    LeaveCriticalSection(&g_sfx.cs);

    const sm5_codecs_api_t *api = sm5_codecs_get();
    while (head) {
        sfx_owned_clip_t *next = head->next_retired;
        head->next_retired = NULL;
        if (head->pcm) {
            if (head->from_codecs && api && api->free_pcm)
                api->free_pcm(head->pcm);
            else
                free(head->pcm);
        }
        free(head);
        head = next;
    }
}

static void sfx_clear_wave_locked(sfx_wave_t *w)
{
    if (w->owned_clip) { sfx_clip_retire_locked(w->owned_clip); w->owned_clip = NULL; }
    w->active = 0; w->fmt = SFX_PCM_NONE; w->pcm_ptr = NULL; w->n_frames = 0;
}

static void sfx_clear_tail_locked(sfx_fade_tail_t *t)
{
    if (t->owned_clip) { sfx_clip_retire_locked(t->owned_clip); t->owned_clip = NULL; }
    t->active = 0; t->fmt = SFX_PCM_NONE; t->pcm_ptr = NULL;
}

/* ---- Math & 3D Geometry ---- */
static float sfx_clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float sfx_mb_to_linear(int mb)
{
    if (mb <= -10000) return 0.0f;
    if (mb >= 0)      return 1.0f;
    return (float)pow(10.0, (double)mb / 2000.0);
}

static int sfx_linear_to_mb(float lin)
{
    if (lin <= 1e-5f) return -10000;
    if (lin >= 1.0f)  return 0;
    int mb = (int)(2000.0 * log10((double)lin));
    if (mb < -10000) mb = -10000;
    if (mb > 0)      mb = 0;
    return mb;
}

static void sfx_compute_2d_pan_gains(float voice_pan, int wave_pan_mb, float *out_l, float *out_r)
{
    float p = sfx_clampf(voice_pan, -1.0f, 1.0f);
    int v_mb = (p >= 0.0f) ? -sfx_linear_to_mb(1.0f - p) : sfx_linear_to_mb(1.0f + p);
    int tot = v_mb + wave_pan_mb;
    if (tot < -10000) tot = -10000;
    if (tot >  10000) tot =  10000;
    if (tot >= 0) { *out_l = sfx_mb_to_linear(-tot); *out_r = 1.0f; }
    else          { *out_l = 1.0f;                   *out_r = sfx_mb_to_linear(tot); }
}

static void sfx_snapshot_listener(const uint8_t *p_core, sfx_listener_t *dst)
{
    if (!sm5_is_valid_ptr(p_core)) {
        dst->pos[0] = dst->pos[1] = dst->pos[2] = 0.0f;
        dst->fwd[0] = 0.0f; dst->fwd[1] = 0.0f; dst->fwd[2] = -1.0f;
        dst->top[0] = 0.0f; dst->top[1] = 1.0f; dst->top[2] = 0.0f;
        dst->right[0] = 1.0f; dst->right[1] = 0.0f; dst->right[2] = 0.0f;
        dst->rolloff = 1.0f;
        dst->valid = 0;
        return;
    }

    const float *pos = (const float *)(p_core + SM5_OFF_CORE_LISTENER_POS);
    const float *fwd = (const float *)(p_core + SM5_OFF_CORE_LISTENER_FWD);
    const float *top = (const float *)(p_core + SM5_OFF_CORE_LISTENER_TOP);
    float rolloff    = *(const float *)(p_core + SM5_OFF_CORE_ROLLOFF);

    dst->pos[0] = pos[0]; dst->pos[1] = pos[1]; dst->pos[2] = pos[2];

    float fx = fwd[0], fy = fwd[1], fz = fwd[2];
    float flen = sqrtf(fx * fx + fy * fy + fz * fz);
    if (flen > 1e-5f) { fx /= flen; fy /= flen; fz /= flen; }
    else              { fx = 0.0f;  fy = 0.0f;  fz = -1.0f; }
    dst->fwd[0] = fx; dst->fwd[1] = fy; dst->fwd[2] = fz;

    float tx = top[0], ty = top[1], tz = top[2];
    float tlen = sqrtf(tx * tx + ty * ty + tz * tz);
    if (tlen > 1e-5f) { tx /= tlen; ty /= tlen; tz /= tlen; }
    else              { tx = 0.0f;  ty = 1.0f;  tz = 0.0f; }
    dst->top[0] = tx; dst->top[1] = ty; dst->top[2] = tz;

    float rx = fy * tz - fz * ty;
    float ry = fz * tx - fx * tz;
    float rz = fx * ty - fy * tx;
    float rlen = sqrtf(rx * rx + ry * ry + rz * rz);
    if (rlen > 1e-5f) { rx /= rlen; ry /= rlen; rz /= rlen; }
    else              { rx = 1.0f;  ry = 0.0f;  rz = 0.0f; }
    dst->right[0] = rx; dst->right[1] = ry; dst->right[2] = rz;

    dst->rolloff = (rolloff >= 0.0f && rolloff <= 10.0f) ? rolloff : 1.0f;
    dst->valid = 1;
}

static void sfx_eval_3d_geometry(const sfx_voice_t *v, const sfx_listener_t *lst, int mix_sr,
                                 float *out_dist_gain, float *out_x_right,
                                 float *out_z_front, float *out_itd_samples)
{
    float dx = v->pos_3d[0] - lst->pos[0];
    float dy = v->pos_3d[1] - lst->pos[1];
    float dz = v->pos_3d[2] - lst->pos[2];
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);

    float dmin = (v->min_dist > 1.0f) ? v->min_dist : 200.0f;
    float dmax = (v->max_dist > dmin) ? v->max_dist : (dmin * 20.0f);
    float roll = lst->rolloff;

    float dg;
    if (dist <= dmin) {
        dg = 1.0f;
    } else if (dist <= dmax) {
        dg = dmin / (dmin + roll * (dist - dmin));
    } else {
        float at_max   = dmin / (dmin + roll * (dmax - dmin));
        float tail_end = dmax * 1.5f;
        dg = (dist >= tail_end) ? 0.0f : (at_max * ((tail_end - dist) / (tail_end - dmax)));
    }

    float xr = 0.0f, zf = 1.0f, yu = 0.0f;
    if (dist > 1e-3f) {
        float inv_d = 1.0f / dist;
        float ux = dx * inv_d, uy = dy * inv_d, uz = dz * inv_d;
        xr = sfx_clampf(ux * lst->right[0] + uy * lst->right[1] + uz * lst->right[2], -1.0f, 1.0f);
        zf = sfx_clampf(ux * lst->fwd[0]   + uy * lst->fwd[1]   + uz * lst->fwd[2],   -1.0f, 1.0f);
        yu = sfx_clampf(ux * lst->top[0]   + uy * lst->top[1]   + uz * lst->top[2],   -1.0f, 1.0f);
    }

    float near_scale = (dist < dmin) ? (dist / dmin) : 1.0f;
    xr *= near_scale;

    float elev_cos = sqrtf(sfx_clampf(1.0f - yu * yu * 0.5f, 0.25f, 1.0f));
    float abs_xr   = (xr < 0.0f) ? -xr : xr;
    float alpha    = asinf(sfx_clampf(abs_xr, 0.0f, 1.0f));
    float tau_sec  = (0.0875f / 343.0f) * (alpha + abs_xr) * elev_cos * near_scale;
    float itd_samp = tau_sec * (float)mix_sr;
    if (itd_samp > (float)(SFX_ITD_BUF_LEN - 4u)) itd_samp = (float)(SFX_ITD_BUF_LEN - 4u);
    if (xr < 0.0f) itd_samp = -itd_samp;

    *out_dist_gain   = dg;
    *out_x_right     = xr;
    *out_z_front     = zf;
    *out_itd_samples = itd_samp;
}

/* ---- Schroeder Battlefield Reverb ---- */
static void sfx_reverb_init(sfx_reverb_t *rev, int sample_rate)
{
    static const uint32_t k_comb_48k[SFX_REV_NUM_COMBS] = { 1217u, 1381u, 1553u, 1741u };
    static const uint32_t k_ap_48k[SFX_REV_NUM_ALLPASS] = { 241u, 409u };

    if (sample_rate < 8000 || sample_rate > 192000) sample_rate = 48000;
    double scale = (double)sample_rate / 48000.0;

    memset(rev, 0, sizeof(*rev));
    rev->inited_sr = sample_rate;
    rev->fb    = 0.72f;
    rev->damp1 = 0.42f;
    rev->damp2 = 1.0f - rev->damp1;

    for (uint32_t i = 0; i < SFX_REV_NUM_COMBS; i++) {
        uint32_t ll = (uint32_t)(k_comb_48k[i] * scale);
        uint32_t lr = (uint32_t)((k_comb_48k[i] + 23u) * scale);
        if (ll < 32u) ll = 32u;
        if (ll >= SFX_REV_MAX_COMB) ll = SFX_REV_MAX_COMB - 1u;
        if (lr < 32u) lr = 32u;
        if (lr >= SFX_REV_MAX_COMB) lr = SFX_REV_MAX_COMB - 1u;
        rev->comb_len_l[i] = ll;
        rev->comb_len_r[i] = lr;
    }
    for (uint32_t i = 0; i < SFX_REV_NUM_ALLPASS; i++) {
        uint32_t ll = (uint32_t)(k_ap_48k[i] * scale);
        uint32_t lr = (uint32_t)((k_ap_48k[i] + 13u) * scale);
        if (ll < 16u) ll = 16u;
        if (ll >= SFX_REV_MAX_AP) ll = SFX_REV_MAX_AP - 1u;
        if (lr < 16u) lr = 16u;
        if (lr >= SFX_REV_MAX_AP) lr = SFX_REV_MAX_AP - 1u;
        rev->ap_len_l[i] = ll;
        rev->ap_len_r[i] = lr;
    }
}

static void sfx_reverb_process(sfx_reverb_t *rev, const float *send_lr, float *out_lr,
                               size_t n_frames, int sample_rate, float wet_gain)
{
    if (wet_gain <= 0.0005f) return;
    if (rev->inited_sr != sample_rate) sfx_reverb_init(rev, sample_rate);

    float send_peak = 0.0f;
    for (size_t i = 0; i < n_frames * 2u; i++) {
        float a = (send_lr[i] < 0.0f) ? -send_lr[i] : send_lr[i];
        if (a > send_peak) send_peak = a;
    }
    if (send_peak >= 1e-6f) {
        rev->tail_hold_frames = (uint32_t)(sample_rate / 8);
    } else if (rev->tail_hold_frames > 0u) {
        rev->tail_hold_frames = (rev->tail_hold_frames > (uint32_t)n_frames)
                                    ? (rev->tail_hold_frames - (uint32_t)n_frames) : 0u;
    }

    if (send_peak < 1e-6f && rev->tail_hold_frames == 0u && rev->energy < 1e-6f) {
        rev->active = 0;
        return;
    }
    rev->active = 1;

    float fb = rev->fb, d1 = rev->damp1, d2 = rev->damp2;
    float out_e = 0.0f, wet_scaled = wet_gain * 0.25f;

    for (size_t i = 0; i < n_frames; i++) {
        float in_l = send_lr[i * 2u + 0u], in_r = send_lr[i * 2u + 1u];
        float in_m = 0.5f * (in_l + in_r);
        float feed_l = 0.70f * in_m + 0.30f * in_l;
        float feed_r = 0.70f * in_m + 0.30f * in_r;

        float sum_l = 0.0f, sum_r = 0.0f;
        for (uint32_t c = 0; c < SFX_REV_NUM_COMBS; c++) {
            uint32_t il = rev->comb_idx_l[c];
            float yl = rev->comb_buf_l[c][il];
            rev->comb_lp_l[c] = yl * d2 + rev->comb_lp_l[c] * d1;
            rev->comb_buf_l[c][il] = feed_l + rev->comb_lp_l[c] * fb;
            if (++il >= rev->comb_len_l[c]) il = 0u;
            rev->comb_idx_l[c] = il;
            sum_l += yl;

            uint32_t ir = rev->comb_idx_r[c];
            float yr = rev->comb_buf_r[c][ir];
            rev->comb_lp_r[c] = yr * d2 + rev->comb_lp_r[c] * d1;
            rev->comb_buf_r[c][ir] = feed_r + rev->comb_lp_r[c] * fb;
            if (++ir >= rev->comb_len_r[c]) ir = 0u;
            rev->comb_idx_r[c] = ir;
            sum_r += yr;
        }
        for (uint32_t a = 0; a < SFX_REV_NUM_ALLPASS; a++) {
            uint32_t il = rev->ap_idx_l[a];
            float bl = rev->ap_buf_l[a][il];
            float wl = sum_l + 0.5f * bl;
            float ol = bl - 0.5f * wl;
            rev->ap_buf_l[a][il] = wl;
            if (++il >= rev->ap_len_l[a]) il = 0u;
            rev->ap_idx_l[a] = il;
            sum_l = ol;

            uint32_t ir = rev->ap_idx_r[a];
            float br = rev->ap_buf_r[a][ir];
            float wr = sum_r + 0.5f * br;
            float or_ = br - 0.5f * wr;
            rev->ap_buf_r[a][ir] = wr;
            if (++ir >= rev->ap_len_r[a]) ir = 0u;
            rev->ap_idx_r[a] = ir;
            sum_r = or_;
        }

        float wl = sum_l * wet_scaled, wr = sum_r * wet_scaled;
        out_lr[i * 2u + 0u] += wl;
        out_lr[i * 2u + 1u] += wr;
        float al = (wl < 0.0f) ? -wl : wl;
        float ar = (wr < 0.0f) ? -wr : wr;
        if (al > out_e) out_e = al;
        if (ar > out_e) out_e = ar;
    }
    rev->energy = out_e;
}

/* ---- IMA-ADPCM Fallback Decoder ---- */
static sfx_owned_clip_t *sfx_decode_ima_adpcm(const uint8_t *src, uint32_t data_size,
                                              uint32_t n_frames, uint32_t channels,
                                              uint32_t sample_rate, uint16_t block_align,
                                              uint16_t samples_per_block)
{
    if (!src || n_frames == 0 || (channels != 1u && channels != 2u)) return NULL;
    if (block_align < 4u * channels || samples_per_block < 2u) return NULL;

    float *pcm = (float *)malloc((size_t)n_frames * (size_t)channels * sizeof(float));
    if (!pcm) return NULL;

    uint32_t out_frame = 0, byte_off = 0;
    while (out_frame < n_frames && byte_off + block_align <= data_size) {
        const uint8_t *blk = src + byte_off;
        int pred[2] = { 0, 0 }, idx[2] = { 0, 0 };
        for (uint32_t c = 0; c < channels; c++) {
            int16_t p16 = 0;
            memcpy(&p16, blk + c * 4u, 2);
            pred[c] = (int)p16;
            idx[c]  = (int)blk[c * 4u + 2u];
            if (idx[c] > 88) idx[c] = 0;
            pcm[out_frame * channels + c] = (float)pred[c] * SFX_INV_32768;
        }
        out_frame++;

        const uint8_t *nib = blk + channels * 4u;
        const uint8_t *blk_end = blk + block_align;
        uint32_t rem_in_blk = (uint32_t)samples_per_block - 1u;

        while (rem_in_blk > 0 && out_frame < n_frames && nib < blk_end) {
            for (uint32_t c = 0; c < channels; c++) {
                const uint8_t *cnib = nib + c * 4u;
                for (uint32_t k = 0; k < 8u && k < rem_in_blk && (out_frame + k) < n_frames; k++) {
                    if (cnib + (k >> 1) >= blk_end) break;
                    uint8_t b = cnib[k >> 1];
                    uint8_t code = (k & 1u) ? (b >> 4) : (b & 0x0Fu);
                    int step  = k_ima_step_table[idx[c]];
                    int delta = (step * (2 * (code & 7) + 1)) >> 3;
                    if (code & 8) { pred[c] -= delta; if (pred[c] < -32768) pred[c] = -32768; }
                    else          { pred[c] += delta; if (pred[c] >  32767) pred[c] =  32767; }
                    idx[c] += k_ima_index_adj[code & 7];
                    if (idx[c] < 0)  idx[c] = 0;
                    if (idx[c] > 88) idx[c] = 88;
                    pcm[(out_frame + k) * channels + c] = (float)pred[c] * SFX_INV_32768;
                }
            }
            uint32_t step_frames = (rem_in_blk < 8u) ? rem_in_blk : 8u;
            out_frame  += step_frames;
            rem_in_blk -= step_frames;
            nib        += channels * 4u;
        }
        byte_off += block_align;
    }

    while (out_frame < n_frames) {
        for (uint32_t c = 0; c < channels; c++) pcm[out_frame * channels + c] = 0.0f;
        out_frame++;
    }

    sfx_owned_clip_t *clip = (sfx_owned_clip_t *)calloc(1, sizeof(*clip));
    if (!clip) { free(pcm); return NULL; }
    clip->refcount    = 1;
    clip->pcm         = pcm;
    clip->frames      = n_frames;
    clip->channels    = channels;
    clip->sample_rate = sample_rate;
    clip->bytes       = n_frames * channels * (uint32_t)sizeof(float);
    clip->from_codecs = 0;
    return clip;
}

/* ---- Loose sfx_overrides/ Scanner & LRU Cache (via sm5codecs.dll) ---- */
static int sfx_ext_priority(const char *ext)
{
    if (!ext) return 0;
    if (_stricmp(ext, ".flac") == 0) return 7;
    if (_stricmp(ext, ".wav")  == 0) return 6;
    if (_stricmp(ext, ".opus") == 0) return 5;
    if (_stricmp(ext, ".ogg")  == 0) return 4;
    if (_stricmp(ext, ".m4a")  == 0) return 3;
    if (_stricmp(ext, ".mka")  == 0) return 2;
    if (_stricmp(ext, ".mp3")  == 0) return 1;
    return 0;
}

static int sfx_parse_override_filename(const char *fname, uint32_t *out_key, int *out_prio)
{
    const char *dot = strrchr(fname, '.');
    if (!dot) return 0;
    int prio = sfx_ext_priority(dot);
    if (prio <= 0) return 0;

    char stem[128];
    size_t slen = (size_t)(dot - fname);
    if (slen == 0 || slen >= sizeof(stem)) return 0;
    memcpy(stem, fname, slen);
    stem[slen] = '\0';

    if ((stem[0] == 's' || stem[0] == 'S') && (stem[1] == 'e' || stem[1] == 'E') &&
        stem[2] >= '0' && stem[2] <= '9') {
        char *end = NULL;
        unsigned long id = strtoul(stem + 2, &end, 10);
        if (end && *end == '\0' && id <= 4096ul) {
            *out_key = SFX_OV_KEY_SE((uint32_t)id);
            *out_prio = prio;
            return 1;
        }
    }
    if (_strnicmp(stem, "bank", 4) == 0 && stem[4] >= '0' && stem[4] <= '9') {
        char *p1 = NULL;
        unsigned long b = strtoul(stem + 4, &p1, 10);
        if (p1 && _strnicmp(p1, "_prog", 5) == 0 && p1[5] >= '0' && p1[5] <= '9') {
            char *p2 = NULL;
            unsigned long pr = strtoul(p1 + 5, &p2, 10);
            if (p2 && *p2 == '\0' && b <= 255ul && pr <= 255ul) {
                *out_key = SFX_OV_KEY_BP((uint32_t)b, (uint32_t)pr);
                *out_prio = prio;
                return 1;
            }
        }
    }
    return 0;
}

static int sfx_ov_cmp(const void *a, const void *b)
{
    uint32_t ka = ((const sfx_override_entry_t *)a)->key;
    uint32_t kb = ((const sfx_override_entry_t *)b)->key;
    return (ka < kb) ? -1 : ((ka > kb) ? 1 : 0);
}

static int dir_exists_s(const char *path)
{
    DWORD a = GetFileAttributesA(path);
    return (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

static void sfx_scan_overrides_dir(const char *dir_path)
{
    char pattern[MAX_PATH];
    WIN32_FIND_DATAA fd;
    if (!dir_path || !dir_path[0]) return;
    _snprintf(pattern, sizeof(pattern), "%s\\*.*", dir_path);
    pattern[sizeof(pattern) - 1] = '\0';

    HANDLE hFind = FindFirstFileA(pattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;

    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        uint32_t key = 0;
        int prio = 0;
        if (!sfx_parse_override_filename(fd.cFileName, &key, &prio)) continue;

        size_t found = g_sfx.ov_count;
        for (size_t i = 0; i < g_sfx.ov_count; i++)
            if (g_sfx.overrides[i].key == key) { found = i; break; }
        if (found < g_sfx.ov_count) {
            const char *old_dot = strrchr(g_sfx.overrides[found].path, '.');
            if (prio > sfx_ext_priority(old_dot)) {
                _snprintf(g_sfx.overrides[found].path, MAX_PATH, "%s\\%s", dir_path, fd.cFileName);
                g_sfx.overrides[found].path[MAX_PATH - 1] = '\0';
            }
            continue;
        }
        if (g_sfx.ov_count == g_sfx.ov_cap) {
            size_t ncap = (g_sfx.ov_cap == 0) ? 32u : (g_sfx.ov_cap * 2u);
            sfx_override_entry_t *ne = (sfx_override_entry_t *)realloc(
                g_sfx.overrides, ncap * sizeof(*ne));
            if (!ne) break;
            g_sfx.overrides = ne;
            g_sfx.ov_cap = ncap;
        }
        sfx_override_entry_t *e = &g_sfx.overrides[g_sfx.ov_count++];
        memset(e, 0, sizeof(*e));
        e->key = key;
        _snprintf(e->path, MAX_PATH, "%s\\%s", dir_path, fd.cFileName);
        e->path[MAX_PATH - 1] = '\0';
    } while (FindNextFileA(hFind, &fd));

    FindClose(hFind);
    if (g_sfx.ov_count > 1)
        qsort(g_sfx.overrides, g_sfx.ov_count, sizeof(sfx_override_entry_t), sfx_ov_cmp);
    if (g_sfx.ov_count > 0)
        SM5_LOGI("sfx", "Indexed %u loose override(s) in '%s'", (unsigned)g_sfx.ov_count, dir_path);
}

static sfx_override_entry_t *sfx_find_override_key(uint32_t key)
{
    if (g_sfx.ov_count == 0 || !g_sfx.overrides) return NULL;
    size_t lo = 0, hi = g_sfx.ov_count;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        uint32_t mk = g_sfx.overrides[mid].key;
        if (mk == key) return &g_sfx.overrides[mid];
        if (mk < key) lo = mid + 1u;
        else          hi = mid;
    }
    return NULL;
}

static sfx_owned_clip_t *sfx_decode_override_file(const char *path)
{
    const sm5_codecs_api_t *api = sm5_codecs_get();
    if (!api) return NULL;
    char utf8_path[MAX_PATH * 3];
    if (!sm5_ansi_to_utf8(path, utf8_path, sizeof(utf8_path))) return NULL;
    sm5_pcm_clip_t raw;
    if (!api->decode_clip_file(utf8_path, 48000u * 30u, &raw)) return NULL;

    sfx_owned_clip_t *clip = (sfx_owned_clip_t *)calloc(1, sizeof(*clip));
    if (!clip) { api->free_pcm(raw.pcm); return NULL; }
    clip->refcount    = 1;
    clip->pcm         = raw.pcm;
    clip->frames      = (uint32_t)raw.n_frames;
    clip->channels    = (uint32_t)raw.channels;
    clip->sample_rate = (uint32_t)raw.sample_rate;
    clip->bytes       = (uint32_t)(raw.n_frames * (size_t)raw.channels * sizeof(float));
    clip->from_codecs = 1;
    return clip;
}

static sfx_owned_clip_t *sfx_acquire_override_clip(int32_t se_id, int32_t bank_id, uint8_t prog)
{
    if (g_sfx.ov_count == 0) return NULL;
    sfx_override_entry_t *e = NULL;
    if (se_id >= 0) e = sfx_find_override_key(SFX_OV_KEY_SE((uint32_t)se_id));
    if (!e && bank_id >= 0) e = sfx_find_override_key(SFX_OV_KEY_BP((uint32_t)bank_id, prog));
    if (!e) return NULL;

    if (e->cached) {
        e->lru_stamp = ++g_sfx.lru_clock;
        sfx_clip_addref(e->cached);
        return e->cached;
    }

    sfx_owned_clip_t *clip = sfx_decode_override_file(e->path);
    if (!clip) return NULL;

    while (g_sfx.lru_entries >= SFX_OV_LRU_MAX_ENTRIES ||
           (g_sfx.lru_bytes + clip->bytes > SFX_OV_LRU_MAX_BYTES && g_sfx.lru_entries > 0)) {
        size_t victim = g_sfx.ov_count;
        uint64_t best_stamp = ~0ull;
        for (size_t i = 0; i < g_sfx.ov_count; i++) {
            if (g_sfx.overrides[i].cached && g_sfx.overrides[i].lru_stamp < best_stamp) {
                best_stamp = g_sfx.overrides[i].lru_stamp;
                victim = i;
            }
        }
        if (victim >= g_sfx.ov_count) break;
        sfx_owned_clip_t *old = g_sfx.overrides[victim].cached;
        g_sfx.overrides[victim].cached = NULL;
        g_sfx.lru_entries--;
        g_sfx.lru_bytes = (g_sfx.lru_bytes >= old->bytes) ? (g_sfx.lru_bytes - old->bytes) : 0u;
        EnterCriticalSection(&g_sfx.cs);
        sfx_clip_retire_locked(old);
        LeaveCriticalSection(&g_sfx.cs);
    }

    clip->in_lru = 1;
    e->cached    = clip;
    e->lru_stamp = ++g_sfx.lru_clock;
    g_sfx.lru_entries++;
    g_sfx.lru_bytes += clip->bytes;
    sfx_clip_addref(clip);
    return clip;
}

/* ---- Resolve (port, sub, prog) -> (bank_id, global se_id) + Phase 3 Resolver Chain ---- */
static void sfx_resolve_se_ids(uint8_t port, uint8_t sub, uint8_t prog,
                               int32_t *out_bank_id, int32_t *out_se_id)
{
    static const uint16_t k_bank_first_se[12] = {
        0u, 10u, 16u, 17u, 98u, 100u, 167u, 199u, 231u, 259u, 260u, 286u
    };
    static const uint16_t k_bank_se_count[12] = {
        10u, 6u, 1u, 81u, 2u, 67u, 32u, 32u, 28u, 1u, 26u, 13u
    };

    int32_t bank_id = -1, se_id = -1;
    if (port < 6u && sub < 16u && g_va.audio.dat_se_mgr_ptr) {
        const uint8_t *cse = *(const uint8_t * const *)g_va.audio.dat_se_mgr_ptr;
        if (sm5_is_valid_ptr(cse)) {
            const int32_t *tbl = (const int32_t *)(cse + SM5_OFF_CSEMGR_BANK_IDS);
            int32_t bid = tbl[port * 16u + sub];
            if (bid >= 0 && bid <= 255) bank_id = bid;
        }
    }

    /* Check registered Phase 3 resolvers first (SP weapons / Meng Huo Bank 67) */
    for (uint32_t i = 0; i < g_sfx_resolver_count; i++) {
        if (g_sfx_resolvers[i](port, sub, prog, bank_id, &se_id)) {
            if (out_bank_id) *out_bank_id = bank_id;
            if (out_se_id)   *out_se_id   = se_id;
            return;
        }
    }

    if (port == 3u && sub == 2u && prog <= 16u) {
        se_id = 299 + (int32_t)prog;
    } else if (bank_id >= 0 && bank_id < 12) {
        if ((uint32_t)prog < k_bank_se_count[bank_id])
            se_id = (int32_t)k_bank_first_se[bank_id] + (int32_t)prog;
    } else if (bank_id >= 13 && bank_id <= 66 && prog < 19u) {
        se_id = 316 + (bank_id - 13) * 19 + (int32_t)prog;
    } else if (bank_id == 67 && prog < 19u) {
        /* Default mapping for Meng Huo Bank 67 (SE 1343..1361) even before Phase 3 migrates */
        se_id = 1343 + (int32_t)prog;
    }

    if (out_bank_id) *out_bank_id = bank_id;
    if (out_se_id)   *out_se_id   = se_id;
}

/* ---- Resampling & Mix Callback ---- */
static inline float sfx_fetch_sample_raw(int fmt, const void *pcm, uint32_t ch,
                                         uint32_t frame, uint32_t c)
{
    size_t idx = (size_t)frame * (size_t)ch + (size_t)c;
    if (fmt == SFX_PCM_S16) return (float)((const int16_t *)pcm)[idx] * SFX_INV_32768;
    if (fmt == SFX_PCM_F32) return ((const float *)pcm)[idx];
    if (fmt == SFX_PCM_U8)  return ((float)((const uint8_t *)pcm)[idx] - 128.0f) * SFX_INV_128;
    return 0.0f;
}

static inline uint32_t sfx_wrap_index(int64_t idx, uint32_t n_frames, uint32_t loop_start, int looping)
{
    if (idx < 0) return 0u;
    if ((uint64_t)idx < (uint64_t)n_frames) return (uint32_t)idx;
    if (looping && loop_start < n_frames) {
        uint32_t loop_len = n_frames - loop_start;
        return loop_start + (uint32_t)(((uint64_t)idx - (uint64_t)loop_start) % (uint64_t)loop_len);
    }
    return n_frames - 1u;
}

static inline float sfx_sample_cubic(int fmt, const void *pcm, uint32_t ch, uint32_t c,
                                     uint32_t n_frames, uint32_t loop_start, int looping,
                                     double pos)
{
    int64_t i1 = (int64_t)pos;
    float   t  = (float)(pos - (double)i1);
    if (t < 1e-5f)
        return sfx_fetch_sample_raw(fmt, pcm, ch, sfx_wrap_index(i1, n_frames, loop_start, looping), c);

    float y0 = sfx_fetch_sample_raw(fmt, pcm, ch, sfx_wrap_index(i1 - 1, n_frames, loop_start, looping), c);
    float y1 = sfx_fetch_sample_raw(fmt, pcm, ch, sfx_wrap_index(i1,     n_frames, loop_start, looping), c);
    float y2 = sfx_fetch_sample_raw(fmt, pcm, ch, sfx_wrap_index(i1 + 1, n_frames, loop_start, looping), c);
    float y3 = sfx_fetch_sample_raw(fmt, pcm, ch, sfx_wrap_index(i1 + 2, n_frames, loop_start, looping), c);

    float c1 = 0.5f * (y2 - y0);
    float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + y1;
}

static void sfx_move_voice_to_fade_tails_locked(sfx_voice_t *v, int mix_sr)
{
    uint32_t fade_frames = (uint32_t)((mix_sr > 0 ? mix_sr : 48000) / 200);
    if (fade_frames < 32u) fade_frames = 32u;

    float vgain = v->cur_vol;
    if (v->fading_out && v->fade_total_sec > 0.0f)
        vgain *= sfx_clampf(v->fade_rem_sec / v->fade_total_sec, 0.0f, 1.0f);
    if (vgain < 1e-4f) {
        for (uint32_t wi = 0; wi < v->n_waves; wi++) sfx_clear_wave_locked(&v->waves[wi]);
        v->n_waves = 0;
        return;
    }

    for (uint32_t wi = 0; wi < v->n_waves; wi++) {
        sfx_wave_t *w = &v->waves[wi];
        if (!w->active || !w->pcm_ptr || w->n_frames == 0) { sfx_clear_wave_locked(w); continue; }

        float gl = 1.0f, gr = 1.0f;
        if (v->is_3d) {
            float dg = v->spatial_inited ? v->sm_dist_gain : 0.5f;
            float xr = v->spatial_inited ? v->sm_x_right   : 0.0f;
            float theta = (0.25f * SFX_PI) * (1.0f + xr);
            gl = dg * cosf(theta);
            gr = dg * sinf(theta);
        } else {
            sfx_compute_2d_pan_gains(v->pan_2d, w->wave_pan_mb, &gl, &gr);
        }
        gl *= vgain * w->wave_gain;
        gr *= vgain * w->wave_gain;
        if (gl < 1e-4f && gr < 1e-4f) { sfx_clear_wave_locked(w); continue; }

        uint32_t slot = SFX_MAX_FADE_TAILS;
        for (uint32_t ti = 0; ti < SFX_MAX_FADE_TAILS; ti++)
            if (!g_sfx.tails[ti].active) { slot = ti; break; }
        if (slot >= SFX_MAX_FADE_TAILS) {
            slot = g_sfx.next_tail_slot++ % SFX_MAX_FADE_TAILS;
            sfx_clear_tail_locked(&g_sfx.tails[slot]);
        }

        sfx_fade_tail_t *t = &g_sfx.tails[slot];
        t->active       = 1;
        t->port         = v->port;
        t->sub          = v->sub;
        t->gain_l       = gl;
        t->gain_r       = gr;
        t->step         = (float)((double)w->sample_rate / (double)(mix_sr > 0 ? mix_sr : 48000) * (double)v->pitch_ratio);
        t->rem_frames   = fade_frames;
        t->total_frames = fade_frames;
        t->fmt          = w->fmt;
        t->pcm_ptr      = w->pcm_ptr;
        t->owned_clip   = w->owned_clip;
        t->n_frames     = w->n_frames;
        t->channels     = w->channels;
        t->loop_start   = w->loop_start;
        t->looping      = w->looping;
        t->pos          = w->pos;

        w->owned_clip = NULL; w->active = 0; w->pcm_ptr = NULL;
    }
    v->n_waves = 0;
}

static void sfx_mix_callback(float *mix_lr, size_t n_frames, int mix_sr, void *user_ctx)
{
    float rev_send[512];
    (void)user_ctx;

    if (!g_sfx.cs_ready || n_frames == 0) return;
    if (!InterlockedCompareExchange(&g_sfx.has_audio, 0, 0)) return;
    if (n_frames > 256u) n_frames = 256u;

    float rev_wet = g_cfg_reverb_wet;
    int   use_rev = (rev_wet > 0.0005f);
    if (use_rev) memset(rev_send, 0, n_frames * 2u * sizeof(float));

    int   spatial_mode = g_cfg_spatial_mode;
    float smooth_alpha = 1.0f - expf(-1.0f / (0.005f * (float)mix_sr));
    float vol_smooth_k = 1.0f - expf(-(float)n_frames * smooth_alpha);
    float block_alpha  = 1.0f - expf(-(float)n_frames / (0.012f * (float)mix_sr));
    float dt_block     = (float)n_frames / (float)mix_sr;

    float hs_beta  = (2.0f * (float)mix_sr) / 7840.0f;
    float hs_inv_d = 1.0f / (1.0f + hs_beta);
    float hs_a1    = (1.0f - hs_beta) * hs_inv_d;

    int any_active = 0;

    EnterCriticalSection(&g_sfx.cs);
    float target_master = g_sfx.target_master_vol;
    float cur_master    = g_sfx.cur_master_vol;
    sfx_listener_t lst  = g_sfx.listener;

    float master_step = (target_master - cur_master) * (1.0f - expf(-(float)n_frames / (0.005f * (float)mix_sr)));
    float master_end  = cur_master + master_step;
    float master_inc  = (master_end - cur_master) / (float)n_frames;
    g_sfx.cur_master_vol = master_end;

    for (uint32_t vi = 0; vi < SFX_MAX_VOICES; vi++) {
        sfx_voice_t *v = &g_sfx.voices[vi];
        if (!InterlockedCompareExchange(&v->playing, 0, 0)) continue;

        float fade_mult_start = 1.0f, fade_mult_end = 1.0f;
        int   fade_finished = 0;
        if (v->fading_out) {
            if (v->fade_total_sec <= 0.0f || v->fade_rem_sec <= 0.0f) {
                fade_finished = 1;
            } else {
                fade_mult_start = sfx_clampf(v->fade_rem_sec / v->fade_total_sec, 0.0f, 1.0f);
                v->fade_rem_sec -= dt_block;
                if (v->fade_rem_sec <= 0.0f) { v->fade_rem_sec = 0.0f; fade_mult_end = 0.0f; fade_finished = 1; }
                else { fade_mult_end = sfx_clampf(v->fade_rem_sec / v->fade_total_sec, 0.0f, 1.0f); }
            }
        }

        float dg = 1.0f, xr = 0.0f, zf = 1.0f, itd_s = 0.0f;
        if (v->is_3d) {
            sfx_eval_3d_geometry(v, &lst, mix_sr, &dg, &xr, &zf, &itd_s);
            if (!v->spatial_inited) {
                v->sm_dist_gain = dg; v->sm_x_right = xr; v->sm_z_front = zf; v->sm_itd_samples = itd_s;
                v->spatial_inited = 1;
            } else {
                v->sm_dist_gain   += block_alpha * (dg    - v->sm_dist_gain);
                v->sm_x_right     += block_alpha * (xr    - v->sm_x_right);
                v->sm_z_front     += block_alpha * (zf    - v->sm_z_front);
                v->sm_itd_samples += block_alpha * (itd_s - v->sm_itd_samples);
            }
            dg = v->sm_dist_gain; xr = v->sm_x_right; zf = v->sm_z_front; itd_s = v->sm_itd_samples;
        }

        float vv_start = v->cur_vol;
        float vv_end   = vv_start + (v->target_vol - vv_start) * vol_smooth_k;
        v->cur_vol     = vv_end;

        float eff_start = vv_start * fade_mult_start;
        float eff_end   = vv_end   * fade_mult_end;
        float eff_inc   = (eff_end - eff_start) / (float)n_frames;

        float g3d_l = 0.70710678f, g3d_r = 0.70710678f, rear_lp_a = 1.0f;
        float hs_b0_l = 1.0f, hs_b1_l = hs_a1, hs_b0_r = 1.0f, hs_b1_r = hs_a1;
        float delay_l = 0.0f, delay_r = 0.0f;
        int   do_hrtf = 0;

        if (v->is_3d) {
            if (spatial_mode == AUD_SE_SPATIAL_LEGACY) {
                g3d_l = dg * sqrtf(0.5f * (1.0f - xr));
                g3d_r = dg * sqrtf(0.5f * (1.0f + xr));
            } else if (spatial_mode == AUD_SE_SPATIAL_STEREO3D) {
                float theta = (0.25f * SFX_PI) * (1.0f + xr);
                float rear_att = (zf < 0.0f) ? (1.0f + 0.14f * zf) : 1.0f;
                g3d_l = dg * rear_att * cosf(theta);
                g3d_r = dg * rear_att * sinf(theta);
                if (zf < 0.0f) {
                    float fc = 18000.0f + zf * 12200.0f;
                    rear_lp_a = 1.0f - expf(-2.0f * SFX_PI * fc / (float)mix_sr);
                }
            } else {
                do_hrtf = 1;
                float rear_att = (zf < 0.0f) ? (1.0f + 0.16f * zf) : 1.0f;
                float raw_l = 1.0f - 0.38f * xr, raw_r = 1.0f + 0.38f * xr;
                float norm  = 1.0f / sqrtf(raw_l * raw_l + raw_r * raw_r);
                g3d_l = dg * rear_att * raw_l * norm;
                g3d_r = dg * rear_att * raw_r * norm;

                float alpha_l = sfx_clampf((xr <= 0.0f) ? (1.0f - 0.28f * xr) : (1.0f - 0.76f * xr), 0.22f, 1.30f);
                float alpha_r = sfx_clampf((xr >= 0.0f) ? (1.0f + 0.28f * xr) : (1.0f + 0.76f * xr), 0.22f, 1.30f);
                hs_b0_l = (1.0f + alpha_l * hs_beta) * hs_inv_d;
                hs_b1_l = (1.0f - alpha_l * hs_beta) * hs_inv_d;
                hs_b0_r = (1.0f + alpha_r * hs_beta) * hs_inv_d;
                hs_b1_r = (1.0f - alpha_r * hs_beta) * hs_inv_d;

                if (itd_s >= 0.0f) { delay_l = itd_s; delay_r = 0.0f; }
                else               { delay_l = 0.0f;  delay_r = -itd_s; }

                if (zf < 0.0f) {
                    float fc = 18000.0f + zf * 13200.0f;
                    rear_lp_a = 1.0f - expf(-2.0f * SFX_PI * fc / (float)mix_sr);
                }
            }
        }

        float rev_send_amt = 0.0f;
        if (use_rev && v->port != 0u && !(v->port == 3u && v->sub == 2u))
            rev_send_amt = v->is_3d ? (0.65f + 0.70f * (1.0f - dg)) : 0.35f;

        int voice_still_alive = 0;
        for (uint32_t wi = 0; wi < v->n_waves; wi++) {
            sfx_wave_t *w = &v->waves[wi];
            if (!w->active || !w->pcm_ptr || w->n_frames == 0) continue;

            double step = ((double)w->sample_rate / (double)mix_sr) * (double)v->pitch_ratio;
            if (step < 0.05) step = 0.05;
            if (step > 8.0)  step = 8.0;
            int fast_1to1 = (fabs(step - 1.0) < 1e-5) && (fabs(w->pos - floor(w->pos)) < 1e-5);

            if (v->is_3d && dg < 1e-4f) {
                w->pos += step * (double)n_frames;
                if (w->pos >= (double)w->n_frames) {
                    if (w->looping && w->loop_start < w->n_frames) {
                        double loop_len = (double)(w->n_frames - w->loop_start);
                        w->pos = (double)w->loop_start + fmod(w->pos - (double)w->loop_start, loop_len);
                        voice_still_alive = 1;
                    } else {
                        sfx_clear_wave_locked(w);
                    }
                } else {
                    voice_still_alive = 1;
                }
                continue;
            }

            float g2d_l = 1.0f, g2d_r = 1.0f;
            if (!v->is_3d) sfx_compute_2d_pan_gains(v->pan_2d, w->wave_pan_mb, &g2d_l, &g2d_r);

            float w_gain = w->wave_gain, mg = cur_master, ev = eff_start;
            int w_done = 0;

            for (size_t i = 0; i < n_frames; i++) {
                if (w->pos >= (double)w->n_frames) {
                    if (w->looping && w->loop_start < w->n_frames) {
                        double loop_len = (double)(w->n_frames - w->loop_start);
                        w->pos = (double)w->loop_start + fmod(w->pos - (double)w->loop_start, loop_len);
                    } else {
                        w_done = 1; break;
                    }
                }

                float s_l, s_r;
                if (w->channels == 2u) {
                    if (fast_1to1) {
                        uint32_t fi = (uint32_t)w->pos;
                        s_l = sfx_fetch_sample_raw(w->fmt, w->pcm_ptr, 2u, fi, 0u);
                        s_r = sfx_fetch_sample_raw(w->fmt, w->pcm_ptr, 2u, fi, 1u);
                    } else {
                        s_l = sfx_sample_cubic(w->fmt, w->pcm_ptr, 2u, 0u, w->n_frames, w->loop_start, w->looping, w->pos);
                        s_r = sfx_sample_cubic(w->fmt, w->pcm_ptr, 2u, 1u, w->n_frames, w->loop_start, w->looping, w->pos);
                    }
                } else {
                    float m = fast_1to1
                                  ? sfx_fetch_sample_raw(w->fmt, w->pcm_ptr, 1u, (uint32_t)w->pos, 0u)
                                  : sfx_sample_cubic(w->fmt, w->pcm_ptr, 1u, 0u, w->n_frames, w->loop_start, w->looping, w->pos);
                    s_l = s_r = m;
                }
                w->pos += step;

                float g_tot = mg * ev * w_gain;
                float out_l, out_r;
                if (!v->is_3d) {
                    out_l = s_l * g_tot * g2d_l;
                    out_r = s_r * g_tot * g2d_r;
                } else {
                    float mono = (w->channels == 2u) ? (0.5f * (s_l + s_r)) : s_l;
                    if (rear_lp_a < 0.999f) {
                        w->rear_lp_state += rear_lp_a * (mono - w->rear_lp_state);
                        mono = w->rear_lp_state;
                    } else {
                        w->rear_lp_state = mono;
                    }

                    if (do_hrtf) {
                        uint32_t wr = w->itd_wr;
                        w->itd_buf[wr] = mono;
                        w->itd_wr = (wr + 1u) & SFX_ITD_BUF_MASK;

                        float xl = mono, xr_s = mono;
                        if (delay_l > 0.01f) {
                            uint32_t d0 = (uint32_t)delay_l;
                            float frac = delay_l - (float)d0;
                            float a = w->itd_buf[(wr - d0) & SFX_ITD_BUF_MASK];
                            float b = w->itd_buf[(wr - d0 - 1u) & SFX_ITD_BUF_MASK];
                            xl = a + frac * (b - a);
                        }
                        if (delay_r > 0.01f) {
                            uint32_t d0 = (uint32_t)delay_r;
                            float frac = delay_r - (float)d0;
                            float a = w->itd_buf[(wr - d0) & SFX_ITD_BUF_MASK];
                            float b = w->itd_buf[(wr - d0 - 1u) & SFX_ITD_BUF_MASK];
                            xr_s = a + frac * (b - a);
                        }

                        float yl = hs_b0_l * xl + hs_b1_l * w->hs_x1_l - hs_a1 * w->hs_y1_l;
                        w->hs_x1_l = xl; w->hs_y1_l = yl;
                        float yr = hs_b0_r * xr_s + hs_b1_r * w->hs_x1_r - hs_a1 * w->hs_y1_r;
                        w->hs_x1_r = xr_s; w->hs_y1_r = yr;

                        out_l = yl * g_tot * g3d_l;
                        out_r = yr * g_tot * g3d_r;
                    } else {
                        out_l = mono * g_tot * g3d_l;
                        out_r = mono * g_tot * g3d_r;
                    }
                }

                mix_lr[i * 2u + 0u] += out_l;
                mix_lr[i * 2u + 1u] += out_r;
                if (rev_send_amt > 0.0f) {
                    rev_send[i * 2u + 0u] += out_l * rev_send_amt;
                    rev_send[i * 2u + 1u] += out_r * rev_send_amt;
                }
                mg += master_inc;
                ev += eff_inc;
            }

            if (w_done) sfx_clear_wave_locked(w);
            else        voice_still_alive = 1;
        }

        if (!voice_still_alive || fade_finished) {
            for (uint32_t wi = 0; wi < v->n_waves; wi++) sfx_clear_wave_locked(&v->waves[wi]);
            v->n_waves = 0;
            v->fading_out = 0;
            InterlockedExchange(&v->playing, 0);
        } else {
            any_active = 1;
        }
    }

    for (uint32_t ti = 0; ti < SFX_MAX_FADE_TAILS; ti++) {
        sfx_fade_tail_t *t = &g_sfx.tails[ti];
        if (!t->active || !t->pcm_ptr || t->n_frames == 0 || t->rem_frames == 0) {
            if (t->active) sfx_clear_tail_locked(t);
            continue;
        }
        float inv_tot = 1.0f / (float)t->total_frames, mg = cur_master;
        int done = 0;
        for (size_t i = 0; i < n_frames; i++) {
            if (t->rem_frames == 0 || t->pos >= (double)t->n_frames) {
                if (t->rem_frames > 0 && t->looping && t->loop_start < t->n_frames) {
                    double loop_len = (double)(t->n_frames - t->loop_start);
                    t->pos = (double)t->loop_start + fmod(t->pos - (double)t->loop_start, loop_len);
                } else {
                    done = 1; break;
                }
            }
            float f = (float)t->rem_frames * inv_tot;
            float env = f * f * mg;
            float s_l = sfx_sample_cubic(t->fmt, t->pcm_ptr, t->channels, 0u, t->n_frames, t->loop_start, t->looping, t->pos);
            float s_r = (t->channels == 2u)
                            ? sfx_sample_cubic(t->fmt, t->pcm_ptr, 2u, 1u, t->n_frames, t->loop_start, t->looping, t->pos)
                            : s_l;
            mix_lr[i * 2u + 0u] += s_l * t->gain_l * env;
            mix_lr[i * 2u + 1u] += s_r * t->gain_r * env;
            t->pos += (double)t->step;
            t->rem_frames--;
            mg += master_inc;
        }
        if (done || t->rem_frames == 0) sfx_clear_tail_locked(t);
        else any_active = 1;
    }

    LeaveCriticalSection(&g_sfx.cs);

    if (use_rev) {
        sfx_reverb_process(&g_sfx.reverb, rev_send, mix_lr, n_frames, mix_sr, rev_wet);
        if (g_sfx.reverb.active) any_active = 1;
    }
    if (!any_active) InterlockedExchange(&g_sfx.has_audio, 0);
}

/* ---- Voice Start / Update / Stop ---- */
static int sfx_start_voice_from_obj(uint8_t *p_driver, const uint8_t *p_voice,
                                    const uint8_t *p_desc, int is_3d, int *out_need_bus)
{
    uint32_t idx   = *(const uint32_t *)(p_desc + SM5_OFF_SEDESC_IDX);
    uint8_t  port  = *(const uint8_t  *)(p_desc + SM5_OFF_SEDESC_PORT);
    uint8_t  sub   = *(const uint8_t  *)(p_desc + SM5_OFF_SEDESC_SUB);
    uint8_t  prog  = *(const uint8_t  *)(p_desc + SM5_OFF_SEDESC_PROG);
    uint8_t  prio  = *(const uint8_t  *)(p_desc + SM5_OFF_SEDESC_PRIO);
    float    f_vol = *(const float    *)(p_desc + SM5_OFF_SEDESC_VOL);
    float    f_pit = *(const float    *)(p_desc + SM5_OFF_SEDESC_PITCH);
    (void)p_voice;

    if (idx >= SFX_MAX_VOICES) return -5;

    uint32_t max_ports = *(const uint32_t *)(p_driver + SM5_OFF_SEDRV_MAX_PORTS);
    const uint8_t *p_ports = *(const uint8_t * const *)(p_driver + SM5_OFF_SEDRV_PORTS_PTR);
    if (!sm5_is_valid_ptr(p_ports) || port >= max_ports) return -5;

    const uint8_t *p_port = p_ports + (size_t)port * SM5_SEPORT_STRIDE;
    uint8_t num_banks = *(const uint8_t *)(p_port + SM5_OFF_SEPORT_NUM_BANKS);
    const uintptr_t *a_banks = *(const uintptr_t * const *)(p_port + SM5_OFF_SEPORT_BANKS_PTR);
    if (!sm5_is_valid_ptr(a_banks) || sub >= num_banks) return -5;

    const uint8_t *p_hbw = (const uint8_t *)a_banks[(size_t)sub * 2u + 0u];
    const uint8_t *p_dbw = (const uint8_t *)a_banks[(size_t)sub * 2u + 1u];
    if (!sm5_is_valid_ptr(p_hbw) || !sm5_is_valid_ptr(p_dbw)) return -5;

    uint16_t n_progs = *(const uint16_t *)(p_hbw + 2u);
    if (prog >= n_progs) return -5;
    uint32_t prog_off = *(const uint32_t *)(p_hbw + 8u + (size_t)prog * 4u);
    if (prog_off < 8u) return -5;

    const uint8_t *p_prog = p_hbw + prog_off;
    uint8_t n_waves = *(const uint8_t *)(p_prog + 3u);
    if (n_waves == 0u) return -5;
    if (n_waves > SFX_MAX_WAVES_PER_VOICE) n_waves = SFX_MAX_WAVES_PER_VOICE;

    int32_t bank_id = -1, se_id = -1;
    sfx_resolve_se_ids(port, sub, prog, &bank_id, &se_id);

    sfx_owned_clip_t *ov_clip = sfx_acquire_override_clip(se_id, bank_id, prog);

    sfx_wave_t prep[SFX_MAX_WAVES_PER_VOICE];
    uint32_t   prep_cnt = 0;
    memset(prep, 0, sizeof(prep));

    if (ov_clip) {
        const uint8_t *w0 = p_prog + 4u;
        uint16_t wflags   = *(const uint16_t *)(w0 + 0x1Cu);
        int16_t  vol_mb   = *(const int16_t  *)(w0 + 0x1Eu);
        prep[0].active      = 1;
        prep[0].fmt         = SFX_PCM_F32;
        prep[0].pcm_ptr     = ov_clip->pcm;
        prep[0].owned_clip  = ov_clip;
        prep[0].n_frames    = ov_clip->frames;
        prep[0].channels    = ov_clip->channels;
        prep[0].sample_rate = ov_clip->sample_rate;
        prep[0].loop_start  = 0u;
        prep[0].looping     = (wflags & 1u) != 0u;
        prep[0].wave_gain   = (vol_mb <= -10000) ? 1.0f : sfx_mb_to_linear(vol_mb);
        prep_cnt = 1u;
    } else {
        for (uint8_t wi = 0; wi < n_waves; wi++) {
            const uint8_t *wd  = p_prog + 4u + (size_t)wi * 36u;
            uint32_t sr_f      = *(const uint32_t *)(wd + 0x00u);
            uint16_t blk_align = *(const uint16_t *)(wd + 0x04u);
            uint16_t spb       = *(const uint16_t *)(wd + 0x06u);
            uint32_t n_frames  = *(const uint32_t *)(wd + 0x0Cu);
            uint32_t data_off  = *(const uint32_t *)(wd + 0x10u);
            uint32_t data_sz   = *(const uint32_t *)(wd + 0x14u);
            uint32_t loop_st   = *(const uint32_t *)(wd + 0x18u);
            uint16_t wflags    = *(const uint16_t *)(wd + 0x1Cu);
            int16_t  vol_mb    = *(const int16_t  *)(wd + 0x1Eu);
            int16_t  pan_mb    = *(const int16_t  *)(wd + 0x22u);

            uint32_t sr = sr_f & 0x07FFFFFFu;
            uint32_t ch = (sr_f >> 27) & 7u;
            int is_adpcm = ((sr_f & 0x80000000u) != 0u);
            int is_16bit = ((sr_f & 0xC0000000u) != 0u);

            if (sr < 4000u || sr > 192000u || ch < 1u || ch > 2u || n_frames == 0u) continue;
            if (vol_mb <= -10000 && n_waves > 1u) continue;

            sfx_wave_t *pw  = &prep[prep_cnt];
            pw->active      = 1;
            pw->n_frames    = n_frames;
            pw->channels    = ch;
            pw->sample_rate = sr;
            pw->loop_start  = (loop_st < n_frames) ? loop_st : 0u;
            pw->looping     = (wflags & 1u) != 0u;
            pw->wave_gain   = sfx_mb_to_linear(vol_mb);
            pw->wave_pan_mb = (int)pan_mb;

            if (is_adpcm) {
                sfx_owned_clip_t *dec = sfx_decode_ima_adpcm(p_dbw + data_off, data_sz,
                                                             n_frames, ch, sr, blk_align, spb);
                if (!dec) continue;
                pw->fmt        = SFX_PCM_F32;
                pw->pcm_ptr    = dec->pcm;
                pw->owned_clip = dec;
            } else {
                pw->fmt        = is_16bit ? SFX_PCM_S16 : SFX_PCM_U8;
                pw->pcm_ptr    = p_dbw + data_off;
                pw->owned_clip = NULL;
            }
            prep_cnt++;
        }
    }

    if (prep_cnt == 0u) return -4;

    float pitch_c = sfx_clampf(f_pit, -2.0f, 1.0f);
    float pitch_r = (pitch_c == 0.0f) ? 1.0f : (float)pow(2.0, (double)pitch_c);
    float vol_c   = sfx_clampf(f_vol, 0.0f, 32.0f);
    int   mix_sr  = aud_out_get_mix_sample_rate();

    EnterCriticalSection(&g_sfx.cs);
    sfx_voice_t *v = &g_sfx.voices[idx];
    if (InterlockedCompareExchange(&v->playing, 0, 0) && v->n_waves > 0)
        sfx_move_voice_to_fade_tails_locked(v, mix_sr);
    else
        for (uint32_t wi = 0; wi < SFX_MAX_WAVES_PER_VOICE; wi++) sfx_clear_wave_locked(&v->waves[wi]);

    v->is_3d          = is_3d;
    v->port           = port;
    v->sub            = sub;
    v->prog           = prog;
    v->prio           = prio;
    v->se_id          = se_id;
    v->n_waves        = prep_cnt;
    v->target_vol     = vol_c;
    v->cur_vol        = vol_c;
    v->pitch_oct      = pitch_c;
    v->pitch_ratio    = pitch_r;
    v->fading_out     = 0;
    v->fade_rem_sec   = 0.0f;
    v->fade_total_sec = 0.0f;
    v->spatial_inited = 0;

    if (!is_3d) {
        v->pan_2d = sfx_clampf(*(const float *)(p_desc + SM5_OFF_SEDESC_PAN_OR_POS), -1.0f, 1.0f);
    } else {
        const float *pos = (const float *)(p_desc + SM5_OFF_SEDESC_PAN_OR_POS);
        const float *vel = (const float *)(p_desc + SM5_OFF_SEDESC_VEL);
        v->pos_3d[0] = pos[0]; v->pos_3d[1] = pos[1]; v->pos_3d[2] = pos[2];
        v->vel_3d[0] = vel[0]; v->vel_3d[1] = vel[1]; v->vel_3d[2] = vel[2];
        v->min_dist  = *(const float *)(p_desc + SM5_OFF_SEDESC_MIN_DIST);
        v->max_dist  = *(const float *)(p_desc + SM5_OFF_SEDESC_MAX_DIST);
        if (!(v->min_dist > 0.0f))        v->min_dist = 200.0f;
        if (!(v->max_dist > v->min_dist)) v->max_dist = 50000.0f;
    }

    for (uint32_t wi = 0; wi < prep_cnt; wi++) v->waves[wi] = prep[wi];
    InterlockedExchange(&v->playing, 1);
    InterlockedExchange(&g_sfx.has_audio, 1);
    LeaveCriticalSection(&g_sfx.cs);

    g_sfx.idle_ticks = 0u;
    if (!g_sfx.bus_running && out_need_bus) *out_need_bus = 1;
    return 0;
}

static void sfx_update_voice_params(const uint8_t *p_desc, uint16_t dirty_mask)
{
    uint32_t idx = *(const uint32_t *)(p_desc + SM5_OFF_SEDESC_IDX);
    if (idx >= SFX_MAX_VOICES) return;

    EnterCriticalSection(&g_sfx.cs);
    sfx_voice_t *v = &g_sfx.voices[idx];
    if (InterlockedCompareExchange(&v->playing, 0, 0)) {
        if (dirty_mask & 0x01u)
            v->target_vol = sfx_clampf(*(const float *)(p_desc + SM5_OFF_SEDESC_VOL), 0.0f, 32.0f);
        if (dirty_mask & 0x02u) {
            float pc = sfx_clampf(*(const float *)(p_desc + SM5_OFF_SEDESC_PITCH), -2.0f, 1.0f);
            v->pitch_oct   = pc;
            v->pitch_ratio = (pc == 0.0f) ? 1.0f : (float)pow(2.0, (double)pc);
        }
        if (dirty_mask & 0x04u)
            v->pan_2d = sfx_clampf(*(const float *)(p_desc + SM5_OFF_SEDESC_PAN_OR_POS), -1.0f, 1.0f);
        if (dirty_mask & 0x08u) {
            const float *pos = (const float *)(p_desc + SM5_OFF_SEDESC_PAN_OR_POS);
            v->pos_3d[0] = pos[0]; v->pos_3d[1] = pos[1]; v->pos_3d[2] = pos[2];
        }
        if (dirty_mask & 0x10u) {
            const float *vel = (const float *)(p_desc + SM5_OFF_SEDESC_VEL);
            v->vel_3d[0] = vel[0]; v->vel_3d[1] = vel[1]; v->vel_3d[2] = vel[2];
        }
        if (dirty_mask & 0x20u) {
            float md = *(const float *)(p_desc + SM5_OFF_SEDESC_MIN_DIST);
            if (md > 0.0f) v->min_dist = md;
        }
        if (dirty_mask & 0x40u) {
            float xd = *(const float *)(p_desc + SM5_OFF_SEDESC_MAX_DIST);
            if (xd > v->min_dist) v->max_dist = xd;
        }
    }
    LeaveCriticalSection(&g_sfx.cs);
}

static void sfx_stop_voice_from_obj(const uint8_t *p_voice, const uint8_t *p_desc)
{
    uint32_t idx        = *(const uint32_t *)(p_desc + SM5_OFF_SEDESC_IDX);
    uint32_t stop_flags = *(const uint32_t *)(p_voice + SM5_OFF_SEOBJ_STOP_FLAGS);
    uint32_t timeout_ms = ((stop_flags & 2u) != 0u) ? *(const uint32_t *)(p_voice + SM5_OFF_SEOBJ_STOP_MS) : 0u;
    if (idx >= SFX_MAX_VOICES) return;
    if (timeout_ms > 30000u) timeout_ms = 30000u;

    int mix_sr = aud_out_get_mix_sample_rate();
    EnterCriticalSection(&g_sfx.cs);
    sfx_voice_t *v = &g_sfx.voices[idx];
    if (InterlockedCompareExchange(&v->playing, 0, 0)) {
        if (timeout_ms > 0u) {
            float sec = (float)timeout_ms * 0.001f;
            v->fading_out = 1; v->fade_rem_sec = sec; v->fade_total_sec = sec;
        } else {
            InterlockedExchange(&v->playing, 0);
            v->fading_out = 0;
            sfx_move_voice_to_fade_tails_locked(v, mix_sr);
        }
    }
    LeaveCriticalSection(&g_sfx.cs);
}

/* ---- C Hook Callbacks ---- */
int __cdecl __attribute__((used, noinline)) aud_sfx_c_update_3d_params(uint8_t *p_se_mgr)
    __asm__("_aud_sfx_c_update_3d_params");
int __cdecl __attribute__((used, noinline)) aud_sfx_c_update_3d_params(uint8_t *p_se_mgr)
{
    if (!sm5_is_valid_ptr(p_se_mgr)) return 0;

    uint8_t *p_driver = p_se_mgr + SM5_OFF_SEMGR_DRIVER;
    uint8_t *p_core   = *(uint8_t **)(p_se_mgr + SM5_OFF_SEMGR_CORE);
    int just_bound = 0;

    if (g_sfx.p_se_mgr != p_se_mgr) {
        g_sfx.p_se_mgr = p_se_mgr;
        g_sfx.p_driver = p_driver;
        g_sfx.p_core   = p_core;
        just_bound = 1;
        SM5_LOGI("sfx", "Bound KslSeManagerCore=%p driver=%p core=%p (spatial=%d reverb=%.2f)",
                 (void *)p_se_mgr, (void *)p_driver, (void *)p_core,
                 g_cfg_spatial_mode, (double)g_cfg_reverb_wet);
    }

    int need_bus = 0;
    LPCRITICAL_SECTION mgr_cs = (LPCRITICAL_SECTION)(p_se_mgr + SM5_OFF_SEMGR_CS);
    EnterCriticalSection(mgr_cs);

    DWORD now_tick = GetTickCount();
    if (*(uint8_t *)(p_driver + SM5_OFF_SEDRV_FADE_INIT) != 0u) {
        *(uint8_t *)(p_driver + SM5_OFF_SEDRV_FADE_INIT)  = 0u;
        *(DWORD   *)(p_driver + SM5_OFF_SEDRV_FADE_START) = now_tick;
    } else {
        uint32_t dur = *(uint32_t *)(p_driver + SM5_OFF_SEDRV_FADE_DUR);
        if (dur != 0u) {
            uint32_t elapsed = now_tick - *(DWORD *)(p_driver + SM5_OFF_SEDRV_FADE_START);
            float f_from = *(float *)(p_driver + SM5_OFF_SEDRV_FADE_FROM);
            float f_to   = *(float *)(p_driver + SM5_OFF_SEDRV_FADE_TO);
            float f_cur;
            if (elapsed >= dur) {
                f_cur = f_to;
                *(uint32_t *)(p_driver + SM5_OFF_SEDRV_FADE_DUR) = 0u;
            } else {
                f_cur = f_from + (f_to - f_from) * ((float)elapsed / (float)dur);
            }
            *(float *)(p_driver + SM5_OFF_SEDRV_MASTER_VOL) = f_cur;
        }
    }

    float master_vol = (*(uint8_t *)(p_driver + SM5_OFF_SEDRV_MUTE) != 0u)
                           ? 0.0f : *(float *)(p_driver + SM5_OFF_SEDRV_MASTER_VOL);
    master_vol = sfx_clampf(master_vol, 0.0f, 1.5f);
    if (g_cfg_gain_trim_db != 0.0f && master_vol > 0.0f)
        master_vol *= (float)pow(10.0, (double)g_cfg_gain_trim_db / 20.0);

    sfx_listener_t lst;
    sfx_snapshot_listener(p_core, &lst);
    EnterCriticalSection(&g_sfx.cs);
    g_sfx.target_master_vol = master_vol;
    if (just_bound) g_sfx.cur_master_vol = master_vol;
    g_sfx.listener = lst;
    LeaveCriticalSection(&g_sfx.cs);

    uint8_t *p_voice = *(uint8_t **)(p_se_mgr + SM5_OFF_SEMGR_ACTIVE_HEAD);
    while (sm5_is_valid_ptr(p_voice)) {
        uint16_t dirty = *(uint16_t *)(p_voice + SM5_OFF_SEOBJ_DIRTY);
        if (dirty != 0u) {
            const int32_t *vbase  = *(const int32_t * const *)(p_voice + SM5_OFF_SEOBJ_VBASE);
            if (!sm5_is_valid_ptr(vbase)) {
                p_voice = *(uint8_t **)(p_voice + SM5_OFF_SEOBJ_NEXT);
                continue;
            }
            const uint8_t *p_desc = p_voice + 8u + (uintptr_t)vbase[1];
            if (dirty & 0x4000u) {
                int is_3d = (*(uint16_t *)(p_voice + SM5_OFF_SEOBJ_STATUS) & 0x20u) != 0u;
                int hr = sfx_start_voice_from_obj(p_driver, p_voice, p_desc, is_3d, &need_bus);
                *(uint16_t *)(p_voice + SM5_OFF_SEOBJ_DIRTY) = 0u;
                if (hr >= 0) *(uint16_t *)(p_voice + SM5_OFF_SEOBJ_STATUS) |= 1u;
            } else {
                if (dirty & 0x007Fu) sfx_update_voice_params(p_desc, dirty & 0x007Fu);
                if (dirty & 0x8000u) sfx_stop_voice_from_obj(p_voice, p_desc);
                *(uint16_t *)(p_voice + SM5_OFF_SEOBJ_DIRTY) = 0u;
            }
        }
        p_voice = *(uint8_t **)(p_voice + SM5_OFF_SEOBJ_NEXT);
    }

    LeaveCriticalSection(mgr_cs);

    if (need_bus && !g_sfx.bus_running && aud_out_set_se_active(1))
        g_sfx.bus_running = 1;
    return 0;
}

int __cdecl __attribute__((used, noinline)) aud_sfx_c_commit_flush(uint8_t *p_driver)
    __asm__("_aud_sfx_c_commit_flush");
int __cdecl __attribute__((used, noinline)) aud_sfx_c_commit_flush(uint8_t *p_driver)
{
    (void)p_driver;
    if (InterlockedCompareExchange(&g_sfx.retired_count, 0, 0) > 0) sfx_gc_retired_clips();
    if (g_sfx.bus_running) {
        if (InterlockedCompareExchange(&g_sfx.has_audio, 0, 0) == 0) {
            if (++g_sfx.idle_ticks >= SFX_IDLE_SLEEP_TICKS) {
                g_sfx.bus_running = 0;
                g_sfx.idle_ticks  = 0u;
                aud_out_set_se_active(0);
            }
        } else {
            g_sfx.idle_ticks = 0u;
        }
    }
    return 0;
}

int __cdecl __attribute__((used, noinline)) aud_sfx_c_update_voice_states(uint8_t *p_se_mgr)
    __asm__("_aud_sfx_c_update_voice_states");
int __cdecl __attribute__((used, noinline)) aud_sfx_c_update_voice_states(uint8_t *p_se_mgr)
{
    if (!sm5_is_valid_ptr(p_se_mgr)) return 0;

    uint32_t num_2d  = *(const uint32_t *)(p_se_mgr + SM5_OFF_SEMGR_NUM_2D);
    uint32_t num_3d  = *(const uint32_t *)(p_se_mgr + SM5_OFF_SEMGR_NUM_3D);
    uint32_t n_total = num_2d + num_3d;
    uint8_t *p_mask  = *(uint8_t **)(p_se_mgr + SM5_OFF_SEMGR_MASK_PTR);

    if (sm5_is_valid_ptr(p_mask) && n_total > 0u) {
        uint32_t lim = (n_total < SFX_MAX_VOICES) ? n_total : SFX_MAX_VOICES;
        for (uint32_t i = 0; i < lim; i++)
            p_mask[i] = (InterlockedCompareExchange(&g_sfx.voices[i].playing, 0, 0) != 0) ? 1u : 0u;
        if (n_total > lim) memset(p_mask + lim, 0, n_total - lim);
    }

    uint8_t *p_voice = *(uint8_t **)(p_se_mgr + SM5_OFF_SEMGR_ACTIVE_HEAD);
    while (sm5_is_valid_ptr(p_voice)) {
        uint8_t *p_next = *(uint8_t **)(p_voice + SM5_OFF_SEOBJ_NEXT);
        uint16_t flags  = *(uint16_t *)(p_voice + SM5_OFF_SEOBJ_STATUS);
        int alive = 0;

        if (flags & 1u) {
            const int32_t *vbase = *(const int32_t * const *)(p_voice + SM5_OFF_SEOBJ_VBASE);
            if (!sm5_is_valid_ptr(vbase)) {
                p_voice = p_next;
                continue;
            }
            uint32_t idx = *(const uint32_t *)(p_voice + 8u + (uintptr_t)vbase[1]);
            if (sm5_is_valid_ptr(p_mask) && idx < n_total && (p_mask[idx] & 1u))
                alive = 1;
            else
                *(uint16_t *)(p_voice + SM5_OFF_SEOBJ_STATUS) = (uint16_t)(flags & ~1u);
        }
        if (!alive && ((*(uint16_t *)(p_voice + SM5_OFF_SEOBJ_STATUS) & 0x40u) == 0u)) {
            if (g_sfx_fn_release_voice)
                g_sfx_fn_release_voice(p_se_mgr, p_voice);
        }
        p_voice = p_next;
    }
    return 0;
}

int __cdecl __attribute__((used, noinline)) aud_sfx_c_stop_bank_voices(uint8_t *p_driver,
                                                                       int32_t n_port_arg,
                                                                       int32_t n_sub_arg)
    __asm__("_aud_sfx_c_stop_bank_voices");
int __cdecl __attribute__((used, noinline)) aud_sfx_c_stop_bank_voices(uint8_t *p_driver,
                                                                       int32_t n_port_arg,
                                                                       int32_t n_sub_arg)
{
    uint8_t n_port = (uint8_t)(n_port_arg & 0xFF);
    uint8_t n_sub  = (uint8_t)(n_sub_arg  & 0xFF);
    (void)p_driver;
    if (!g_sfx.cs_ready) return 0;

    EnterCriticalSection(&g_sfx.cs);
    for (uint32_t vi = 0; vi < SFX_MAX_VOICES; vi++) {
        sfx_voice_t *v = &g_sfx.voices[vi];
        if (v->port == n_port && v->sub == n_sub &&
            (InterlockedCompareExchange(&v->playing, 0, 0) || v->n_waves > 0)) {
            InterlockedExchange(&v->playing, 0);
            v->fading_out = 0;
            for (uint32_t wi = 0; wi < SFX_MAX_WAVES_PER_VOICE; wi++)
                sfx_clear_wave_locked(&v->waves[wi]);
            v->n_waves = 0;
        }
    }
    for (uint32_t ti = 0; ti < SFX_MAX_FADE_TAILS; ti++) {
        sfx_fade_tail_t *t = &g_sfx.tails[ti];
        if (t->active && t->port == n_port && t->sub == n_sub)
            sfx_clear_tail_locked(t);
    }
    LeaveCriticalSection(&g_sfx.cs);
    return 0;
}

void __cdecl __attribute__((used, noinline)) aud_sfx_c_driver_release(uint8_t *p_driver)
    __asm__("_aud_sfx_c_driver_release");
void __cdecl __attribute__((used, noinline)) aud_sfx_c_driver_release(uint8_t *p_driver)
{
    (void)p_driver;
    if (!g_sfx.cs_ready) return;

    EnterCriticalSection(&g_sfx.cs);
    InterlockedExchange(&g_sfx.has_audio, 0);
    for (uint32_t vi = 0; vi < SFX_MAX_VOICES; vi++) {
        sfx_voice_t *v = &g_sfx.voices[vi];
        InterlockedExchange(&v->playing, 0);
        for (uint32_t wi = 0; wi < SFX_MAX_WAVES_PER_VOICE; wi++)
            sfx_clear_wave_locked(&v->waves[wi]);
        v->n_waves = 0;
    }
    for (uint32_t ti = 0; ti < SFX_MAX_FADE_TAILS; ti++)
        sfx_clear_tail_locked(&g_sfx.tails[ti]);
    g_sfx.p_se_mgr = NULL;
    g_sfx.p_driver = NULL;
    g_sfx.p_core   = NULL;
    LeaveCriticalSection(&g_sfx.cs);

    if (g_sfx.bus_running) {
        g_sfx.bus_running = 0;
        aud_out_set_se_active(0);
    }
    sfx_gc_retired_clips();
}

/* ---- Naked x86 Assembly Stubs (IDA CFG + depth<=10 LTCG: 0 live XMM conflicts) ---- */
extern void aud_stub_sfx_update_params(void);
extern void aud_stub_sfx_commit_flush(void);
extern void aud_stub_sfx_update_states(void);
extern void aud_stub_sfx_stop_bank(void);
extern void aud_stub_sfx_drv_release(void);

__asm__(
    ".globl _aud_stub_sfx_update_params\n"
    "_aud_stub_sfx_update_params:\n"
    "  push ecx\n"
    "  call _aud_sfx_c_update_3d_params\n"
    "  add  esp, 4\n"
    "  ret\n"

    ".globl _aud_stub_sfx_commit_flush\n"
    "_aud_stub_sfx_commit_flush:\n"
    "  push ecx\n"
    "  push edx\n"
    "  push eax\n"
    "  call _aud_sfx_c_commit_flush\n"
    "  add  esp, 4\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  ret\n"

    ".globl _aud_stub_sfx_update_states\n"
    "_aud_stub_sfx_update_states:\n"
    "  push dword ptr [esp+4]\n"
    "  call _aud_sfx_c_update_voice_states\n"
    "  add  esp, 4\n"
    "  ret  4\n"

    ".globl _aud_stub_sfx_stop_bank\n"
    "_aud_stub_sfx_stop_bank:\n"
    "  push dword ptr [esp+12]\n"
    "  push dword ptr [esp+12]\n"
    "  push dword ptr [esp+12]\n"
    "  call _aud_sfx_c_stop_bank_voices\n"
    "  add  esp, 12\n"
    "  ret  12\n"

    ".globl _aud_stub_sfx_drv_release\n"
    "_aud_stub_sfx_drv_release:\n"
    "  push ecx\n"
    "  push edx\n"
    "  push edi\n"
    "  call _aud_sfx_c_driver_release\n"
    "  add  esp, 4\n"
    "  pop  edx\n"
    "  pop  ecx\n"
    "  jmp  dword ptr [_g_aud_sfx_tramp_drv_release]\n"
);

/* ---- Install / Shutdown ---- */
int aud_sfx_install(void)
{
    if (!g_cfg_enable) {
        SM5_LOGI("sfx", "Disabled by config (SE.Enable=0)");
        return 1;
    }
    if (!g_va.audio.fn_se_mgr_update_params || !g_va.audio.fn_se_drv_commit_flush ||
        !g_va.audio.fn_se_mgr_update_states || !g_va.audio.fn_se_drv_stop_bank ||
        !g_va.audio.fn_se_drv_release       || !g_va.audio.fn_se_mgr_release_voice) {
        SM5_LOGW("sfx", "SE HAL VAs not populated for this EXE profile -> skipped");
        return 0;
    }

    g_sfx_fn_release_voice = (pfn_ksl_release_voice_t)g_va.audio.fn_se_mgr_release_voice;

    if (!g_sfx.cs_ready) {
        memset(&g_sfx, 0, sizeof(g_sfx));
        InitializeCriticalSection(&g_sfx.cs);
        g_sfx.cs_ready          = 1;
        g_sfx.target_master_vol = 1.0f;
        g_sfx.cur_master_vol    = 1.0f;
        sfx_snapshot_listener(NULL, &g_sfx.listener);
    }

    if (g_cfg_override_dir[0]) {
        char ov_path[MAX_PATH];
        if ((g_cfg_override_dir[0] && g_cfg_override_dir[1] == ':') || g_cfg_override_dir[0] == '\\') {
            lstrcpynA(ov_path, g_cfg_override_dir, MAX_PATH);
        } else {
            _snprintf(ov_path, sizeof(ov_path), "%s\\%s", g_sm5_mod_dir, g_cfg_override_dir);
            ov_path[sizeof(ov_path) - 1] = '\0';
            if (!dir_exists_s(ov_path)) {
                char legacy[MAX_PATH];
                _snprintf(legacy, sizeof(legacy), "%s\\_mediamod\\%s", g_sm5_game_dir, g_cfg_override_dir);
                legacy[sizeof(legacy) - 1] = '\0';
                if (dir_exists_s(legacy)) lstrcpynA(ov_path, legacy, MAX_PATH);
            }
        }
        sfx_scan_overrides_dir(ov_path);
    }

    static const uint8_t e_upd_p[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8 };
    static const uint8_t e_flush[5] = { 0x51, 0x56, 0x8B, 0xF0, 0x57 };
    static const uint8_t e_upd_s[6] = { 0x53, 0x8B, 0x5C, 0x24, 0x08, 0x56 };
    static const uint8_t e_stopb[6] = { 0x53, 0x8A, 0x5C, 0x24, 0x0C, 0x56 };
    static const uint8_t e_rel[7]   = { 0x51, 0x53, 0x33, 0xDB, 0x39, 0x5F, 0x0C };

    /* Atomic all-or-nothing prologue verification before patching any byte */
    if (!sm5_hook_verify_masked(g_va.audio.fn_se_mgr_update_params, e_upd_p, NULL, sizeof(e_upd_p)) ||
        !sm5_hook_verify_masked(g_va.audio.fn_se_drv_commit_flush,  e_flush, NULL, sizeof(e_flush)) ||
        !sm5_hook_verify_masked(g_va.audio.fn_se_mgr_update_states, e_upd_s, NULL, sizeof(e_upd_s)) ||
        !sm5_hook_verify_masked(g_va.audio.fn_se_drv_stop_bank,     e_stopb, NULL, sizeof(e_stopb)) ||
        !sm5_hook_verify_masked(g_va.audio.fn_se_drv_release,       e_rel,   NULL, sizeof(e_rel))) {
        SM5_LOGE("sfx", "Atomic prologue check failed -> SE HAL staying passthrough");
        return 0;
    }

    aud_out_register_se_source(sfx_mix_callback, NULL);

    int ok = 1;
    ok &= sm5_hook_install_detour(g_va.audio.fn_se_mgr_update_params, e_upd_p, NULL, sizeof(e_upd_p),
                                  (void *)aud_stub_sfx_update_params, &g_aud_sfx_tramp_update_params, "sfx.update_params");
    ok &= sm5_hook_install_detour(g_va.audio.fn_se_drv_commit_flush, e_flush, NULL, sizeof(e_flush),
                                  (void *)aud_stub_sfx_commit_flush, &g_aud_sfx_tramp_commit_flush, "sfx.commit_flush");
    ok &= sm5_hook_install_detour(g_va.audio.fn_se_mgr_update_states, e_upd_s, NULL, sizeof(e_upd_s),
                                  (void *)aud_stub_sfx_update_states, &g_aud_sfx_tramp_update_states, "sfx.update_states");
    ok &= sm5_hook_install_detour(g_va.audio.fn_se_drv_stop_bank, e_stopb, NULL, sizeof(e_stopb),
                                  (void *)aud_stub_sfx_stop_bank, &g_aud_sfx_tramp_stop_bank, "sfx.stop_bank");
    ok &= sm5_hook_install_detour(g_va.audio.fn_se_drv_release, e_rel, NULL, sizeof(e_rel),
                                  (void *)aud_stub_sfx_drv_release, &g_aud_sfx_tramp_drv_release, "sfx.drv_release");

    g_sfx.installed = ok;
    SM5_LOGI("sfx", "Installed (ok=%d spatial=%s reverb=%.2f trim=%+.1fdB ov=%u)",
             ok,
             (g_cfg_spatial_mode == AUD_SE_SPATIAL_HRTF) ? "hrtf" :
             (g_cfg_spatial_mode == AUD_SE_SPATIAL_STEREO3D) ? "stereo3d" : "legacy",
             (double)g_cfg_reverb_wet, (double)g_cfg_gain_trim_db, (unsigned)g_sfx.ov_count);
    return ok;
}

void aud_sfx_shutdown(int process_terminating)
{
    if (!g_sfx.cs_ready) return;
    if (process_terminating) {
        InterlockedExchange(&g_sfx.has_audio, 0);
        g_sfx.bus_running = 0;
        g_sfx.installed   = 0;
        g_sfx.cs_ready    = 0;
        return;
    }
    aud_out_register_se_source(NULL, NULL);
    g_sfx.bus_running = 0;

    EnterCriticalSection(&g_sfx.cs);
    InterlockedExchange(&g_sfx.has_audio, 0);
    for (uint32_t vi = 0; vi < SFX_MAX_VOICES; vi++) {
        InterlockedExchange(&g_sfx.voices[vi].playing, 0);
        for (uint32_t wi = 0; wi < SFX_MAX_WAVES_PER_VOICE; wi++)
            sfx_clear_wave_locked(&g_sfx.voices[vi].waves[wi]);
        g_sfx.voices[vi].n_waves = 0;
    }
    for (uint32_t ti = 0; ti < SFX_MAX_FADE_TAILS; ti++)
        sfx_clear_tail_locked(&g_sfx.tails[ti]);
    LeaveCriticalSection(&g_sfx.cs);

    if (g_sfx.overrides) {
        for (size_t i = 0; i < g_sfx.ov_count; i++) {
            if (g_sfx.overrides[i].cached) {
                EnterCriticalSection(&g_sfx.cs);
                sfx_clip_retire_locked(g_sfx.overrides[i].cached);
                LeaveCriticalSection(&g_sfx.cs);
                g_sfx.overrides[i].cached = NULL;
            }
        }
        free(g_sfx.overrides);
        g_sfx.overrides = NULL; g_sfx.ov_count = 0; g_sfx.ov_cap = 0;
    }
    sfx_gc_retired_clips();
    DeleteCriticalSection(&g_sfx.cs);
    g_sfx.cs_ready = 0;
    g_sfx.installed = 0;
    SM5_LOGI("sfx", "Shutdown");
}
