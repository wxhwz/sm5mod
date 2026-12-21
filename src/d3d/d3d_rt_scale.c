/* ============================================================================
 * d3d_rt_scale.c - Water Reflection RT & Weather Effect RT Resolution Scaling
 *
 * Hook sites (all via g_va.d3d.* and core/sm5_hook):
 *   1) va_rt_water_call (TW: 0x4984A3 -> 0x626F00 CreateWrappedTextureWithSurfaces_R191)
 *      inside RG_Scene_CreateWaterReflectionRT_R203 (0x498440).
 *   2) va_rt_weather_tex_call (TW: 0x58905E -> 0x626F00) and
 *      va_rt_weather_ds_call  (TW: 0x589091 -> 0x626550 CreateRawSurface_R90)
 *      inside RG_Effect_CEffectRenderTarget_Init320x180_R203 (0x589000).
 *
 * XMM liveness audit (IDA read-only): 0 live XMM at all 3 sites (and callers).
 * ============================================================================ */
#include "d3d_rt_scale.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"

/* ---- Parameters ---- */
static struct {
    int water_refl_size;   /* 0 or 256 = vanilla 256x256, else 256..2048 */
    int weather_rt_scale;  /* -1 = auto half display, 0/1 = vanilla 320x180, 2..6 = mult */
} g_rt_cfg = { 1024, 3 };

static const char *const k_water_refl_names[]  = { "Vanilla (256)", "256", "512", "1024", "2048" };
static const int         k_water_refl_vals[]   = { 0, 256, 512, 1024, 2048 };
static const char *const k_weather_rt_names[]  = { "Auto", "1x (Vanilla)", "2x", "3x", "4x", "5x", "6x" };
static const int         k_weather_rt_vals[]   = { -1, 1, 2, 3, 4, 5, 6 };

static const sm5_param_t k_rt_params[] = {
    { "D3D", "WaterReflSize", "SM5GFX_WATER_REFL_SIZE", "Water Reflection RT Size",
      "Square resolution for water reflection RT (0/256=vanilla, 512/1024/2048; auto-clamped to DS)",
      SM5_PARAM_ENUM, SM5_APPLY_RESTART, SM5_PF_NONE, &g_rt_cfg.water_refl_size,
      0, 1024, 0, 2048, 256, NULL, k_water_refl_names, 5, NULL, NULL, NULL, k_water_refl_vals },
    { "D3D", "WeatherRTScale", "SM5GFX_WEATHER_RT_SCALE", "Weather Effect RT Scale",
      "Scale of 320x180 weather/effect RT (-1=auto half display <=1080p, 0/1=vanilla, 2..6=multiplier)",
      SM5_PARAM_ENUM, SM5_APPLY_RESTART, SM5_PF_NONE, &g_rt_cfg.weather_rt_scale,
      0, 3, -1, 6, 1, NULL, k_weather_rt_names, 7, NULL, NULL, NULL, k_weather_rt_vals },
};

void d3d_rt_scale_register_params(void)
{
    sm5_param_register_list(k_rt_params, SM5_ARRAY_LEN(k_rt_params));
}

/* ---- Runtime State ---- */
static int                    g_rt_active        = 0;
static d3d_rt_render_dim_cb_t g_render_dim_cb    = NULL;
static uint32_t               g_stat_water_cnt   = 0u;
static uint32_t               g_stat_weather_cnt = 0u;
static int                    g_last_water_sz    = 0;
static int                    g_last_weather_w   = 0;
static int                    g_last_weather_h   = 0;

/* Shared between color-RT call (0x58905E) and immediate depth-surface call (0x589091) */
static int          g_rt_weather_cur_w   __attribute__((used)) = 320;
static int          g_rt_weather_cur_h   __attribute__((used)) = 180;
static volatile int g_weather_ds_hooked  = 0;
static uintptr_t    g_rt_fn_create_tex   = 0u;
static uintptr_t    g_rt_fn_create_surf  __attribute__((used)) = 0u;

void d3d_rt_scale_set_render_dim_cb(d3d_rt_render_dim_cb_t cb)
{
    g_render_dim_cb = cb;
}

