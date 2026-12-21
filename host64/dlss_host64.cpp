/* ============================================================================
 * dlss_host64.cpp - 64-bit D3D11 + NVIDIA NGX DLSS/DLAA Companion Worker
 *
 * Build: MSVC x64 (see host64/build_host64.bat) -> ..\sm5dlss_host64.exe
 *        MSVC x64 is mandatory for exact NVSDK_NGX_Parameter vtable ABI.
 *
 * Architecture:
 *   - Launched silently (CREATE_NO_WINDOW) by 32-bit sm5mod.dll (`dlss_client.c`)
 *     with `--pid <game_pid>` only when `[Upscale].Enable = 1`.
 *   - Shares the exact IPC contract directly from `../src/gfx/upscale/dlss_ipc.h`.
 *   - Reverse-owns dual-slot WDDM shared textures (BGRA8 / RGBA16F) so the
 *     32-bit game process loads zero d3d11.dll/dxgi.dll and loses zero VA space.
 *   - Computes M_reproj & pure-rotation M_sky in 64-bit double on CPU to prevent
 *     float32 world-coordinate cancellation (SM5 world coords up to 150,000u).
 *   - Runs unified M0/M1 composite CS + NVSDK_NGX_D3D11_EvaluateFeature directly
 *     into shared UAV output.
 *   - Monitors parent game process handle -> exits in <5ms on game exit/crash.
 * ============================================================================ */

#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <mmsystem.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../src/gfx/upscale/dlss_ipc.h"
#include "ngx_mini.h"

#define SAFE_RELEASE(p) do { if (p) { (p)->Release(); (p) = nullptr; } } while (0)

static FILE *g_log = nullptr;
static double g_qpc_to_us = 0.0;

static inline int64_t qpc_now() {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

static void hlog(const char *fmt, ...) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (g_log) {
        fprintf(g_log, "[%02u:%02u:%02u.%03u] %s\n",
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, buf);
        fflush(g_log);
    } else {
        printf("[%02u:%02u:%02u.%03u] %s\n",
               st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, buf);
    }
}

/* -------------------------------------------------------------------------- */
/* 64-bit Double Matrix Helpers (Row-Vector Convention: v_clip = v_world * M) */
/* -------------------------------------------------------------------------- */

static void mat4d_mul(double out[16], const double a[16], const double b[16]) {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            out[r * 4 + c] =
                a[r * 4 + 0] * b[0 * 4 + c] +
                a[r * 4 + 1] * b[1 * 4 + c] +
                a[r * 4 + 2] * b[2 * 4 + c] +
                a[r * 4 + 3] * b[3 * 4 + c];
        }
    }
}

static bool mat4d_invert(double out[16], const double m[16]) {
    double aug[4][8];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            aug[r][c]     = m[r * 4 + c];
            aug[r][c + 4] = (r == c) ? 1.0 : 0.0;
        }
    }
    for (int col = 0; col < 4; ++col) {
        int piv = col;
        double best = fabs(aug[col][col]);
        for (int r = col + 1; r < 4; ++r) {
            double v = fabs(aug[r][col]);
            if (v > best) { best = v; piv = r; }
        }
        if (best < 1e-18)
            return false;
        if (piv != col) {
            for (int c = 0; c < 8; ++c) std::swap(aug[col][c], aug[piv][c]);
        }
        double inv_p = 1.0 / aug[col][col];
        for (int c = 0; c < 8; ++c) aug[col][c] *= inv_p;
        for (int r = 0; r < 4; ++r) {
            if (r == col) continue;
            double f = aug[r][col];
            if (f == 0.0) continue;
            for (int c = 0; c < 8; ++c) aug[r][c] -= f * aug[col][c];
        }
    }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            out[r * 4 + c] = aug[r][c + 4];
    return true;
}

static void mat4f_set_identity(float out[16]) {
    memset(out, 0, 16 * sizeof(float));
    out[0] = out[5] = out[10] = out[15] = 1.0f;
}

static void compute_reproj_matrices(
    const float cur_view_f[16], const float cur_proj_f[16], const float cur_vp_f[16],
    const float prev_view_f[16], const float prev_proj_f[16], const float prev_vp_f[16],
    float out_reproj[16], float out_sky[16])
{
    double cur_vp[16], prev_vp[16], inv_cur_vp[16], reproj_d[16];
    for (int i = 0; i < 16; ++i) {
        cur_vp[i]  = (double)cur_vp_f[i];
        prev_vp[i] = (double)prev_vp_f[i];
    }
    if (mat4d_invert(inv_cur_vp, cur_vp)) {
        mat4d_mul(reproj_d, inv_cur_vp, prev_vp);
        for (int i = 0; i < 16; ++i) out_reproj[i] = (float)reproj_d[i];
    } else {
        mat4f_set_identity(out_reproj);
    }

    double cv_rot[16], pv_rot[16], cp[16], pp[16];
    for (int i = 0; i < 16; ++i) {
        cv_rot[i] = (double)cur_view_f[i];
        pv_rot[i] = (double)prev_view_f[i];
        cp[i]     = (double)cur_proj_f[i];
        pp[i]     = (double)prev_proj_f[i];
    }
    cv_rot[12] = cv_rot[13] = cv_rot[14] = 0.0; cv_rot[15] = 1.0;
    pv_rot[12] = pv_rot[13] = pv_rot[14] = 0.0; pv_rot[15] = 1.0;

    double cvp_sky[16], pvp_sky[16], inv_cvp_sky[16], sky_d[16];
    mat4d_mul(cvp_sky, cv_rot, cp);
    mat4d_mul(pvp_sky, pv_rot, pp);
    if (mat4d_invert(inv_cvp_sky, cvp_sky)) {
        mat4d_mul(sky_d, inv_cvp_sky, pvp_sky);
        for (int i = 0; i < 16; ++i) out_sky[i] = (float)sky_d[i];
    } else {
        mat4f_set_identity(out_sky);
    }
}

/* -------------------------------------------------------------------------- */
/* HLSL Compute Shaders (Unified 24-bit Depth Unpack + M0/M1 MV + Debug Viz)  */
/* -------------------------------------------------------------------------- */

static const char *k_hlsl_cs_m0_mv = R"(
Texture2D<float4>   gDepthPacked : register(t0);
Texture2D<float4>   gMvDyn       : register(t1);
RWTexture2D<float2> gMV          : register(u0);
RWTexture2D<float>  gDepthF32    : register(u1);

cbuffer CB : register(b0) {
    row_major float4x4 gCurToPrevClip;
    row_major float4x4 gSkyToPrevClip;
    float2 gRenderSize;
    float2 gInvRenderSize;
    uint   gW;
    uint   gH;
    uint   gFlags;
    uint   gPad;
};

