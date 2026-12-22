/* ============================================================================
 * video_movie.c - Engine CSimpleMovie Pipeline Takeover (H.265/MP4 + Fallback)
 *
 * Verified Tier A hook targets (via g_va.video.*):
 *   fn_movie_alloc_impl    : RG_CSimpleMovie_AllocImpl_S253      (__stdcall, 7B)
 *   fn_movie_poll_events   : RG_CSimpleMovie_PollEvents_R253     (__usercall@eax, 6B)
 *   fn_movie_get_frame_idx : RG_CSimpleMovie_GetFrameIndex_R253  (__usercall@esi->eax, 6B)
 *   fn_movie_set_volume    : RG_CSimpleMovie_SetVolume_R253      (__thiscall@ecx, 7B)
 *   fn_movie_draw_texture  : RG_CSimpleMovie_DrawTexture_R253    (__userpurge@eax,edx, 6B)
 *   fn_movie_present       : RG_CSimpleMovie_Present_R253        (__stdcall, 6B)
 *   fn_movie_release_if    : GG_KsgMedia_ReleaseInterfaces_R216  (__usercall@esi, 6B)
 *
 * Hard invariant: NEVER write CSimpleMovie bytes +56..+95 (movie[14..23]).
 * XMM audit (IDA CFG + depth <= 10 LTCG): 0 live XMM conflicts across all 7
 * movie pipeline hooks -> zero runtime XMM save overhead needed.
 * ============================================================================ */
#ifndef COBJMACROS
#define COBJMACROS
#endif

#include "video_movie.h"
#include "video_dec.h"
#include "video_render.h"
#include "video_pacer.h"
#include "audio/audio_out.h"
#include "audio/audio_volume.h"
#include "sm5_hook.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"
#include "sm5_exe_detect.h"

#include <control.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_cfg_enable = 1;

static const sm5_param_t k_vid_movie_params[] = {
    { "Video", "Enable", "SM5MEDIA_MOVIE", "Enable H.265/MP4 Movie Player",
      "Software H.265/MP4 player + aspect-ratio fit + DirectShow fallback enhancements",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_enable, 0, 1.0, 0.0, 1.0, 1.0,
      NULL, NULL, 0, "Modules.Video", NULL, NULL },
};

void vid_movie_register_params(void)
{
    sm5_param_register_list(k_vid_movie_params, SM5_ARRAY_LEN(k_vid_movie_params));
    vid_dec_register_params();
    vid_render_register_params();
    vid_pacer_register_params();
}

int vid_movie_is_enabled(void)
{
    return g_cfg_enable;
}

static const IID k_IID_IBasicAudio =
    { 0x56A868B3u, 0x0AD4u, 0x11CEu, { 0xB0, 0x3A, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70 } };
static const IID k_IID_IBasicVideo =
    { 0x56A868B5u, 0x0AD4u, 0x11CEu, { 0xB0, 0x3A, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70 } };

static void *g_tramp_alloc   = NULL;
static void *g_tramp_poll    = NULL;
static void *g_tramp_ptime   = NULL;
static void *g_tramp_setvol  = NULL;
static void *g_tramp_draw    = NULL;
static void *g_tramp_present = NULL;
static void *g_tramp_release = NULL;