static void rt_read_display_dims(const void *ksg_dev, int *out_w, int *out_h)
{
    int w = 0, h = 0;
    if (sm5_is_valid_ptr(ksg_dev)) {
        uint32_t pw = *(const uint32_t *)((const uint8_t *)ksg_dev + SM5_OFF_DX9DEV_PRES_W);
        uint32_t ph = *(const uint32_t *)((const uint8_t *)ksg_dev + SM5_OFF_DX9DEV_PRES_H);
        if (pw >= 320u && pw <= 16384u && ph >= 200u && ph <= 16384u) {
            w = (int)pw;
            h = (int)ph;
        }
    }
    *out_w = w;
    *out_h = h;
}

static int rt_compute_water_size(const void *ksg_dev)
{
    int req = g_rt_cfg.water_refl_size;
    int disp_w = 0, disp_h = 0;
    int max_dim = 2048;
    int sz;

    if (req <= 0)
        return 256;
    if (req < 256)  req = 256;
    if (req > 2048) req = 2048;

    rt_read_display_dims(ksg_dev, &disp_w, &disp_h);
    if (disp_w > 0 && disp_h > 0) {
        int ds_w = disp_w;
        int ds_h = disp_h;
        d3d_rt_render_dim_cb_t cb = g_render_dim_cb;
        if (cb) {
            int rw = 0, rh = 0;
            if (cb(disp_w, disp_h, &rw, &rh) && rw > 0 && rh > 0) {
                if (rw < ds_w) ds_w = rw;
                if (rh < ds_h) ds_h = rh;
            }
        }
        max_dim = (ds_w < ds_h) ? ds_w : ds_h;
    }

    sz = req;
    if (sz > max_dim) {
        /* Clamp down to largest power-of-2 <= max_dim (min 256) so D3D9 DS >= RT holds */
        int p2 = 256;
        while ((p2 << 1) <= max_dim && (p2 << 1) <= req)
            p2 <<= 1;
        sz = p2;
    }
    if (sz < 256)
        sz = 256;
    return sz;
}

static void rt_compute_weather_dims(const void *ksg_dev, int *out_w, int *out_h)
{
    int sc = g_rt_cfg.weather_rt_scale;
    int disp_w = 0, disp_h = 0;
    int w = 320, h = 180;

    rt_read_display_dims(ksg_dev, &disp_w, &disp_h);
    if (sc < 0) {
        if (disp_w > 0 && disp_h > 0) {
            w = (disp_w / 2) & ~7;
            h = (disp_h / 2) & ~7;
        } else {
            w = 960;
            h = 540;
        }
        if (w > 1920) w = 1920;
        if (h > 1080) h = 1080;
    } else if (sc >= 2) {
        if (sc > 6) sc = 6;
        w = 320 * sc;
        h = 180 * sc;
    }

    if (disp_w > 0 && disp_h > 0) {
        if (w > disp_w) w = disp_w & ~7;
        if (h > disp_h) h = disp_h & ~7;
    }
    if (w < 320) w = 320;
    if (h < 180) h = 180;

    *out_w = w;
    *out_h = h;
}

/* ---- C Helpers Called from Call-Site Wrappers ---- */

typedef void *(__attribute__((thiscall)) *pfn_create_wrapped_tex_t)(
    void *ksg_dev, int w, int h, int cnt, int fmt, int flags);

static void * __attribute__((used, cdecl, force_align_arg_pointer))
rt_water_create_c(void *ksg_dev, int orig_w, int orig_h, int cnt, int fmt, int flags)
{
    pfn_create_wrapped_tex_t fn = (pfn_create_wrapped_tex_t)g_rt_fn_create_tex;
    int sz = rt_compute_water_size(ksg_dev);
    void *res;

    (void)orig_w;
    (void)orig_h;
    if (!fn)
        return NULL;

    res = fn(ksg_dev, sz, sz, cnt, fmt, flags);
    if (!res && sz > 256) {
        SM5_LOGW("d3d_rt", "Water RT CreateWrappedTexture(%dx%d) failed -> fallback 256x256", sz, sz);
        sz = 256;
        res = fn(ksg_dev, 256, 256, cnt, fmt, flags);
    }
    g_last_water_sz = res ? sz : 0;
    g_stat_water_cnt++;
    SM5_LOGI("d3d_rt", "Water reflection RT #%u: %dx%d (req=%d) -> %p",
             g_stat_water_cnt, sz, sz, g_rt_cfg.water_refl_size, res);
    return res;
}