[numthreads(16, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= gW || tid.y >= gH) return;

    float depth = 1.0;
    if ((gFlags & 2u) != 0u) {
        float4 dp = gDepthPacked.Load(int3(tid.xy, 0));
        uint r8 = (uint)(dp.r * 255.0 + 0.5);
        uint g8 = (uint)(dp.g * 255.0 + 0.5);
        uint b8 = (uint)(dp.b * 255.0 + 0.5);
        depth = (float)((r8 << 16) | (g8 << 8) | b8) * (1.0 / 16777215.0);
    }
    gDepthF32[tid.xy] = depth;

    if ((gFlags & (1u | 4u)) != 0u) {
        gMV[tid.xy] = float2(0.0, 0.0);
        return;
    }

    float4 dyn = gMvDyn.Load(int3(tid.xy, 0));
    if (dyn.z > 0.5) {
        float2 dmv = all(isfinite(dyn.xy)) ? clamp(dyn.xy, -gRenderSize, gRenderSize) : float2(0.0, 0.0);
        if ((gFlags & 8u) != 0u) dmv = -dmv;
        gMV[tid.xy] = dmv;
        return;
    }

    float2 uv_cur  = (float2(tid.xy) + 0.5) * gInvRenderSize;
    float2 ndc_cur = float2(uv_cur.x * 2.0 - 1.0, 1.0 - uv_cur.y * 2.0);
    float4 clip_prev = (depth >= 0.999999)
        ? mul(float4(ndc_cur, 0.5, 1.0), gSkyToPrevClip)
        : mul(float4(ndc_cur, depth, 1.0), gCurToPrevClip);

    float2 mv_px = float2(0.0, 0.0);
    if (clip_prev.w > 1e-5) {
        float2 ndc_prev = clip_prev.xy / clip_prev.w;
        float2 uv_prev  = float2(ndc_prev.x * 0.5 + 0.5, 0.5 - ndc_prev.y * 0.5);
        mv_px = (uv_prev - uv_cur) * gRenderSize;
        mv_px = all(isfinite(mv_px)) ? clamp(mv_px, -gRenderSize, gRenderSize) : float2(0.0, 0.0);
        if ((gFlags & 8u) != 0u) mv_px = -mv_px;
    }
    gMV[tid.xy] = mv_px;
}
)";

static const char *k_hlsl_cs_m0_only = R"(
Texture2D<float4>   gDepthPacked : register(t0);
RWTexture2D<float2> gMV          : register(u0);
RWTexture2D<float>  gDepthF32    : register(u1);

cbuffer CB : register(b0) {
    row_major float4x4 gCurToPrevClip;
    row_major float4x4 gSkyToPrevClip;
    float2 gRenderSize;
    float2 gInvRenderSize;
    uint   gW;
    uint   gH;
    uint   gFlags;
    uint   gPad;
};

[numthreads(16, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= gW || tid.y >= gH) return;

    float depth = 1.0;
    if ((gFlags & 2u) != 0u) {
        float4 dp = gDepthPacked.Load(int3(tid.xy, 0));
        uint r8 = (uint)(dp.r * 255.0 + 0.5);
        uint g8 = (uint)(dp.g * 255.0 + 0.5);
        uint b8 = (uint)(dp.b * 255.0 + 0.5);
        depth = (float)((r8 << 16) | (g8 << 8) | b8) * (1.0 / 16777215.0);
    }
    gDepthF32[tid.xy] = depth;

    if ((gFlags & (1u | 4u)) != 0u) {
        gMV[tid.xy] = float2(0.0, 0.0);
        return;
    }

    float2 uv_cur  = (float2(tid.xy) + 0.5) * gInvRenderSize;
    float2 ndc_cur = float2(uv_cur.x * 2.0 - 1.0, 1.0 - uv_cur.y * 2.0);
    float4 clip_prev = (depth >= 0.999999)
        ? mul(float4(ndc_cur, 0.5, 1.0), gSkyToPrevClip)
        : mul(float4(ndc_cur, depth, 1.0), gCurToPrevClip);

    float2 mv_px = float2(0.0, 0.0);
    if (clip_prev.w > 1e-5) {
        float2 ndc_prev = clip_prev.xy / clip_prev.w;
        float2 uv_prev  = float2(ndc_prev.x * 0.5 + 0.5, 0.5 - ndc_prev.y * 0.5);
        mv_px = (uv_prev - uv_cur) * gRenderSize;
        mv_px = all(isfinite(mv_px)) ? clamp(mv_px, -gRenderSize, gRenderSize) : float2(0.0, 0.0);
        if ((gFlags & 8u) != 0u) mv_px = -mv_px;
    }
    gMV[tid.xy] = mv_px;
}
)";

static const char *k_hlsl_cs_dbg_mv = R"(
Texture2D<float2>   gMV    : register(t0);
Texture2D<float>    gDepth : register(t1);
Texture2D<float4>   gMvDyn : register(t2);
RWTexture2D<float4> gOut   : register(u0);

cbuffer CB : register(b0) {
    uint gDW;
    uint gDH;
    uint gRW;
    uint gRH;
    uint gMode;
    uint gHasDyn;
    uint gPad0;
    uint gPad1;
};

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= gDW || tid.y >= gDH) return;
    int2 rtid = int2((tid.x * gRW) / max(gDW, 1u), (tid.y * gRH) / max(gDH, 1u));
    float2 mv = gMV.Load(int3(rtid, 0));
    float  d  = gDepth.Load(int3(rtid, 0));
    float  is_dyn = (gHasDyn != 0u && gMvDyn.Load(int3(rtid, 0)).z > 0.5) ? 1.0 : 0.0;
    if (gMode == 2u) {
        float v = saturate(1.0 - pow(saturate(d), 64.0));
        gOut[tid.xy] = float4(v, v, v, 1.0);
    } else if (gMode == 3u) {
        if (is_dyn > 0.5) {
            float spd = saturate(length(mv) * (1.0 / 12.0));
            gOut[tid.xy] = float4(spd, 0.70 + 0.30 * spd, 1.0 - 0.85 * spd, 1.0);
        } else {
            float v = saturate(1.0 - pow(saturate(d), 64.0)) * 0.28;
            gOut[tid.xy] = float4(v, v, v, 1.0);
        }
    } else {
        float r = saturate(abs(mv.x) * (1.0 / 16.0));
        float g = saturate(abs(mv.y) * (1.0 / 16.0));
        float b = (is_dyn > 0.5) ? 0.65 : ((d >= 0.999999) ? 0.30 : 0.0);
        gOut[tid.xy] = float4(r, g, b, 1.0);
    }
}
)";

/* -------------------------------------------------------------------------- */
/* Host State                                                                 */
/* -------------------------------------------------------------------------- */

struct HostState {
    std::wstring         exe_dir;
    ID3D11Device        *dev        = nullptr;
    ID3D11DeviceContext *ctx        = nullptr;
    ID3D11Query         *q_event    = nullptr;
    ID3D11Query         *q_disjoint = nullptr;
    ID3D11Query         *q_ts0      = nullptr;
    ID3D11Query         *q_ts1      = nullptr;
    ID3D11Query         *q_ts2      = nullptr;

    ID3D11ComputeShader *cs_m0_mv   = nullptr;
    ID3D11ComputeShader *cs_m0_only = nullptr;
    ID3D11ComputeShader *cs_dbg_mv  = nullptr;
    ID3D11Buffer        *cb_m0      = nullptr;
    ID3D11Buffer        *cb_dbg     = nullptr;

    /* Reverse-owned shared textures (dual-slot ring) */
    ID3D11Texture2D           *t_color[SM5_DLSS_RING_SLOTS]    = { nullptr, nullptr };
    ID3D11Texture2D           *t_depth[SM5_DLSS_RING_SLOTS]    = { nullptr, nullptr };
    ID3D11ShaderResourceView  *srv_depth[SM5_DLSS_RING_SLOTS]  = { nullptr, nullptr };
    ID3D11Texture2D           *t_mv_dyn[SM5_DLSS_RING_SLOTS]   = { nullptr, nullptr };
    ID3D11ShaderResourceView  *srv_mv_dyn[SM5_DLSS_RING_SLOTS] = { nullptr, nullptr };
    ID3D11Texture2D           *t_out[SM5_DLSS_RING_SLOTS]      = { nullptr, nullptr };
    ID3D11UnorderedAccessView *uav_out[SM5_DLSS_RING_SLOTS]    = { nullptr, nullptr };