/* ---- Persistent Dummy COM Interface & Renderer Shell ---- */
static HRESULT WINAPI d_qi(void *self, const GUID *riid, void **ppv) { (void)self; (void)riid; if (ppv) *ppv = NULL; return E_NOINTERFACE; }
static ULONG   WINAPI d_addref(void *self)  { (void)self; return 1; }
static ULONG   WINAPI d_release(void *self) { (void)self; return 1; }
static HRESULT WINAPI d_gtc(void *self, UINT *p) { (void)self; if (p) *p = 1; return S_OK; }
static HRESULT WINAPI d_gti(void *self, UINT a, LCID b, void **c) { (void)self; (void)a; (void)b; if (c) *c = NULL; return E_NOINTERFACE; }
static HRESULT WINAPI d_gin(void *self, const GUID *a, OLECHAR **b, UINT c, LCID d, DISPID *e) { (void)self; (void)a; (void)b; (void)c; (void)d; if (e) *e = 0; return E_NOINTERFACE; }
static HRESULT WINAPI d_inv(void *self, DISPID a, const GUID *b, LCID c, WORD d, DISPPARAMS *e, VARIANT *f, EXCEPINFO *g, UINT *h) { (void)self; (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; return S_OK; }
static HRESULT WINAPI d_run(void *self)   { (void)self; return S_OK; }
static HRESULT WINAPI d_pause(void *self) { (void)self; return S_OK; }
static HRESULT WINAPI d_stop(void *self)  { (void)self; return S_OK; }
static HRESULT WINAPI d_getstate(void *self, LONG t, LONG *st) { (void)self; (void)t; if (st) *st = 0; return S_OK; }
static HRESULT WINAPI d_setsync(void *self, void *p)  { (void)self; (void)p; return S_OK; }
static HRESULT WINAPI d_getsync(void *self, void **p) { (void)self; if (p) *p = NULL; return S_OK; }

static void *k_dummy_vt[13] = {
    (void *)d_qi, (void *)d_addref, (void *)d_release,
    (void *)d_gtc, (void *)d_gti, (void *)d_gin, (void *)d_inv,
    (void *)d_run, (void *)d_pause, (void *)d_stop,
    (void *)d_getstate, (void *)d_setsync, (void *)d_getsync
};

static void   *g_dummy_iface[2] = { (void *)k_dummy_vt, (void *)1 };
static uint8_t g_dummy_renderer[384];

typedef struct vid_movie_state_s {
    uint32_t     *movie_obj;
    double        video_fps;
    double        video_dar;
    double        duration_sec;
    float         sub_fps;
    int           video_w;
    int           video_h;
    int           audio_started;
    int           saw_play;
    int           ended;
    int           dev_lost;
    int           need_reseek;
    double        cur_pts;
    int64_t       wall_start_qpc;
    int           wall_started;
    int64_t       last_devpoll_qpc;
    int64_t       last_catchup_qpc;
    volatile LONG frames_presented;

    uint32_t     *fallback_movie;
    int           fallback_last_mb;
} vid_movie_state_t;

static vid_movie_state_t g_mov;

/* ---- Non-Standard Calling Convention Trampoline Call Helpers ---- */
static int call_tramp_alloc(void *movie, const wchar_t *filename, uint32_t fps_bits)
{
    int (__stdcall *fn)(void *, const wchar_t *, uint32_t) =
        (int (__stdcall *)(void *, const wchar_t *, uint32_t))g_tramp_alloc;
    return fn ? fn(movie, filename, fps_bits) : (int)E_FAIL;
}

static void *call_tramp_present(void **pp_movie)
{
    void *(__stdcall *fn)(void **) = (void *(__stdcall *)(void **))g_tramp_present;
    return fn ? fn(pp_movie) : NULL;
}

__attribute__((naked)) static void *call_tramp_eax(void *fn, void *arg_eax)
{
    __asm__ __volatile__(
        "push ebx\n"
        "mov ebx, dword ptr [esp+8]\n"
        "mov eax, dword ptr [esp+12]\n"
        "call ebx\n"
        "pop ebx\n"
        "ret\n"
    );
}

__attribute__((naked)) static uint32_t call_tramp_esi(void *fn, void *arg_esi)
{
    __asm__ __volatile__(
        "push ebx\n"
        "push esi\n"
        "mov ebx, dword ptr [esp+12]\n"
        "mov esi, dword ptr [esp+16]\n"
        "call ebx\n"
        "pop esi\n"
        "pop ebx\n"
        "ret\n"
    );
}

__attribute__((naked)) static int call_tramp_thiscall1(void *fn, void *self_ecx, int arg1)
{
    __asm__ __volatile__(
        "push ebx\n"
        "mov ebx, dword ptr [esp+8]\n"
        "mov ecx, dword ptr [esp+12]\n"
        "push dword ptr [esp+16]\n"
        "call ebx\n"
        "pop ebx\n"
        "ret\n"
    );
}

__attribute__((naked)) static uint8_t call_tramp_draw(void *fn, void *p_movie,
                                                      int x, int y, int w, int h)
{
    __asm__ __volatile__(
        "push ebx\n"
        "mov ebx, dword ptr [esp+8]\n"
        "mov eax, dword ptr [esp+12]\n"
        "mov edx, dword ptr [esp+20]\n"
        "push dword ptr [esp+28]\n"
        "push dword ptr [esp+28]\n"
        "push dword ptr [esp+24]\n"
        "call ebx\n"
        "pop ebx\n"
        "ret\n"
    );
}

/* ---- Helpers ---- */
static IDirect3DDevice9 *get_game_d3d9(void)
{
    if (!g_va.d3d.dat_dx9dev_ptr) return NULL;
    const uint8_t *ksg_dev = *(const uint8_t * const *)g_va.d3d.dat_dx9dev_ptr;
    if (!sm5_is_valid_ptr(ksg_dev)) return NULL;
    return *(IDirect3DDevice9 * const *)(ksg_dev + SM5_OFF_DX9DEV_ID3DDEV);
}

static double wall_clock_sec(void)
{
    int64_t now = vid_clock_now_qpc();
    if (!g_mov.wall_started) {
        g_mov.wall_start_qpc = now;
        g_mov.wall_started   = 1;
        return 0.0;
    }
    double s = vid_clock_qpc_to_sec(now - g_mov.wall_start_qpc);
    return (s > 0.0) ? s : 0.0;
}

static double movie_master_clock_sec(void)
{
    if (vid_dec_has_audio() && aud_out_is_movie_active())
        return aud_out_get_movie_clock_sec();
    if (vid_dec_is_audio_ready())
        return wall_clock_sec();
    return 0.0;
}

static int file_exists_w(const wchar_t *path)
{
    if (!path || !path[0]) return 0;
    DWORD attr = GetFileAttributesW(path);
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

static void replace_ext_w(const wchar_t *src, const wchar_t *new_ext, wchar_t *dst, size_t cap)
{
    wcsncpy(dst, src, cap - 1u);
    dst[cap - 1u] = L'\0';
    wchar_t *dot   = wcsrchr(dst, L'.');
    wchar_t *slash = wcsrchr(dst, L'\\');
    wchar_t *fsl   = wcsrchr(dst, L'/');
    if (fsl && (!slash || fsl > slash)) slash = fsl;
    if (!dot || (slash && dot < slash)) dot = dst + wcslen(dst);
    size_t used = (size_t)(dot - dst);
    if (used + wcslen(new_ext) + 1u <= cap) wcscpy(dot, new_ext);
}

static const wchar_t *const k_vid_ff_exts[] = { L".mp4", L".m4v", L".mov" };

static int extract_stem_w(const wchar_t *path, wchar_t *out_stem, size_t cap)
{
    if (!path || !path[0] || !out_stem || cap < 2u) return 0;
    const wchar_t *base = path;
    const wchar_t *bs = wcsrchr(path, L'\\');
    const wchar_t *fs = wcsrchr(path, L'/');
    if (bs && bs + 1 > base) base = bs + 1;
    if (fs && fs + 1 > base) base = fs + 1;
    const wchar_t *dot = wcsrchr(base, L'.');
    size_t len = dot ? (size_t)(dot - base) : wcslen(base);
    if (len == 0u) return 0;
    if (len >= cap) len = cap - 1u;
    memcpy(out_stem, base, len * sizeof(wchar_t));
    out_stem[len] = L'\0';
    return 1;
}

/* Probe high-priority <mod_dir>\movies_<lang>\<stem>.{mp4,m4v,mov} without touching stock .\movie\ */
static int probe_lang_movie_override_w(const wchar_t *stem_w, wchar_t *out_w, size_t out_cap)
{
    const sm5_exe_info_t *ei = sm5_exe_get_info();
    const char *lang = (ei && ei->profile && ei->profile->lang_tag) ? ei->profile->lang_tag : NULL;
    if (!lang || !lang[0] || !g_sm5_mod_dir[0] || !stem_w || !stem_w[0] || !out_w || out_cap == 0u)
        return 0;

    char dir_a[MAX_PATH];
    wchar_t dir_w[MAX_PATH];
    _snprintf(dir_a, sizeof(dir_a), "%s\\movies_%s", g_sm5_mod_dir, lang);
    dir_a[sizeof(dir_a) - 1u] = '\0';
    if (MultiByteToWideChar(CP_ACP, 0, dir_a, -1, dir_w, MAX_PATH) <= 0)
        return 0;

    for (size_t i = 0u; i < SM5_ARRAY_LEN(k_vid_ff_exts); i++) {
        int n = _snwprintf(out_w, out_cap, L"%ls\\%ls%ls", dir_w, stem_w, k_vid_ff_exts[i]);
        out_w[out_cap - 1u] = L'\0';
        if (n > 0 && (size_t)n < out_cap && file_exists_w(out_w))
            return 1;
    }
    return 0;
}

int vid_movie_has_override_file(uint32_t movie_id)
{
    if (!g_tramp_alloc || !sm5_codecs_get())
        return 0;
    wchar_t stem_w[32];
    wchar_t cand_w[MAX_PATH];
    _snwprintf(stem_w, SM5_ARRAY_LEN(stem_w), L"movie%03u", (unsigned)movie_id);
    stem_w[SM5_ARRAY_LEN(stem_w) - 1u] = L'\0';

    /* 1) High-priority <mod_dir>\movies_<lang>\movieNNN.{mp4,m4v,mov} */
    if (probe_lang_movie_override_w(stem_w, cand_w, MAX_PATH))
        return 1;

    /* 2) <game_dir>\movie\movieNNN.{mp4,m4v,mov} */
    if (g_sm5_game_dir[0]) {
        wchar_t gdir_w[MAX_PATH];
        if (MultiByteToWideChar(CP_ACP, 0, g_sm5_game_dir, -1, gdir_w, MAX_PATH) > 0) {
            for (size_t i = 0u; i < SM5_ARRAY_LEN(k_vid_ff_exts); i++) {
                int n = _snwprintf(cand_w, MAX_PATH, L"%ls\\movie\\%ls%ls", gdir_w, stem_w, k_vid_ff_exts[i]);
                cand_w[MAX_PATH - 1u] = L'\0';
                if (n > 0 && (size_t)n < MAX_PATH && file_exists_w(cand_w))
                    return 1;
            }
        }
    }

    /* 3) CWD relative .\movie\movieNNN.{mp4,m4v,mov} */
    for (size_t i = 0u; i < SM5_ARRAY_LEN(k_vid_ff_exts); i++) {
        int n = _snwprintf(cand_w, MAX_PATH, L".\\movie\\%ls%ls", stem_w, k_vid_ff_exts[i]);
        cand_w[MAX_PATH - 1u] = L'\0';
        if (n > 0 && (size_t)n < MAX_PATH && file_exists_w(cand_w))
            return 1;
    }
    return 0;
}

static void apply_fallback_dshow_volume(uint32_t *movie, int force)
{
    if (!movie || !movie[1]) return;
    int mb = aud_vol_compute_dshow_millibel();
    if (!force && mb == g_mov.fallback_last_mb) return;

    IUnknown *graph = (IUnknown *)(uintptr_t)movie[1];
    IBasicAudio *ba = NULL;
    if (SUCCEEDED(IUnknown_QueryInterface(graph, &k_IID_IBasicAudio, (void **)&ba)) && ba) {
        IBasicAudio_put_Volume(ba, (LONG)mb);
        IBasicAudio_Release(ba);
        g_mov.fallback_last_mb = mb;
    }
}

static double query_fallback_dshow_fps(uint32_t *movie, double dflt_fps)
{
    if (!movie || !movie[1]) return dflt_fps;
    IUnknown *graph = (IUnknown *)(uintptr_t)movie[1];
    IBasicVideo *bv = NULL;
    double fps = dflt_fps;
    if (SUCCEEDED(IUnknown_QueryInterface(graph, &k_IID_IBasicVideo, (void **)&bv)) && bv) {
        REFTIME avg_sec = 0.0;
        if (SUCCEEDED(IBasicVideo_get_AvgTimePerFrame(bv, &avg_sec)) &&
            avg_sec > 0.004 && avg_sec < 0.200)
            fps = 1.0 / avg_sec;
        IBasicVideo_Release(bv);
    }
    return fps;
}

static int poll_device_status(void)
{
    int64_t now = vid_clock_now_qpc();
    if (g_mov.last_devpoll_qpc && vid_clock_qpc_to_sec(now - g_mov.last_devpoll_qpc) < 0.010)
        return !g_mov.dev_lost;
    g_mov.last_devpoll_qpc = now;

    IDirect3DDevice9 *dev = get_game_d3d9();
    if (!dev) return !g_mov.dev_lost;

    HRESULT hr = IDirect3DDevice9_TestCooperativeLevel(dev);
    if (hr == D3DERR_DEVICELOST || hr == D3DERR_DEVICENOTRESET) {
        if (!g_mov.dev_lost) {
            g_mov.dev_lost    = 1;
            g_mov.need_reseek = 1;
            vid_render_on_device_lost();
            SM5_LOGI("video", "D3D9 device lost (hr=0x%08X), released dynamic textures", (unsigned)hr);
        }
        return 0;
    }
    if (FAILED(hr)) return !g_mov.dev_lost;

    if (g_mov.need_reseek) {
        g_mov.dev_lost    = 0;
        g_mov.need_reseek = 0;
        double t  = movie_master_clock_sec();
        double at = (t > 0.25) ? (t - 0.10) : 0.0;
        g_mov.last_catchup_qpc = now;
        vid_dec_request_seek(at);
        aud_out_set_movie_paused(0);
        SM5_LOGI("video", "D3D9 device restored, seeking to %.3fs", at);
    }
    return 1;
}

static void stop_active_ffmpeg_session(void)
{
    vid_pacer_end_movie();
    vid_dec_close();
    vid_render_on_device_lost();
    g_mov.movie_obj     = NULL;
    g_mov.audio_started = 0;
    g_mov.saw_play      = 0;
    g_mov.ended         = 0;
    g_mov.dev_lost      = 0;
    g_mov.need_reseek   = 0;
    g_mov.wall_started  = 0;
    g_mov.cur_pts       = 0.0;
}

/* ---- Hook 0: RG_CSimpleMovie_AllocImpl_S253 (__stdcall) ---- */
static int __stdcall vid_c_alloc_impl(void *movie_ptr, const wchar_t *psz_file, uint32_t fps_bits)
{
    uint32_t *m = (uint32_t *)movie_ptr;
    float fps_arg = 59.94f;
    memcpy(&fps_arg, &fps_bits, sizeof(fps_arg));
    if (!m || !psz_file) return (int)E_FAIL;

    if (g_mov.movie_obj) stop_active_ffmpeg_session();
    if (g_mov.fallback_movie) {
        vid_pacer_end_movie();
        g_mov.fallback_movie = NULL;
    }

    wchar_t mp4_w[MAX_PATH];
    wchar_t stem_w[MAX_PATH];
    mp4_w[0] = L'\0';
    int tried_mp4_exists = 0;

    /* 1) High-priority <mod_dir>\movies_<lang>\<stem>.{mp4,m4v,mov} */
    if (extract_stem_w(psz_file, stem_w, SM5_ARRAY_LEN(stem_w)) &&
        probe_lang_movie_override_w(stem_w, mp4_w, MAX_PATH)) {
        tried_mp4_exists = 1;
    }

    /* 2) Same-directory <psz_file>.{mp4,m4v,mov} */
    if (!tried_mp4_exists) {
        for (size_t i = 0; i < SM5_ARRAY_LEN(k_vid_ff_exts); i++) {
            replace_ext_w(psz_file, k_vid_ff_exts[i], mp4_w, MAX_PATH);
            if (file_exists_w(mp4_w)) { tried_mp4_exists = 1; break; }
        }
    }

    if (tried_mp4_exists && sm5_codecs_get()) {
        char utf8_path[MAX_PATH * 3];
        int n = WideCharToMultiByte(CP_UTF8, 0, mp4_w, -1, utf8_path, (int)sizeof(utf8_path), NULL, NULL);
        if (n > 0) {
            double vfps = 60000.0 / 1001.0;
            double vdar = (double)vid_dec_get_fallback_aspect();
            double vdur = 0.0;
            int vw = 1280, vh = 720;

            InterlockedExchange(&g_mov.frames_presented, 0);
            aud_out_reset_limiter_peaks();

            if (vid_dec_open(utf8_path, &vfps, &vdar, &vw, &vh, &vdur)) {
                g_mov.movie_obj        = m;
                g_mov.video_fps        = vfps;
                g_mov.video_dar        = vdar;
                g_mov.duration_sec     = vdur;
                g_mov.video_w          = vw;
                g_mov.video_h          = vh;
                g_mov.sub_fps          = (fps_arg > 1.0f) ? fps_arg : 59.94f;
                g_mov.audio_started    = 0;
                g_mov.saw_play         = 0;
                g_mov.ended            = 0;
                g_mov.dev_lost         = 0;
                g_mov.need_reseek      = 0;
                g_mov.cur_pts          = 0.0;
                g_mov.wall_started     = 0;
                g_mov.last_devpoll_qpc = 0;
                g_mov.last_catchup_qpc = 0;

                *(int *)(g_dummy_renderer + SM5_OFF_MOVREN_WIDTH)  = vw;
                *(int *)(g_dummy_renderer + SM5_OFF_MOVREN_HEIGHT) = vh;
                *(int *)(g_dummy_renderer + SM5_OFF_MOVREN_STATE)  = 0;

                /* Fill CSimpleMovie +0..+55 ONLY; NEVER touch +56..+95! */
                memset(m, 0, 14u * sizeof(uint32_t));
                m[0]  = 1u;
                m[2]  = (uint32_t)(uintptr_t)g_dummy_iface;
                m[6]  = (uint32_t)(uintptr_t)g_dummy_renderer;
                memcpy(&m[7], &g_mov.sub_fps, sizeof(float));
                m[10] = (uint32_t)vw;
                m[11] = (uint32_t)vh;
                float dar_f = (float)vdar;
                memcpy(&m[12], &dar_f, sizeof(float));

                vid_pacer_begin_movie(vfps, 1);
                return S_OK;
            }
            SM5_LOGW("video", "FFmpeg failed to open %s, trying same-name fallback", utf8_path);
        }
    }

    /* Same-name DirectShow fallback */
    static const wchar_t *const k_fb_exts[] = { L".wmv", L".avi", L".mpg", L".mpeg", L".mkv" };
    wchar_t fb_w[MAX_PATH];
    const wchar_t *chosen_w = psz_file;
    if (!(file_exists_w(psz_file) && (!tried_mp4_exists || _wcsicmp(psz_file, mp4_w) != 0))) {
        for (size_t i = 0; i < SM5_ARRAY_LEN(k_fb_exts); i++) {
            replace_ext_w(psz_file, k_fb_exts[i], fb_w, MAX_PATH);
            if (file_exists_w(fb_w)) { chosen_w = fb_w; break; }
        }
    }

    char fb_utf8[MAX_PATH * 3];
    WideCharToMultiByte(CP_UTF8, 0, chosen_w, -1, fb_utf8, (int)sizeof(fb_utf8), NULL, NULL);
    SM5_LOGI("video", "Falling back to DirectShow: %s", fb_utf8);

    int hr = call_tramp_alloc(movie_ptr, chosen_w, fps_bits);
    if (hr >= 0) {
        g_mov.fallback_movie   = m;
        g_mov.fallback_last_mb = 1;
        double fb_fps = query_fallback_dshow_fps(m, (fps_arg > 1.0f) ? (double)fps_arg : 59.94);
        apply_fallback_dshow_volume(m, 1);
        vid_pacer_begin_movie(fb_fps, 0);
        SM5_LOGI("video", "DirectShow fallback active (fps=%.4f, vol=%d mB)", fb_fps, g_mov.fallback_last_mb);
    }
    return hr;
}

/* ---- Hook 1: RG_CSimpleMovie_PollEvents_R253 ---- */
void *__cdecl __attribute__((used, noinline)) vid_c_poll_events(void *movie_ptr)
    __asm__("_vid_c_poll_events");
void *__cdecl __attribute__((used, noinline)) vid_c_poll_events(void *movie_ptr)
{
    uint32_t *m = (uint32_t *)movie_ptr;
    if (!m) return movie_ptr;

    if (!g_mov.movie_obj || g_mov.movie_obj != m) {
        void *ret = g_tramp_poll ? call_tramp_eax(g_tramp_poll, movie_ptr) : movie_ptr;
        if (g_mov.fallback_movie == m) {
            if (m[0] == 0u || m[0] == 4u) vid_pacer_end_movie();
            else apply_fallback_dshow_volume(m, 0);
        }
        return ret;
    }

    if (g_mov.ended) { m[0] = 0u; return movie_ptr; }

    uint32_t ext_status = m[0];
    if (g_mov.saw_play && (ext_status == 0u || ext_status == 4u)) {
        g_mov.ended = 1;
        aud_out_stop_movie_stream();
        vid_pacer_end_movie();
        m[0] = ext_status;
        SM5_LOGI("video", "External skip/stop (status=%u)", ext_status);
        return movie_ptr;
    }

    if (!poll_device_status()) {
        double now = movie_master_clock_sec();
        if (vid_dec_has_audio() && g_mov.duration_sec > 0.0 &&
            (aud_out_is_movie_finished() || now >= g_mov.duration_sec - 0.12)) {
            g_mov.ended = 1; m[0] = 0u;
            aud_out_stop_movie_stream();
            vid_pacer_end_movie();
            return movie_ptr;
        }
        m[0] = 1u;
        g_mov.saw_play = 1;
        return movie_ptr;
    }

    if (!vid_dec_is_audio_ready() ||
        (!g_mov.audio_started && vid_dec_queue_count() == 0 && !vid_dec_is_eof())) {
        m[0] = 1u;
        g_mov.saw_play = 1;
        return movie_ptr;
    }

    if (!g_mov.audio_started) {
        g_mov.audio_started = 1;
        if (vid_dec_has_audio()) aud_out_start_movie_playback();
    }

    double now = movie_master_clock_sec();

    if (!vid_render_has_frame() && !vid_dec_is_seek_busy()) {
        IDirect3DDevice9 *dev = get_game_d3d9();
        sm5_vframe_t frm;
        if (dev && vid_dec_pop_ready(now, &frm, NULL)) {
            if (vid_render_upload_frame(dev, &frm)) {
                g_mov.cur_pts = frm.pts_sec;
                InterlockedIncrement(&g_mov.frames_presented);
                vid_pacer_sync_audio_clock(now, g_mov.cur_pts);
            }
            vid_dec_release_frame(&frm);
        }
    }

    int v_eof = vid_dec_is_eof() && (vid_dec_queue_count() == 0);
    int a_done = vid_dec_has_audio()
                     ? (aud_out_is_movie_finished() || (g_mov.duration_sec > 0.0 && now >= g_mov.duration_sec - 0.10))
                     : (g_mov.duration_sec > 0.0 ? (now >= g_mov.duration_sec - 0.05) : 1);

    if (v_eof && a_done) {
        g_mov.ended = 1; m[0] = 0u;
        aud_out_stop_movie_stream();
        vid_pacer_end_movie();
        SM5_LOGI("video", "Natural EOF at %.3fs (decoded=%ld presented=%ld dropped=%ld lim=%ld)",
                 now, (long)vid_dec_get_decoded_count(), (long)g_mov.frames_presented,
                 (long)vid_dec_get_dropped_count(), (long)aud_out_get_limiter_peaks());
    } else {
        m[0] = (vid_render_has_frame() && !vid_dec_is_seek_busy()) ? 2u : 1u;
        g_mov.saw_play = 1;
    }
    return movie_ptr;
}

/* ---- Hook 2: RG_CSimpleMovie_GetFrameIndex_R253 ---- */
uint32_t __cdecl __attribute__((used, noinline)) vid_c_get_ptime(void *movie_ptr)
    __asm__("_vid_c_get_ptime");
uint32_t __cdecl __attribute__((used, noinline)) vid_c_get_ptime(void *movie_ptr)
{
    uint32_t *m = (uint32_t *)movie_ptr;
    if (!m || !g_mov.movie_obj || g_mov.movie_obj != m)
        return g_tramp_ptime ? call_tramp_esi(g_tramp_ptime, movie_ptr) : 0u;
    double ticks = floor(movie_master_clock_sec() * (double)g_mov.sub_fps + 0.5);
    return (ticks > 0.0) ? (uint32_t)ticks : 0u;
}

/* ---- Hook 3: RG_CSimpleMovie_SetVolume_R253 ---- */
int __cdecl __attribute__((used, noinline)) vid_c_set_volume(void *movie_ptr, int level)
    __asm__("_vid_c_set_volume");
int __cdecl __attribute__((used, noinline)) vid_c_set_volume(void *movie_ptr, int level)
{
    uint32_t *m = (uint32_t *)movie_ptr;
    if (m && g_mov.movie_obj == m) { (void)level; return S_OK; }
    if (m && g_mov.fallback_movie == m && aud_vol_get_link_voice_volume()) {
        apply_fallback_dshow_volume(m, 1);
        return S_OK;
    }
    return g_tramp_setvol ? call_tramp_thiscall1(g_tramp_setvol, movie_ptr, level) : S_OK;
}

/* ---- Hook 4: RG_CSimpleMovie_DrawTexture_R253 ---- */
int __cdecl __attribute__((used, noinline)) vid_c_draw_texture(void *movie_ptr, int x, int y, int w, int h)
    __asm__("_vid_c_draw_texture");
int __cdecl __attribute__((used, noinline)) vid_c_draw_texture(void *movie_ptr, int x, int y, int w, int h)
{
    uint32_t *m = (uint32_t *)movie_ptr;
    IDirect3DDevice9 *dev = get_game_d3d9();

    int vp_w = w, vp_h = h;
    if (dev) {
        D3DVIEWPORT9 vp;
        if (SUCCEEDED(IDirect3DDevice9_GetViewport(dev, &vp)) && vp.Width > 0 && vp.Height > 0) {
            vp_w = (int)vp.Width;
            vp_h = (int)vp.Height;
        }
    }

    if (m && g_mov.movie_obj == m) {
        if (!dev || !vid_render_has_frame() || vid_dec_is_seek_busy()) return 0;
        return vid_render_draw_quad(dev, vp_w, vp_h, g_mov.video_dar);
    }

    int dst_x = x, dst_y = y, dst_w = w, dst_h = h;
    if (m && sm5_is_valid_ptr((const void *)(uintptr_t)m[6])) {
        const uint8_t *ren = (const uint8_t *)(uintptr_t)m[6];
        int nw = *(const int *)(ren + SM5_OFF_MOVREN_WIDTH);
        int nh = *(const int *)(ren + SM5_OFF_MOVREN_HEIGHT);
        double dar = (nw > 0 && nh > 0) ? ((double)nw / (double)nh) : (double)vid_dec_get_fallback_aspect();
        if (nw == 640 && nh == 336) dar = 16.0 / 9.0;

        vid_rect_t fit;
        vid_render_compute_fit_rect(vp_w, vp_h, dar, vid_render_get_aspect_mode(), &fit);
        dst_x = fit.x; dst_y = fit.y; dst_w = fit.w; dst_h = fit.h;
    }

    return g_tramp_draw ? (int)call_tramp_draw(g_tramp_draw, movie_ptr, dst_x, dst_y, dst_w, dst_h) : 0;
}

/* ---- Hook 5: RG_CSimpleMovie_Present_R253 (__stdcall) ---- */
static void *__stdcall vid_c_present(void **pp_movie)
{
    uint32_t *m = (pp_movie && *pp_movie) ? (uint32_t *)(*pp_movie) : NULL;

    if (m && g_mov.movie_obj == m && !g_mov.ended) {
        if (!poll_device_status()) {
            if (m[0] == 2u) m[0] = 1u;
        } else if (vid_dec_is_audio_ready() &&
                   (g_mov.audio_started || vid_dec_queue_count() > 0 || vid_dec_is_eof()) &&
                   (m[0] == 1u || m[0] == 2u)) {
            if (!g_mov.audio_started) {
                g_mov.audio_started = 1;
                if (vid_dec_has_audio()) aud_out_start_movie_playback();
            }

            double now   = movie_master_clock_sec();
            int64_t qnow = vid_clock_now_qpc();

            if (vid_dec_is_seek_busy()) {
                if (vid_clock_qpc_to_sec(qnow - g_mov.last_catchup_qpc) > 2.5)
                    vid_dec_clear_seek_busy();
                else
                    vid_dec_update_seek_target((now > 0.25) ? (now - 0.08) : 0.0);
                m[0] = 1u;
            } else if (vid_render_has_frame() && g_mov.cur_pts > 0.0 &&
                       (now - g_mov.cur_pts) > 0.50 &&
                       vid_clock_qpc_to_sec(qnow - g_mov.last_catchup_qpc) > 2.0) {
                double at = (now > 0.25) ? (now - 0.08) : 0.0;
                g_mov.last_catchup_qpc = qnow;
                SM5_LOGI("video", "Catch-up seek %.3fs -> %.3fs", g_mov.cur_pts, at);
                vid_dec_request_seek(at);
                m[0] = 1u;
            } else {
                IDirect3DDevice9 *dev = get_game_d3d9();
                sm5_vframe_t frm;
                if (dev && vid_dec_pop_ready(now, &frm, NULL)) {
                    if (vid_render_upload_frame(dev, &frm)) {
                        g_mov.cur_pts = frm.pts_sec;
                        InterlockedIncrement(&g_mov.frames_presented);
                        vid_pacer_sync_audio_clock(now, g_mov.cur_pts);
                    }
                    vid_dec_release_frame(&frm);
                } else if (vid_render_has_frame()) {
                    vid_pacer_sync_audio_clock(now, g_mov.cur_pts);
                }
                m[0] = vid_render_has_frame() ? 2u : 1u;
            }
        }
    }
    return call_tramp_present(pp_movie);
}

/* ---- Hook 6: GG_KsgMedia_ReleaseInterfaces_R216 ---- */
uint32_t __cdecl __attribute__((used, noinline)) vid_c_release(void *movie_ptr)
    __asm__("_vid_c_release");
uint32_t __cdecl __attribute__((used, noinline)) vid_c_release(void *movie_ptr)
{
    uint32_t *m = (uint32_t *)movie_ptr;
    if (!m) return 0u;

    if (g_mov.movie_obj == m) {
        SM5_LOGI("video", "Release FFmpeg movie session (%p)", movie_ptr);
        stop_active_ffmpeg_session();
        m[0] = 4u;
        m[2] = 0u;
        return 0u;
    }
    if (g_mov.fallback_movie == m) {
        SM5_LOGI("video", "Release DirectShow fallback session (%p)", movie_ptr);
        vid_pacer_end_movie();
        g_mov.fallback_movie = NULL;
    }
    return g_tramp_release ? call_tramp_esi(g_tramp_release, movie_ptr) : 0u;
}

/* ---- Naked Entry Stubs (IDA CFG + depth<=10 LTCG: 0 live XMM conflicts) ---- */
__attribute__((naked)) static void vid_stub_poll(void)
{
    __asm__ __volatile__(
        "pushfd\n"
        "pushad\n"
        "push eax\n"
        "call _vid_c_poll_events\n"
        "add esp, 4\n"
        "popad\n"
        "popfd\n"
        "ret\n"
    );
}

__attribute__((naked)) static void vid_stub_ptime(void)
{
    __asm__ __volatile__(
        "push esi\n"
        "push esi\n"
        "call _vid_c_get_ptime\n"
        "add esp, 4\n"
        "pop esi\n"
        "ret\n"
    );
}

__attribute__((naked)) static void vid_stub_setvol(void)
{
    __asm__ __volatile__(
        "push dword ptr [esp+4]\n"
        "push ecx\n"
        "call _vid_c_set_volume\n"
        "add esp, 8\n"
        "ret 4\n"
    );
}

__attribute__((naked)) static void vid_stub_draw(void)
{
    __asm__ __volatile__(
        "push dword ptr [esp+12]\n"
        "push dword ptr [esp+12]\n"
        "push edx\n"
        "push dword ptr [esp+16]\n"
        "push eax\n"
        "call _vid_c_draw_texture\n"
        "add esp, 20\n"
        "ret 12\n"
    );
}

__attribute__((naked)) static void vid_stub_release(void)
{
    __asm__ __volatile__(
        "push esi\n"
        "push esi\n"
        "call _vid_c_release\n"
        "add esp, 4\n"
        "pop esi\n"
        "ret\n"
    );
}

/* ---- Lifecycle ---- */
int vid_movie_install(void)
{
    memset(&g_mov, 0, sizeof(g_mov));
    memset(g_dummy_renderer, 0, sizeof(g_dummy_renderer));

    if (!g_cfg_enable) {
        SM5_LOGI("video", "Disabled by config (Video.Enable=0)");
        return 1;
    }
    if (!g_va.video.fn_movie_alloc_impl || !g_va.video.fn_movie_poll_events ||
        !g_va.video.fn_movie_get_frame_idx || !g_va.video.fn_movie_set_volume ||
        !g_va.video.fn_movie_draw_texture || !g_va.video.fn_movie_present ||
        !g_va.video.fn_movie_release_if) {
        SM5_LOGW("video", "Movie VAs not populated for this EXE profile -> skipped");
        return 0;
    }

    vid_clock_init();
    vid_render_init();
    vid_pacer_install();

    static const uint8_t e_seh7[7]   = { 0x6A, 0xFF, 0x68, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t m_seh7[7]   = { 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t e_poll[6]   = { 0x83, 0xEC, 0x0C, 0x56, 0x8B, 0xF0 };
    static const uint8_t e_ptime[6]  = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xC0 };
    static const uint8_t e_draw[6]   = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8 };
    static const uint8_t e_pres[6]   = { 0x51, 0x53, 0x8B, 0x5C, 0x24, 0x0C };
    static const uint8_t e_rel[6]    = { 0x8B, 0x46, 0x08, 0x57, 0x33, 0xFF };

    int ok = 1;
    ok &= sm5_hook_install_detour(g_va.video.fn_movie_alloc_impl, e_seh7, m_seh7, sizeof(e_seh7),
                                  (void *)vid_c_alloc_impl, &g_tramp_alloc, "video.alloc_impl");
    ok &= sm5_hook_install_detour(g_va.video.fn_movie_poll_events, e_poll, NULL, sizeof(e_poll),
                                  (void *)vid_stub_poll, &g_tramp_poll, "video.poll_events");
    ok &= sm5_hook_install_detour(g_va.video.fn_movie_get_frame_idx, e_ptime, NULL, sizeof(e_ptime),
                                  (void *)vid_stub_ptime, &g_tramp_ptime, "video.get_frame_idx");
    ok &= sm5_hook_install_detour(g_va.video.fn_movie_set_volume, e_seh7, m_seh7, sizeof(e_seh7),
                                  (void *)vid_stub_setvol, &g_tramp_setvol, "video.set_volume");
    ok &= sm5_hook_install_detour(g_va.video.fn_movie_draw_texture, e_draw, NULL, sizeof(e_draw),
                                  (void *)vid_stub_draw, &g_tramp_draw, "video.draw_texture");
    ok &= sm5_hook_install_detour(g_va.video.fn_movie_present, e_pres, NULL, sizeof(e_pres),
                                  (void *)vid_c_present, &g_tramp_present, "video.present");
    ok &= sm5_hook_install_detour(g_va.video.fn_movie_release_if, e_rel, NULL, sizeof(e_rel),
                                  (void *)vid_stub_release, &g_tramp_release, "video.release_if");

    SM5_LOGI("video", "Movie pipeline installed (ok=%d)", ok);
    return ok;
}

void vid_movie_shutdown(int process_terminating)
{
    if (process_terminating) {
        g_mov.ended          = 1;
        g_mov.movie_obj      = NULL;
        g_mov.fallback_movie = NULL;
        vid_pacer_end_movie();
        return;
    }
    stop_active_ffmpeg_session();
    g_mov.fallback_movie = NULL;
    vid_render_shutdown();
    vid_clock_shutdown();
}