static void * __attribute__((used, cdecl, force_align_arg_pointer))
rt_weather_tex_c(void *ksg_dev, int orig_w, int orig_h, int cnt, int fmt, int flags)
{
    pfn_create_wrapped_tex_t fn = (pfn_create_wrapped_tex_t)g_rt_fn_create_tex;
    int w = 320, h = 180;
    void *res;

    (void)orig_w;
    (void)orig_h;
    if (!fn)
        return NULL;

    if (g_weather_ds_hooked)
        rt_compute_weather_dims(ksg_dev, &w, &h);
    res = fn(ksg_dev, w, h, cnt, fmt, flags);
    if (!res && (w != 320 || h != 180)) {
        SM5_LOGW("d3d_rt", "Weather RT CreateWrappedTexture(%dx%d) failed -> fallback 320x180", w, h);
        w = 320;
        h = 180;
        res = fn(ksg_dev, w, h, cnt, fmt, flags);
    }
    g_rt_weather_cur_w = w;
    g_rt_weather_cur_h = h;
    g_last_weather_w   = res ? w : 0;
    g_last_weather_h   = res ? h : 0;
    g_stat_weather_cnt++;
    SM5_LOGI("d3d_rt", "Weather effect RT #%u: %dx%d (scale=%d) -> %p",
             g_stat_weather_cnt, w, h, g_rt_cfg.weather_rt_scale, res);
    return res;
}

/* ---- Naked Call-Site Wrappers Preserving Exact Game ABIs ---- */

/* __thiscall wrapper for 0x626F00 (ecx=dev, 5 stack args -> ret 20) */
static void __attribute__((naked)) stub_water_rt(void)
{
    __asm__ __volatile__(
        "push dword ptr [esp+20]\n\t"  /* flags */
        "push dword ptr [esp+20]\n\t"  /* fmt */
        "push dword ptr [esp+20]\n\t"  /* cnt */
        "push dword ptr [esp+20]\n\t"  /* h */
        "push dword ptr [esp+20]\n\t"  /* w */
        "push ecx\n\t"                 /* dev */
        "call %P[fn]\n\t"
        "add  esp, 24\n\t"
        "ret  20\n\t"
        : : [fn]"i"(rt_water_create_c)
    );
}

static void __attribute__((naked)) stub_weather_tex(void)
{
    __asm__ __volatile__(
        "push dword ptr [esp+20]\n\t"  /* flags */
        "push dword ptr [esp+20]\n\t"  /* fmt */
        "push dword ptr [esp+20]\n\t"  /* cnt */
        "push dword ptr [esp+20]\n\t"  /* h */
        "push dword ptr [esp+20]\n\t"  /* w */
        "push ecx\n\t"                 /* dev */
        "call %P[fn]\n\t"
        "add  esp, 24\n\t"
        "ret  20\n\t"
        : : [fn]"i"(rt_weather_tex_c)
    );
}

/* __userpurge wrapper for 0x626550 (eax=dev, edx=w, [esp+4]=h, [esp+8]=fmt, [esp+12]=flags -> ret 12) */
static void __attribute__((naked)) stub_weather_ds(void)
{
    __asm__ __volatile__(
        "mov  edx, dword ptr [%P[cur_w]]\n\t"
        "mov  ecx, dword ptr [%P[cur_h]]\n\t"
        "mov  dword ptr [esp+4], ecx\n\t"
        "jmp  dword ptr [%P[orig]]\n\t"
        : : [cur_w]"i"(&g_rt_weather_cur_w),
            [cur_h]"i"(&g_rt_weather_cur_h),
            [orig]"i"(&g_rt_fn_create_surf)
    );
}