    /* Private D3D11 textures for NGX */
    ID3D11Texture2D           *t_depth_f32   = nullptr;
    ID3D11ShaderResourceView  *srv_depth_f32 = nullptr;
    ID3D11UnorderedAccessView *uav_depth_f32 = nullptr;
    ID3D11Texture2D           *t_mv_full     = nullptr;
    ID3D11ShaderResourceView  *srv_mv_full   = nullptr;
    ID3D11UnorderedAccessView *uav_mv_full   = nullptr;

    uint32_t cur_rw = 0, cur_rh = 0, cur_dw = 0, cur_dh = 0;
    uint32_t cur_pq     = SM5_DLSS_PQ_DLAA;
    uint32_t cur_preset = NVSDK_NGX_DLSS_Hint_Render_Preset_E;
    bool     pipeline_ready = false;

    /* NGX state */
    NgxApi                    ngx{};
    bool                      ngx_inited    = false;
    NVSDK_NGX_Parameter      *ngx_cap       = nullptr;
    NVSDK_NGX_Parameter      *ngx_params    = nullptr;
    NVSDK_NGX_Handle         *ngx_dlss      = nullptr;
    uint32_t                  ngx_available = 0;
    uint32_t                  ngx_init_res  = 0;
    std::vector<std::wstring> dlss_search_dirs;
    char                      adapter_name[128] = {0};
};

static void host_release_pipeline(HostState &S) {
    if (S.ctx) {
        S.ctx->ClearState();
        S.ctx->Flush();
    }
    if (S.ngx_dlss && S.ngx.ReleaseFeature) {
        S.ngx.ReleaseFeature(S.ngx_dlss);
        S.ngx_dlss = nullptr;
    }
    SAFE_RELEASE(S.uav_mv_full);
    SAFE_RELEASE(S.srv_mv_full);
    SAFE_RELEASE(S.t_mv_full);
    SAFE_RELEASE(S.uav_depth_f32);
    SAFE_RELEASE(S.srv_depth_f32);
    SAFE_RELEASE(S.t_depth_f32);
    for (uint32_t s = 0; s < SM5_DLSS_RING_SLOTS; ++s) {
        SAFE_RELEASE(S.uav_out[s]);
        SAFE_RELEASE(S.t_out[s]);
        SAFE_RELEASE(S.srv_mv_dyn[s]);
        SAFE_RELEASE(S.t_mv_dyn[s]);
        SAFE_RELEASE(S.srv_depth[s]);
        SAFE_RELEASE(S.t_depth[s]);
        SAFE_RELEASE(S.t_color[s]);
    }
    S.cur_rw = S.cur_rh = S.cur_dw = S.cur_dh = 0;
    S.pipeline_ready = false;
}

static void host_shutdown(HostState &S) {
    host_release_pipeline(S);
    if (S.ngx_params && S.ngx.DestroyParameters) {
        S.ngx.DestroyParameters(S.ngx_params);
        S.ngx_params = nullptr;
    }
    if (S.ngx_cap && S.ngx.DestroyParameters) {
        S.ngx.DestroyParameters(S.ngx_cap);
        S.ngx_cap = nullptr;
    }
    if (S.ngx_inited && S.ngx.Shutdown1 && S.dev) {
        S.ngx.Shutdown1(S.dev);
        S.ngx_inited = false;
    }
    SAFE_RELEASE(S.cb_dbg);
    SAFE_RELEASE(S.cb_m0);
    SAFE_RELEASE(S.cs_dbg_mv);
    SAFE_RELEASE(S.cs_m0_only);
    SAFE_RELEASE(S.cs_m0_mv);
    SAFE_RELEASE(S.q_ts2);
    SAFE_RELEASE(S.q_ts1);
    SAFE_RELEASE(S.q_ts0);
    SAFE_RELEASE(S.q_disjoint);
    SAFE_RELEASE(S.q_event);
    SAFE_RELEASE(S.ctx);
    SAFE_RELEASE(S.dev);
}

static bool compile_cs(ID3D11Device *dev, const char *src, ID3D11ComputeShader **out_cs, const char *tag) {
    ID3DBlob *blob = nullptr, *err = nullptr;
    HRESULT hr = D3DCompile(src, strlen(src), tag, nullptr, nullptr, "main", "cs_5_0",
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
    if (FAILED(hr)) {
        hlog("D3DCompile(%s) failed 0x%08lX: %s", tag, (unsigned long)hr,
             err ? (const char *)err->GetBufferPointer() : "(no msg)");
        SAFE_RELEASE(err);
        SAFE_RELEASE(blob);
        return false;
    }
    hr = dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, out_cs);
    SAFE_RELEASE(err);
    SAFE_RELEASE(blob);
    return SUCCEEDED(hr);
}

static void collect_dlss_search_dirs(const std::wstring &exe_dir, std::vector<std::wstring> &dirs) {
    dirs.clear();
    /* 1. User override folder <_sm5mod>\dlss (optional newer nvngx_dlss.dll for Preset J/K) */
    dirs.push_back(exe_dir + L"\\dlss");
    dirs.push_back(exe_dir);

    /* 2. NVIDIA DriverStore (newest first) */
    struct Cand { FILETIME ft; std::wstring dir; };
    std::vector<Cand> cands;
    wchar_t sysDir[MAX_PATH] = {0};
    UINT sysLen = GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring repoRoot = (sysLen > 0 && sysLen < MAX_PATH)
                          ? (std::wstring(sysDir) + L"\\DriverStore\\FileRepository\\")
                          : std::wstring(L"C:\\Windows\\System32\\DriverStore\\FileRepository\\");
    std::wstring searchPat = repoRoot + L"nv*";
    WIN32_FIND_DATAW fd{};
    HANDLE hf = FindFirstFileW(searchPat.c_str(), &fd);
    if (hf != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                std::wstring d = repoRoot + fd.cFileName;
                std::wstring f = d + L"\\nvngx_dlss.dll";
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                if (GetFileAttributesExW(f.c_str(), GetFileExInfoStandard, &fad)) {
                    cands.push_back({fad.ftLastWriteTime, d});
                }
            }
        } while (FindNextFileW(hf, &fd));
        FindClose(hf);
    }
    std::sort(cands.begin(), cands.end(), [](const Cand &a, const Cand &b) {
        return CompareFileTime(&a.ft, &b.ft) > 0;
    });
    for (const auto &c : cands) dirs.push_back(c.dir);
}

static void __cdecl ngx_log_cb(const char *msg, NVSDK_NGX_Logging_Level lvl, int comp) {
    (void)lvl; (void)comp;
    if (msg && msg[0]) {
        if (strstr(msg, "error") || strstr(msg, "Error") || strstr(msg, "FAIL") ||
            strstr(msg, "fail")  || strstr(msg, "Preset") || strstr(msg, "version")) {
            hlog("[NGX] %s", msg);
        }
    }
}

