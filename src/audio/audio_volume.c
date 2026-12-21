/* ============================================================================
 * audio_volume.c - Unified Volume Bus Mapping & Loudness Calibration
 * ============================================================================ */
#include "audio_volume.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"
#include <math.h>

static int   g_link_voice_vol    = 1;
static int   g_respect_cap       = 1;
static float g_movie_trim_db     = 4.5f;
static float g_center_boost_db   = 0.0f;

static volatile float g_override_master_cap = 0.0f;
static volatile float g_override_bgm_base   = 0.0f;
static int  (*g_voice_playing_probe)(void) = NULL;

static const sm5_param_t k_audio_vol_params[] = {
    { "Audio", "LinkVoiceVolume",    "SM5MEDIA_LINKVOICE",   "Link Movie to Voice Slider",
      "Bind movie loudness to in-game Voice volume slider (0..15)",
      SM5_PARAM_BOOL,  SM5_APPLY_LIVE, SM5_PF_NONE, &g_link_voice_vol,  0, 1.0,  0.0,  1.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Audio", "RespectMasterCap",   "SM5MEDIA_RESPECTCAP",  "Respect Master Slider Cap",
      "Follow runtime 0.78 (vanilla) or 1.00 (combat mix) master scale",
      SM5_PARAM_BOOL,  SM5_APPLY_LIVE, SM5_PF_NONE, &g_respect_cap,     0, 1.0,  0.0,  1.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Audio", "MovieGainTrimDb",    "SM5MEDIA_MOVIEDB",     "Movie Loudness Trim (dB)",
      "Uniform movie loudness calibration (-12..+12 dB; +4.5 matches battle voice)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_movie_trim_db,   0, 4.5, -12.0, 12.0, 0.5, NULL, NULL, 0, NULL, NULL, NULL },
    { "Audio", "CenterVocalBoostDb", "SM5MEDIA_CENTERDB",    "Movie Center Channel Trim (dB)",
      "Optional extra center-channel trim on 5.1 movies (-6..+12 dB)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_center_boost_db, 0, 0.0, -6.0, 12.0, 0.5, NULL, NULL, 0, NULL, NULL, NULL },
};

void aud_volume_register_params(void)
{
    sm5_param_register_list(k_audio_vol_params, SM5_ARRAY_LEN(k_audio_vol_params));
}

void aud_volume_set_combat_mix_overrides(double master_cap_override, float bgm_base_override)
{
    g_override_master_cap = (float)master_cap_override;
    g_override_bgm_base   = bgm_base_override;
}

void aud_vol_set_voice_playing_probe(int (*probe_fn)(void))
{
    g_voice_playing_probe = probe_fn;
}

static uint32_t read_tableset_slider(uint32_t offset)
{
    if (!g_va.audio.dat_tableset_ptr) return 15u;
    const uint8_t *ts = *(const uint8_t * const *)g_va.audio.dat_tableset_ptr;
    if (!sm5_is_valid_ptr(ts)) return 15u;
    uint32_t v = *(const uint32_t *)(ts + offset);
    return (v <= 15u) ? v : 15u;
}

uint32_t aud_vol_read_se_slider(void)
{
    return read_tableset_slider(SM5_OFF_TS_SE_VOL);
}

uint32_t aud_vol_read_bgm_slider(void)
{
    return read_tableset_slider(SM5_OFF_TS_BGM_VOL);
}

uint32_t aud_vol_read_voice_slider(void)
{
    return read_tableset_slider(SM5_OFF_TS_VOICE_VOL);
}

double aud_vol_read_master_cap(void)
{
    if (!g_respect_cap) return 1.0;
    float ovr = g_override_master_cap;
    if (ovr > 0.01f && ovr <= 2.0f)
        return (double)ovr;
    if (!g_va.audio.dat_audio_master_cap) return 0.78;
    double cap = *(const double *)g_va.audio.dat_audio_master_cap;
    if (cap <= 0.01 || cap > 2.0) return 0.78;
    return cap;
}

float aud_vol_read_bgm_base_gain(void)
{
    float ovr = g_override_bgm_base;
    if (ovr > 0.01f && ovr <= 2.0f)
        return ovr;
    if (!g_va.audio.dat_audio_bgm_base) return 0.563f;
    float g = *(const float *)g_va.audio.dat_audio_bgm_base;
    if (!(g > 0.01f && g <= 2.0f)) return 0.563f;
    return g;
}

float aud_vol_read_bgm_bus_multipliers(void)
{
    if (!g_va.audio.dat_battle_snd_mgr_ptr) return 1.0f;
    const uint8_t *bsm = *(const uint8_t * const *)g_va.audio.dat_battle_snd_mgr_ptr;
    if (!sm5_is_valid_ptr(bsm)) return 1.0f;
    float m_dlg = *(const float *)(bsm + SM5_OFF_BSM_BGM_DUCK_DLG);
    float m_sys = *(const float *)(bsm + SM5_OFF_BSM_BGM_DUCK_SYS);
    if (!(m_dlg >= 0.0f && m_dlg <= 1.5f)) m_dlg = 1.0f;
    if (!(m_sys >= 0.0f && m_sys <= 1.5f)) m_sys = 1.0f;
    return m_dlg * m_sys;
}

int aud_vol_is_voice_playing(void)
{
    if (g_voice_playing_probe)
        return g_voice_playing_probe();
    if (!g_va.audio.dat_voice_mgr_ptr) return 0;
    const uint8_t *vmgr = *(const uint8_t * const *)g_va.audio.dat_voice_mgr_ptr;
    if (!sm5_is_valid_ptr(vmgr)) return 0;
    uint32_t f0 = *(const uint32_t *)(vmgr + SM5_OFF_VMGR_SLOT0_FLAGS);
    uint32_t f1 = *(const uint32_t *)(vmgr + SM5_OFF_VMGR_SLOT0_FLAGS + SM5_OFF_VMGR_SLOT_STRIDE);
    return ((f0 | f1) & 4u) != 0u;
}

float aud_vol_compute_voice_master_gain(float trim_db)
{
    uint32_t slider = aud_vol_read_voice_slider();
    double   cap    = aud_vol_read_master_cap();
    if (slider == 0u) return 0.0f;
    double base_lin = ((double)slider / 15.0) * cap;
    if (trim_db != 0.0f)
        base_lin *= pow(10.0, (double)trim_db / 20.0);
    return (float)base_lin;
}

float aud_vol_compute_movie_linear_gain(void)
{
    uint32_t slider = g_link_voice_vol ? aud_vol_read_voice_slider() : 15u;
    double   cap    = aud_vol_read_master_cap();
    if (slider == 0u) return 0.0f;
    double base_lin = ((double)slider / 15.0) * cap;
    double trim_lin = pow(10.0, (double)g_movie_trim_db / 20.0);
    return (float)(base_lin * trim_lin);
}

int aud_vol_compute_dshow_millibel(void)
{
    uint32_t slider = g_link_voice_vol ? aud_vol_read_voice_slider() : 15u;
    double   cap    = aud_vol_read_master_cap();
    if (slider == 0u) return -10000;
    double base_lin = ((double)slider / 15.0) * cap;
    if (base_lin <= 1e-5) return -10000;
    int mb = (int)floor(2000.0 * log10(base_lin) + 0.5);
    if (mb > 0) mb = 0;
    if (mb < -10000) mb = -10000;
    return mb;
}

void aud_vol_get_51_downmix_weights(float *out_fl_fr, float *out_fc,
                                    float *out_lfe, float *out_sur)
{
    float fc_extra = (g_center_boost_db != 0.0f)
                         ? (float)pow(10.0, (double)g_center_boost_db / 20.0)
                         : 1.0f;
    if (out_fl_fr) *out_fl_fr = 1.0f;
    if (out_fc)    *out_fc    = 0.70710678f * fc_extra;
    if (out_lfe)   *out_lfe   = 0.0f;
    if (out_sur)   *out_sur   = 0.70710678f;
}

float aud_vol_get_center_boost_db(void)
{
    return g_center_boost_db;
}

int aud_vol_get_link_voice_volume(void)
{
    return g_link_voice_vol;
}