/* ---- Boot & Shutdown ---- */

int d3d_rt_scale_install(void)
{
    int water_sz   = g_rt_cfg.water_refl_size;
    int weather_sc = g_rt_cfg.weather_rt_scale;
    int want_water   = (water_sz > 256);
    int want_weather = (weather_sc < 0 || weather_sc >= 2);
    int ok = 0;

    if (g_rt_active)
        return 1;
    if (!want_water && !want_weather) {
        SM5_LOGI("d3d_rt", "Vanilla RT sizes configured (water=%d weather_scale=%d) -> 0 patches",
                 water_sz, weather_sc);
        return 0;
    }

    g_rt_fn_create_tex  = g_va.d3d.fn_create_wrapped_tex;
    g_rt_fn_create_surf = g_va.d3d.fn_create_raw_surf;

    if (want_water) {
        if (g_va.d3d.va_rt_water_call && g_va.d3d.fn_create_wrapped_tex) {
            if (sm5_hook_patch_rel_call(g_va.d3d.va_rt_water_call,
                                        (void *)stub_water_rt,
                                        g_va.d3d.fn_create_wrapped_tex,
                                        &g_rt_fn_create_tex,
                                        "d3d_rt.water_refl"))
                ok++;
        } else {
            SM5_LOGW("d3d_rt", "Water RT VA unavailable -> skipped");
        }
    }

    if (want_weather) {
        if (g_va.d3d.va_rt_weather_tex_call && g_va.d3d.va_rt_weather_ds_call &&
            g_va.d3d.fn_create_wrapped_tex  && g_va.d3d.fn_create_raw_surf) {
            /* Pre-verify BOTH sites, then patch depth FIRST (vanilla 320x180 no-op until
             * color runs) so color and depth dimensions can never mismatch if a patch fails. */
            if (sm5_hook_verify_rel32_target(g_va.d3d.va_rt_weather_tex_call, 0xE8u,
                                             g_va.d3d.fn_create_wrapped_tex) &&
                sm5_hook_verify_rel32_target(g_va.d3d.va_rt_weather_ds_call, 0xE8u,
                                             g_va.d3d.fn_create_raw_surf)) {
                int ds_ok = sm5_hook_patch_rel_call(g_va.d3d.va_rt_weather_ds_call,
                                                    (void *)stub_weather_ds,
                                                    g_va.d3d.fn_create_raw_surf,
                                                    &g_rt_fn_create_surf,
                                                    "d3d_rt.weather_ds");
                if (ds_ok) {
                    g_weather_ds_hooked = 1;
                    __asm__ __volatile__("" ::: "memory");
                    if (sm5_hook_patch_rel_call(g_va.d3d.va_rt_weather_tex_call,
                                                (void *)stub_weather_tex,
                                                g_va.d3d.fn_create_wrapped_tex,
                                                &g_rt_fn_create_tex,
                                                "d3d_rt.weather_tex"))
                        ok++;
                }
            } else {
                SM5_LOGE("d3d_rt", "Weather RT pre-check failed -> skipped both color & depth hooks");
            }
        } else {
            SM5_LOGW("d3d_rt", "Weather RT VAs unavailable -> skipped");
        }
    }

    if (ok > 0) {
        g_rt_active = 1;
        SM5_LOGI("d3d_rt", "ACTIVE (water_req=%d weather_scale=%d)", water_sz, weather_sc);
        return 1;
    }
    return 0;
}

void d3d_rt_scale_shutdown(void)
{
    if (!g_rt_active)
        return;
    SM5_LOGI("d3d_rt", "stats: water_creates=%u (last=%dx%d) weather_creates=%u (last=%dx%d)",
             g_stat_water_cnt, g_last_water_sz, g_last_water_sz,
             g_stat_weather_cnt, g_last_weather_w, g_last_weather_h);
    g_render_dim_cb = NULL;
    g_rt_active     = 0;
}

int d3d_rt_scale_is_active(void)
{
    return g_rt_active;
}