static bool host_init_device(HostState &S, bool match_luid, uint32_t luid_lo, int32_t luid_hi,
                             char *errbuf, size_t errcap)
{
    IDXGIFactory1 *fac = nullptr;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&fac);
    if (FAILED(hr)) {
        _snprintf(errbuf, errcap, "CreateDXGIFactory1 failed 0x%08lX", (unsigned long)hr);
        return false;
    }

    IDXGIAdapter1 *chosen = nullptr;
    IDXGIAdapter1 *nv_fallback = nullptr;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1 *adp = nullptr;
        if (fac->EnumAdapters1(i, &adp) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc{};
        adp->GetDesc1(&desc);
        if (match_luid && desc.AdapterLuid.LowPart == luid_lo && desc.AdapterLuid.HighPart == luid_hi) {
            chosen = adp;
            break;
        }
        if (!nv_fallback && desc.VendorId == 0x10DEu) {
            nv_fallback = adp;
            adp->AddRef();
        }
        adp->Release();
    }
    if (!chosen && nv_fallback) {
        chosen = nv_fallback;
        nv_fallback = nullptr;
    }
    SAFE_RELEASE(nv_fallback);
    SAFE_RELEASE(fac);

    if (!chosen) {
        _snprintf(errbuf, errcap, "No matching DXGI adapter (LUID %08X:%08X)", luid_hi, luid_lo);
        return false;
    }

    DXGI_ADAPTER_DESC1 ad{};
    chosen->GetDesc1(&ad);
    WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, S.adapter_name, sizeof(S.adapter_name), nullptr, nullptr);
    hlog("Adapter: %s (Vendor=0x%04X LUID=%08X:%08X VRAM=%.0f MiB)",
         S.adapter_name, ad.VendorId, (unsigned)ad.AdapterLuid.HighPart, (unsigned)ad.AdapterLuid.LowPart,
         (double)ad.DedicatedVideoMemory / (1024.0 * 1024.0));

    D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL fl_out{};
    hr = D3D11CreateDevice(chosen, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_SINGLETHREADED,
                           fls, 2, D3D11_SDK_VERSION, &S.dev, &fl_out, &S.ctx);
    chosen->Release();
    if (FAILED(hr)) {
        _snprintf(errbuf, errcap, "D3D11CreateDevice failed 0x%08lX", (unsigned long)hr);
        return false;
    }

    /* Raise GPU scheduler priority to +7 so WDDM never preempts NGX behind DWM/background apps */
    {
        IDXGIDevice *dxgiDev = nullptr;
        if (SUCCEEDED(S.dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgiDev)) && dxgiDev) {
            HRESULT phr = dxgiDev->SetGPUThreadPriority(7);
            hlog("IDXGIDevice::SetGPUThreadPriority(+7) => 0x%08lX", (unsigned long)phr);
            dxgiDev->Release();
        }
    }

    D3D11_QUERY_DESC qd{};
    qd.Query = D3D11_QUERY_EVENT;
    S.dev->CreateQuery(&qd, &S.q_event);
    qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
    S.dev->CreateQuery(&qd, &S.q_disjoint);
    qd.Query = D3D11_QUERY_TIMESTAMP;
    S.dev->CreateQuery(&qd, &S.q_ts0);
    S.dev->CreateQuery(&qd, &S.q_ts1);
    S.dev->CreateQuery(&qd, &S.q_ts2);

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = 256;
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(S.dev->CreateBuffer(&cbd, nullptr, &S.cb_m0)) || !S.cb_m0) {
        _snprintf(errbuf, errcap, "CreateBuffer(cb_m0) failed");
        return false;
    }

    cbd.ByteWidth = 32;
    if (FAILED(S.dev->CreateBuffer(&cbd, nullptr, &S.cb_dbg)) || !S.cb_dbg) {
        _snprintf(errbuf, errcap, "CreateBuffer(cb_dbg) failed");
        return false;
    }

    if (!compile_cs(S.dev, k_hlsl_cs_m0_mv, &S.cs_m0_mv, "cs_m0_mv") ||
        !compile_cs(S.dev, k_hlsl_cs_m0_only, &S.cs_m0_only, "cs_m0_only") ||
        !compile_cs(S.dev, k_hlsl_cs_dbg_mv, &S.cs_dbg_mv, "cs_dbg_mv")) {
        _snprintf(errbuf, errcap, "Compute shader compilation failed");
        return false;
    }

    collect_dlss_search_dirs(S.exe_dir, S.dlss_search_dirs);
    if (!ngx_load_core(&S.ngx)) {
        _snprintf(errbuf, errcap, "Failed to load _nvngx.dll");
        hlog("ERROR: %s", errbuf);
        S.ngx_available = 0;
        S.ngx_init_res  = NVSDK_NGX_Result_FAIL_PlatformError;
        return false;
    }

    std::wstring logsDir  = S.exe_dir + L"\\logs";
    std::wstring cacheDir = logsDir + L"\\ngx_cache";
    CreateDirectoryW(logsDir.c_str(), nullptr);
    CreateDirectoryW(cacheDir.c_str(), nullptr);

    std::vector<const wchar_t *> pathPtrs;
    for (const auto &d : S.dlss_search_dirs) pathPtrs.push_back(d.c_str());

    NVSDK_NGX_FeatureCommonInfo fci{};
    fci.PathListInfo.Path                 = pathPtrs.empty() ? nullptr : pathPtrs.data();
    fci.PathListInfo.Length               = (unsigned int)pathPtrs.size();
    fci.LoggingInfo.LoggingCallback       = ngx_log_cb;
    fci.LoggingInfo.MinimumLoggingLevel   = NVSDK_NGX_LOGGING_LEVEL_OFF;
    fci.LoggingInfo.DisableOtherLoggingSinks = true;

    NVSDK_NGX_Result r = S.ngx.Init_ProjectID(
        "a1b2c3d4-5555-4b99-9000-534d35444c53",
        NVSDK_NGX_ENGINE_TYPE_CUSTOM,
        "2.0.0",
        cacheDir.c_str(),
        S.dev,
        NVSDK_NGX_Version_API,
        &fci);
    S.ngx_init_res = r;
    hlog("NGX Init_ProjectID => 0x%08X (%s) [searchDirs=%zu]", r, ngx_result_str(r), pathPtrs.size());

    if (NVSDK_NGX_FAILED(r)) {
        _snprintf(errbuf, errcap, "NGX Init_ProjectID failed 0x%08X (%s)", r, ngx_result_str(r));
        return false;
    }

    S.ngx_inited = true;
    NVSDK_NGX_Result rc = S.ngx.GetCapabilityParameters(&S.ngx_cap);
    if (NVSDK_NGX_SUCCEEDED(rc) && S.ngx_cap) {
        int avail = 0, needs_upd = 0;
        unsigned int maj = 0, min = 0;
        S.ngx_cap->Get(NGX_PARAM_SUPERSAMPLING_AVAILABLE, &avail);
        S.ngx_cap->Get(NGX_PARAM_SUPERSAMPLING_NEEDS_UPD, &needs_upd);
        S.ngx_cap->Get(NGX_PARAM_SUPERSAMPLING_MIN_DRV_MAJ, &maj);
        S.ngx_cap->Get(NGX_PARAM_SUPERSAMPLING_MIN_DRV_MIN, &min);
        S.ngx_available = (avail != 0) ? 1u : 0u;
        hlog("NGX SuperSampling.Available=%d NeedsUpd=%d MinDrv=%u.%u", avail, needs_upd, maj, min);
    }
    S.ngx.AllocateParameters(&S.ngx_params);
    if (!S.ngx_available || !S.ngx_params) {
        _snprintf(errbuf, errcap, "NGX SuperSampling unavailable (avail=%u)", S.ngx_available);
        return false;
    }
    return true;
}

static HRESULT create_shared_tex(ID3D11Device *dev, UINT w, UINT h, DXGI_FORMAT fmt, UINT bind,
                                 ID3D11Texture2D **out_tex, uint32_t *out_kmt_handle)
{
    *out_tex        = nullptr;
    *out_kmt_handle = 0;

    D3D11_TEXTURE2D_DESC d{};
    d.Width            = w;
    d.Height           = h;
    d.MipLevels        = 1;
    d.ArraySize        = 1;
    d.Format           = fmt;
    d.SampleDesc.Count = 1;
    d.Usage            = D3D11_USAGE_DEFAULT;
    d.BindFlags        = bind;
    d.MiscFlags        = D3D11_RESOURCE_MISC_SHARED;

    ID3D11Texture2D *tex = nullptr;
    HRESULT hr = dev->CreateTexture2D(&d, nullptr, &tex);
    if (FAILED(hr)) return hr;

    IDXGIResource *res = nullptr;
    hr = tex->QueryInterface(__uuidof(IDXGIResource), (void **)&res);
    if (FAILED(hr)) { tex->Release(); return hr; }

    HANDLE hShared = nullptr;
    hr = res->GetSharedHandle(&hShared);
    res->Release();
    if (FAILED(hr)) { tex->Release(); return hr; }

    *out_tex        = tex;
    *out_kmt_handle = (uint32_t)(uintptr_t)hShared;
    return S_OK;
}

static bool host_setup_pipeline(HostState &S, sm5_dlss_ipc_shm_t *shm) {
    host_release_pipeline(S);

    UINT rw = shm->render_w, rh = shm->render_h;
    UINT dw = shm->display_w, dh = shm->display_h;
    if (rw == 0 || rh == 0 || dw == 0 || dh == 0) {
        _snprintf(shm->last_msg, sizeof(shm->last_msg), "Invalid dimensions %ux%u -> %ux%u", rw, rh, dw, dh);
        return false;
    }

    HRESULT hr;
    const bool hdr_fp16 = ((shm->create_flags & SM5_DLSS_CREATE_HDR_FP16) != 0u);
    const DXGI_FORMAT color_fmt = hdr_fp16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;

    for (uint32_t s = 0; s < SM5_DLSS_RING_SLOTS; ++s) {
        shm->h_color[s] = shm->h_depth[s] = shm->h_out[s] = shm->h_mv_dyn[s] = 0;

        hr = create_shared_tex(S.dev, rw, rh, color_fmt,
                               D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
                               &S.t_color[s], &shm->h_color[s]);
        if (FAILED(hr)) {
            _snprintf(shm->last_msg, sizeof(shm->last_msg), "T_color[%u] fail 0x%08lX", s, (unsigned long)hr);
            host_release_pipeline(S);
            return false;
        }

        hr = create_shared_tex(S.dev, rw, rh, DXGI_FORMAT_B8G8R8A8_UNORM,
                               D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
                               &S.t_depth[s], &shm->h_depth[s]);
        if (FAILED(hr)) {
            _snprintf(shm->last_msg, sizeof(shm->last_msg), "T_depth[%u] fail 0x%08lX", s, (unsigned long)hr);
            host_release_pipeline(S);
            return false;
        }
        hr = S.dev->CreateShaderResourceView(S.t_depth[s], nullptr, &S.srv_depth[s]);
        if (FAILED(hr) || !S.srv_depth[s]) {
            _snprintf(shm->last_msg, sizeof(shm->last_msg), "SRV_depth[%u] fail 0x%08lX", s, (unsigned long)hr);
            host_release_pipeline(S);
            return false;
        }

        hr = create_shared_tex(S.dev, dw, dh, color_fmt,
                               D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS,
                               &S.t_out[s], &shm->h_out[s]);
        if (FAILED(hr)) {
            _snprintf(shm->last_msg, sizeof(shm->last_msg), "T_out[%u] fail 0x%08lX", s, (unsigned long)hr);
            host_release_pipeline(S);
            return false;
        }
        hr = S.dev->CreateUnorderedAccessView(S.t_out[s], nullptr, &S.uav_out[s]);
        if (FAILED(hr) || !S.uav_out[s]) {
            _snprintf(shm->last_msg, sizeof(shm->last_msg), "UAV_out[%u] fail 0x%08lX", s, (unsigned long)hr);
            host_release_pipeline(S);
            return false;
        }

        if ((shm->create_flags & SM5_DLSS_CREATE_MV_DYN) != 0u) {
            hr = create_shared_tex(S.dev, rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                   D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
                                   &S.t_mv_dyn[s], &shm->h_mv_dyn[s]);
            if (FAILED(hr)) {
                hlog("WARNING: T_mv_dyn[%u] (RGBA16F) create failed 0x%08lX; continuing M0-only", s, (unsigned long)hr);
                shm->h_mv_dyn[s] = 0;
            } else if (FAILED(S.dev->CreateShaderResourceView(S.t_mv_dyn[s], nullptr, &S.srv_mv_dyn[s]))) {
                hlog("WARNING: SRV_mv_dyn[%u] create failed; continuing M0-only", s);
                SAFE_RELEASE(S.t_mv_dyn[s]);
                shm->h_mv_dyn[s] = 0;
            }
        }
    }

    D3D11_TEXTURE2D_DESC pd{};
    pd.Width = rw; pd.Height = rh; pd.MipLevels = 1; pd.ArraySize = 1;
    pd.SampleDesc.Count = 1; pd.Usage = D3D11_USAGE_DEFAULT;
    pd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    pd.Format = DXGI_FORMAT_R16G16_FLOAT;
    hr = S.dev->CreateTexture2D(&pd, nullptr, &S.t_mv_full);
    if (FAILED(hr) ||
        FAILED(S.dev->CreateShaderResourceView(S.t_mv_full, nullptr, &S.srv_mv_full)) ||
        FAILED(S.dev->CreateUnorderedAccessView(S.t_mv_full, nullptr, &S.uav_mv_full))) {
        _snprintf(shm->last_msg, sizeof(shm->last_msg), "T_mv_full/views fail");
        host_release_pipeline(S);
        return false;
    }

    pd.Format = DXGI_FORMAT_R32_FLOAT;
    hr = S.dev->CreateTexture2D(&pd, nullptr, &S.t_depth_f32);
    if (FAILED(hr) ||
        FAILED(S.dev->CreateShaderResourceView(S.t_depth_f32, nullptr, &S.srv_depth_f32)) ||
        FAILED(S.dev->CreateUnorderedAccessView(S.t_depth_f32, nullptr, &S.uav_depth_f32))) {
        _snprintf(shm->last_msg, sizeof(shm->last_msg), "T_depth_f32/views fail");
        host_release_pipeline(S);
        return false;
    }

    if (!S.ngx_inited || !S.ngx_available || !S.ngx_params) {
        _snprintf(shm->last_msg, sizeof(shm->last_msg), "NGX not initialized");
        host_release_pipeline(S);
        return false;
    }

    S.ngx_params->Reset();
    S.ngx_params->Set(NGX_PARAM_CREATION_NODE_MASK, 1u);
    S.ngx_params->Set(NGX_PARAM_VISIBILITY_NODE_MASK, 1u);
    S.ngx_params->Set(NGX_PARAM_WIDTH, rw);
    S.ngx_params->Set(NGX_PARAM_HEIGHT, rh);
    S.ngx_params->Set(NGX_PARAM_OUT_WIDTH, dw);
    S.ngx_params->Set(NGX_PARAM_OUT_HEIGHT, dh);
    S.ngx_params->Set(NGX_PARAM_PERF_QUALITY, (int)shm->perf_quality);
    {
        int dlss_flags = (int)NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
        if (hdr_fp16)
            dlss_flags |= (int)NVSDK_NGX_DLSS_Feature_Flags_IsHDR | (int)NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
        S.ngx_params->Set(NGX_PARAM_DLSS_CREATE_FLAGS, dlss_flags);
    }
    if (shm->preset != 0) {
        S.ngx_params->Set(NGX_PARAM_DLSS_PRESET_DLAA, shm->preset);
        S.ngx_params->Set(NGX_PARAM_DLSS_PRESET_QUALITY, shm->preset);
        S.ngx_params->Set(NGX_PARAM_DLSS_PRESET_BALANCED, shm->preset);
        S.ngx_params->Set(NGX_PARAM_DLSS_PRESET_PERFORMANCE, shm->preset);
        S.ngx_params->Set(NGX_PARAM_DLSS_PRESET_ULTRA_PERF, shm->preset);
    }

    NVSDK_NGX_Result r = S.ngx.CreateFeature(S.ctx, NVSDK_NGX_Feature_SuperSampling, S.ngx_params, &S.ngx_dlss);
    if (NVSDK_NGX_FAILED(r) || !S.ngx_dlss) {
        _snprintf(shm->last_msg, sizeof(shm->last_msg), "NGX CreateFeature fail 0x%08X(%s)", r, ngx_result_str(r));
        hlog("ERROR: %s", shm->last_msg);
        host_release_pipeline(S);
        return false;
    }

    S.ngx_params->Set(NGX_PARAM_COLOR, (ID3D11Resource *)S.t_color[0]);
    S.ngx_params->Set(NGX_PARAM_OUTPUT, (ID3D11Resource *)S.t_out[0]);
    S.ngx_params->Set(NGX_PARAM_DEPTH, (ID3D11Resource *)S.t_depth_f32);
    S.ngx_params->Set(NGX_PARAM_MOTION_VECTORS, (ID3D11Resource *)S.t_mv_full);
    S.ngx_params->Set(NGX_PARAM_SUBRECT_W, rw);
    S.ngx_params->Set(NGX_PARAM_SUBRECT_H, rh);

    S.cur_rw = rw; S.cur_rh = rh; S.cur_dw = dw; S.cur_dh = dh;
    S.cur_pq         = shm->perf_quality;
    S.cur_preset     = shm->preset;
    S.pipeline_ready = true;
    shm->host_ready_flags |= 4u;

    _snprintf(shm->last_msg, sizeof(shm->last_msg),
              "Pipeline ready(2-slot,hdr=%d) %ux%u->%ux%u pq=%u preset=%u",
              hdr_fp16 ? 1 : 0, rw, rh, dw, dh, S.cur_pq, S.cur_preset);
    hlog("%s", shm->last_msg);
    return true;
}

static void host_sync_after_submit(HostState &S, uint32_t sync_mode) {
    if (sync_mode == 1 && S.q_event) {
        S.ctx->End(S.q_event);
        S.ctx->Flush();
        while (S.ctx->GetData(S.q_event, nullptr, 0, 0) == S_FALSE)
            YieldProcessor();
    } else {
        S.ctx->Flush();
    }
}

static void host_run_dlss_frame(HostState &S, sm5_dlss_ipc_shm_t *shm) {
    if (!S.pipeline_ready || !S.ngx_dlss || !S.ngx_params) {
        shm->status = -10;
        return;
    }

    int64_t t0 = qpc_now();
    uint32_t s = shm->slot % SM5_DLSS_RING_SLOTS;
    bool do_ts = ((shm->frame_flags & SM5_DLSS_FF_PROFILE) != 0u &&
                  shm->sync_mode == 1u && S.q_disjoint != nullptr);

    float reproj[16], sky[16];
    if ((shm->frame_flags & (SM5_DLSS_FF_RESET | SM5_DLSS_FF_MV_ZERO)) != 0u) {
        mat4f_set_identity(reproj);
        mat4f_set_identity(sky);
    } else {
        compute_reproj_matrices(shm->cur_view, shm->cur_proj, shm->cur_vp,
                                shm->prev_view, shm->prev_proj, shm->prev_vp,
                                reproj, sky);
    }

    if (do_ts) {
        S.ctx->Begin(S.q_disjoint);
        S.ctx->End(S.q_ts0);
    }

    bool use_mv_dyn = ((shm->frame_flags & SM5_DLSS_FF_MV_DYN_OK) != 0u && S.srv_mv_dyn[s] != nullptr);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(S.ctx->Map(S.cb_m0, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        struct M0CB {
            float reproj[16];
            float sky[16];
            float rsize[2];
            float inv_rsize[2];
            uint32_t w, h, flags, pad;
        };
        M0CB *cb = (M0CB *)m.pData;
        memcpy(cb->reproj, reproj, 64);
        memcpy(cb->sky, sky, 64);
        cb->rsize[0]     = (float)S.cur_rw;
        cb->rsize[1]     = (float)S.cur_rh;
        cb->inv_rsize[0] = 1.0f / (float)S.cur_rw;
        cb->inv_rsize[1] = 1.0f / (float)S.cur_rh;
        cb->w            = S.cur_rw;
        cb->h            = S.cur_rh;
        cb->flags        = (shm->frame_flags & 0x0Fu) | (use_mv_dyn ? SM5_DLSS_FF_MV_DYN_OK : 0u);
        cb->pad          = 0;
        S.ctx->Unmap(S.cb_m0, 0);
    }

    ID3D11UnorderedAccessView *uavs2[2] = { S.uav_mv_full, S.uav_depth_f32 };
    S.ctx->CSSetConstantBuffers(0, 1, &S.cb_m0);
    S.ctx->CSSetUnorderedAccessViews(0, 2, uavs2, nullptr);
    if (use_mv_dyn) {
        ID3D11ShaderResourceView *srvs_m0[2] = { S.srv_depth[s], S.srv_mv_dyn[s] };
        S.ctx->CSSetShader(S.cs_m0_mv, nullptr, 0);
        S.ctx->CSSetShaderResources(0, 2, srvs_m0);
    } else {
        S.ctx->CSSetShader(S.cs_m0_only, nullptr, 0);
        S.ctx->CSSetShaderResources(0, 1, &S.srv_depth[s]);
    }
    S.ctx->Dispatch((S.cur_rw + 15) / 16, (S.cur_rh + 7) / 8, 1);

    ID3D11ShaderResourceView  *ns3[3] = { nullptr, nullptr, nullptr };
    ID3D11UnorderedAccessView *nu2[2] = { nullptr, nullptr };
    S.ctx->CSSetShaderResources(0, use_mv_dyn ? 2 : 1, ns3);
    S.ctx->CSSetUnorderedAccessViews(0, 2, nu2, nullptr);

    if (do_ts) S.ctx->End(S.q_ts1);

    bool dbg_mv  = (shm->frame_flags & SM5_DLSS_FF_DBG_MV) != 0u;
    bool dbg_dep = (shm->frame_flags & SM5_DLSS_FF_DBG_DEPTH) != 0u;
    bool dbg_m1  = (shm->frame_flags & SM5_DLSS_FF_DBG_M1) != 0u;
    if (dbg_mv || dbg_dep || dbg_m1) {
        if (SUCCEEDED(S.ctx->Map(S.cb_dbg, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            uint32_t *u = (uint32_t *)m.pData;
            u[0] = S.cur_dw; u[1] = S.cur_dh;
            u[2] = S.cur_rw; u[3] = S.cur_rh;
            u[4] = dbg_m1 ? 3u : (dbg_dep ? 2u : 1u);
            u[5] = use_mv_dyn ? 1u : 0u;
            u[6] = 0u; u[7] = 0u;
            S.ctx->Unmap(S.cb_dbg, 0);
        }
        ID3D11ShaderResourceView *srvs[3] = { S.srv_mv_full, S.srv_depth_f32, use_mv_dyn ? S.srv_mv_dyn[s] : nullptr };
        S.ctx->CSSetShader(S.cs_dbg_mv, nullptr, 0);
        S.ctx->CSSetConstantBuffers(0, 1, &S.cb_dbg);
        S.ctx->CSSetShaderResources(0, 3, srvs);
        S.ctx->CSSetUnorderedAccessViews(0, 1, &S.uav_out[s], nullptr);
        S.ctx->Dispatch((S.cur_dw + 7) / 8, (S.cur_dh + 7) / 8, 1);
        S.ctx->CSSetShaderResources(0, 3, ns3);
        S.ctx->CSSetUnorderedAccessViews(0, 1, nu2, nullptr);
        shm->ngx_eval_result = NVSDK_NGX_Result_Success;
    } else {
        S.ngx_params->Set(NGX_PARAM_COLOR,      (ID3D11Resource *)S.t_color[s]);
        S.ngx_params->Set(NGX_PARAM_OUTPUT,     (ID3D11Resource *)S.t_out[s]);
        S.ngx_params->Set(NGX_PARAM_JITTER_X,   shm->jitter_x);
        S.ngx_params->Set(NGX_PARAM_JITTER_Y,   shm->jitter_y);
        S.ngx_params->Set(NGX_PARAM_MV_SCALE_X, shm->mv_scale_x);
        S.ngx_params->Set(NGX_PARAM_MV_SCALE_Y, shm->mv_scale_y);
        S.ngx_params->Set(NGX_PARAM_RESET,      (shm->frame_flags & SM5_DLSS_FF_RESET) ? 1 : 0);

        NVSDK_NGX_Result re = S.ngx.EvaluateFeature(S.ctx, S.ngx_dlss, S.ngx_params, nullptr);
        shm->ngx_eval_result = re;
        if (NVSDK_NGX_FAILED(re))
            shm->status = (int32_t)re;
    }

    if (do_ts) {
        S.ctx->End(S.q_ts2);
        S.ctx->End(S.q_disjoint);
    }

    host_sync_after_submit(S, shm->sync_mode);
    shm->host_total_us = (uint32_t)((qpc_now() - t0) * g_qpc_to_us);

    if (do_ts) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        while (S.ctx->GetData(S.q_disjoint, &dj, sizeof(dj), 0) == S_FALSE) YieldProcessor();
        UINT64 ts0 = 0, ts1 = 0, ts2 = 0;
        if (!dj.Disjoint && dj.Frequency > 0) {
            S.ctx->GetData(S.q_ts0, &ts0, sizeof(ts0), 0);
            S.ctx->GetData(S.q_ts1, &ts1, sizeof(ts1), 0);
            S.ctx->GetData(S.q_ts2, &ts2, sizeof(ts2), 0);
            shm->host_cs_gpu_us  = (uint32_t)((double)(ts1 - ts0) * 1e6 / (double)dj.Frequency);
            shm->host_ngx_gpu_us = (uint32_t)((double)(ts2 - ts1) * 1e6 / (double)dj.Frequency);
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Standalone Self-Test (--selftest)                                          */
/* -------------------------------------------------------------------------- */

static int run_selftest_case(HostState &S, const char *label, UINT rw, UINT rh, UINT dw, UINT dh,
                             uint32_t pq, uint32_t preset, bool hdr_fp16) {
    sm5_dlss_ipc_shm_t shm{};
    shm.render_w     = rw; shm.render_h  = rh;
    shm.display_w    = dw; shm.display_h = dh;
    shm.perf_quality = pq;
    shm.preset       = preset;
    shm.create_flags = SM5_DLSS_CREATE_MV_DYN | (hdr_fp16 ? SM5_DLSS_CREATE_HDR_FP16 : 0u);
    if (!host_setup_pipeline(S, &shm)) {
        printf("[selftest] FAIL setup (%s): %s\n", label, shm.last_msg);
        return 2;
    }
    mat4f_set_identity(shm.cur_view); mat4f_set_identity(shm.cur_proj); mat4f_set_identity(shm.cur_vp);
    mat4f_set_identity(shm.prev_view); mat4f_set_identity(shm.prev_proj); mat4f_set_identity(shm.prev_vp);
    shm.sync_mode  = 1;
    shm.mv_scale_x = 1.0f; shm.mv_scale_y = 1.0f;

    uint64_t sum_wall = 0, sum_cs = 0, sum_ngx = 0;
    const int WARM = 5, RUN = 20;
    for (int f = 0; f < WARM + RUN; ++f) {
        shm.frame_index = (uint32_t)f;
        shm.slot        = (uint32_t)(f & 1);
        shm.frame_flags = SM5_DLSS_FF_DEPTH_OK | SM5_DLSS_FF_MV_DYN_OK | SM5_DLSS_FF_PROFILE |
                          (f == 0 ? SM5_DLSS_FF_RESET : 0u);
        host_run_dlss_frame(S, &shm);
        if (shm.status != 0) {
            printf("[selftest] FAIL frame %d (%s) status=0x%08X\n", f, label, (unsigned)shm.status);
            return 3;
        }
        if (f >= WARM) {
            sum_wall += shm.host_total_us;
            sum_cs   += shm.host_cs_gpu_us;
            sum_ngx  += shm.host_ngx_gpu_us;
        }
    }
    printf("[selftest] PASS %s | %s (%ux%u->%ux%u pq=%u, 2-slot): host_wall=%.3f ms | cs_gpu=%.3f ms | ngx_gpu=%.3f ms\n",
           S.adapter_name, label, rw, rh, dw, dh, pq,
           (double)sum_wall / (RUN * 1000.0),
           (double)sum_cs   / (RUN * 1000.0),
           (double)sum_ngx  / (RUN * 1000.0));
    return 0;
}

static int run_selftest(HostState &S) {
    char err[256] = {0};
    if (!host_init_device(S, false, 0, 0, err, sizeof(err))) {
        printf("[selftest] FAIL init: %s\n", err);
        return 1;
    }
    int rc = run_selftest_case(S, "4K DLAA E SDR", 3840, 2160, 3840, 2160, SM5_DLSS_PQ_DLAA, NVSDK_NGX_DLSS_Hint_Render_Preset_E, false);
    if (rc != 0) return rc;
    rc = run_selftest_case(S, "4K DLAA E HDR-FP16", 3840, 2160, 3840, 2160, SM5_DLSS_PQ_DLAA, NVSDK_NGX_DLSS_Hint_Render_Preset_E, true);
    if (rc != 0) return rc;
    rc = run_selftest_case(S, "4K Quality E HDR-FP16", 2560, 1440, 3840, 2160, SM5_DLSS_PQ_MAX_QUALITY, NVSDK_NGX_DLSS_Hint_Render_Preset_E, true);
    return rc;
}

/* -------------------------------------------------------------------------- */
/* Entry Point                                                                */
/* -------------------------------------------------------------------------- */

int main(int argc, char **argv) {
    timeBeginPeriod(1);
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    typedef HANDLE (WINAPI *PFN_AvSetMmThreadCharacteristicsW)(LPCWSTR, LPDWORD);
    typedef BOOL   (WINAPI *PFN_AvRevertMmThreadCharacteristics)(HANDLE);
    HMODULE hAvrt = LoadLibraryW(L"avrt.dll");
    PFN_AvRevertMmThreadCharacteristics pfnAvRevert = nullptr;
    HANDLE hMmcss = nullptr;
    if (hAvrt) {
        auto pfnAvSet = (PFN_AvSetMmThreadCharacteristicsW)GetProcAddress(hAvrt, "AvSetMmThreadCharacteristicsW");
        pfnAvRevert   = (PFN_AvRevertMmThreadCharacteristics)GetProcAddress(hAvrt, "AvRevertMmThreadCharacteristics");
        if (pfnAvSet) {
            DWORD taskIdx = 0;
            hMmcss = pfnAvSet(L"Games", &taskIdx);
        }
    }

    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    g_qpc_to_us = 1e6 / (double)freq.QuadPart;

    HostState S;
    wchar_t exePath[MAX_PATH] = {0};
    GetModuleFileNameW(NULL, exePath, MAX_PATH);
    S.exe_dir = exePath;
    size_t sl = S.exe_dir.find_last_of(L"\\/");
    if (sl != std::wstring::npos) S.exe_dir.resize(sl);

    uint32_t parent_pid = 0;
    bool selftest = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--selftest") == 0) {
            selftest = true;
        } else if (strcmp(argv[i], "--pid") == 0 && i + 1 < argc) {
            parent_pid = (uint32_t)strtoul(argv[++i], nullptr, 10);
        }
    }

    if (selftest) {
        int rc = run_selftest(S);
        host_shutdown(S);
        if (hMmcss && pfnAvRevert) pfnAvRevert(hMmcss);
        if (hAvrt) FreeLibrary(hAvrt);
        timeEndPeriod(1);
        return rc;
    }

    std::wstring logsDir = S.exe_dir + L"\\logs";
    CreateDirectoryW(logsDir.c_str(), nullptr);
    std::wstring logPath = logsDir + L"\\sm5dlss_host64.log";
    g_log = _wfopen(logPath.c_str(), L"w");

    hlog("---- sm5dlss_host64 started (pid=%lu parent_pid=%u) ----",
         (unsigned long)GetCurrentProcessId(), parent_pid);

    if (parent_pid == 0) {
        hlog("FATAL: missing --pid <game_pid>");
        if (g_log) fclose(g_log);
        if (hMmcss && pfnAvRevert) pfnAvRevert(hMmcss);
        if (hAvrt) FreeLibrary(hAvrt);
        timeEndPeriod(1);
        return 1;
    }

    wchar_t shmName[128], reqName[128], doneName[128];
    _snwprintf(shmName,  127, L"Local\\SM5_DLSS_SHM_%u",  parent_pid);
    _snwprintf(reqName,  127, L"Local\\SM5_DLSS_REQ_%u",  parent_pid);
    _snwprintf(doneName, 127, L"Local\\SM5_DLSS_DONE_%u", parent_pid);

    HANDLE hMap  = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, shmName);
    HANDLE hReq  = OpenEventW(SYNCHRONIZE, FALSE, reqName);
    HANDLE hDone = OpenEventW(EVENT_MODIFY_STATE, FALSE, doneName);
    if (!hMap || !hReq || !hDone) {
        hlog("FATAL: IPC open failed (gle=%lu)", (unsigned long)GetLastError());
        if (hDone) CloseHandle(hDone);
        if (hReq)  CloseHandle(hReq);
        if (hMap)  CloseHandle(hMap);
        if (g_log) fclose(g_log);
        if (hMmcss && pfnAvRevert) pfnAvRevert(hMmcss);
        if (hAvrt) FreeLibrary(hAvrt);
        timeEndPeriod(1);
        return 2;
    }

    sm5_dlss_ipc_shm_t *shm = (sm5_dlss_ipc_shm_t *)MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS,
                                                                  0, 0, sizeof(sm5_dlss_ipc_shm_t));
    if (!shm || shm->magic != SM5_DLSS_IPC_MAGIC || shm->version != SM5_DLSS_IPC_VERSION) {
        hlog("FATAL: Invalid IPC shared memory (magic=0x%08X ver=%u)",
             shm ? shm->magic : 0u, shm ? shm->version : 0u);
        if (shm) UnmapViewOfFile(shm);
        CloseHandle(hDone); CloseHandle(hReq); CloseHandle(hMap);
        if (g_log) fclose(g_log);
        if (hMmcss && pfnAvRevert) pfnAvRevert(hMmcss);
        if (hAvrt) FreeLibrary(hAvrt);
        timeEndPeriod(1);
        return 3;
    }

    HANDLE hParent = OpenProcess(SYNCHRONIZE, FALSE, parent_pid);
    HANDLE waitHandles[2] = { hReq, hParent };
    DWORD nWait = hParent ? 2 : 1;

    hlog("IPC attached cleanly (parent_watch=%s)", hParent ? "ON" : "OFF");

    bool running = true;
    while (running) {
        DWORD w = WaitForMultipleObjects(nWait, waitHandles, FALSE, INFINITE);
        if (w != WAIT_OBJECT_0) {
            hlog("Parent process exited (wait=%lu) -> shutting down cleanly", (unsigned long)w);
            break;
        }

        shm->status = 0;
        switch (shm->cmd) {
            case SM5_DLSS_CMD_INIT_DEVICE: {
                char err[256] = {0};
                bool ok = host_init_device(S, true, shm->luid_low, shm->luid_high, err, sizeof(err));
                shm->status           = ok ? 0 : -1;
                shm->ngx_available    = S.ngx_available;
                shm->ngx_init_result  = S.ngx_init_res;
                shm->host_ready_flags = ok ? 3u : 0u;
                strncpy(shm->adapter_name, S.adapter_name, sizeof(shm->adapter_name) - 1);
                if (!ok) strncpy(shm->last_msg, err, sizeof(shm->last_msg) - 1);
                break;
            }
            case SM5_DLSS_CMD_SETUP_PIPELINE: {
                bool ok = host_setup_pipeline(S, shm);
                shm->status = ok ? 0 : -2;
                if (!ok) shm->host_ready_flags &= ~4u;
                break;
            }
            case SM5_DLSS_CMD_RELEASE_PIPELINE: {
                host_release_pipeline(S);
                for (uint32_t s = 0; s < SM5_DLSS_RING_SLOTS; ++s)
                    shm->h_color[s] = shm->h_depth[s] = shm->h_out[s] = shm->h_mv_dyn[s] = 0;
                shm->host_ready_flags &= ~4u;
                hlog("Pipeline released by client request");
                break;
            }
            case SM5_DLSS_CMD_RUN_FRAME: {
                host_run_dlss_frame(S, shm);
                break;
            }
            case SM5_DLSS_CMD_SHUTDOWN: {
                hlog("Shutdown requested by client");
                running = false;
                break;
            }
            default: {
                shm->status = -99;
                break;
            }
        }

        SetEvent(hDone);
    }

    host_shutdown(S);
    if (hParent) CloseHandle(hParent);
    UnmapViewOfFile(shm);
    CloseHandle(hDone);
    CloseHandle(hReq);
    CloseHandle(hMap);
    hlog("---- sm5dlss_host64 exited cleanly (mmcss=%d) ----", hMmcss ? 1 : 0);
    if (g_log) fclose(g_log);
    if (hMmcss && pfnAvRevert) pfnAvRevert(hMmcss);
    if (hAvrt) FreeLibrary(hAvrt);
    timeEndPeriod(1);
    return 0;
}
