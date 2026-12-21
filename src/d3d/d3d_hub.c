/* ============================================================================
 * d3d_hub.c - Unified D3D9 Vtable, Shader, Pair Resolver, Lifecycle & Present Hub
 *
 * All game addresses come exclusively from g_va.d3d.* (zero hardcoded VAs).
 * All patches go through core/sm5_hook (masked verification + overlap guard).
 * Shared shader bytecode length / CRC32 / CTAB lookup reuse core/sm5_crc32.
 *
 * XMM liveness audit (IDA read-only):
 *   - 0x625B1E (call 0x629830), 0x6257F4 (call 0x625500), 0x62630B (epilogue),
 *     0x423480 (RTChain_ReleaseSurfaces), 0x687CB5 (call 0x628460):
 *     0 live XMM registers locally or in callers -> 0 runtime XMM save overhead.
 * ============================================================================ */
#include "d3d_hub.h"
#include "sm5_log.h"
#include "sm5_diag.h"
#include "sm5_hook.h"
#include "sm5_crc32.h"
#include "sm5_va.h"
#include "sm5_offsets.h"
#include <string.h>

#define D3D_HUB_MAX_LC_SUBS        16
#define D3D_HUB_MAX_PRESENT_SUBS    8
#define D3D_HUB_MAX_SHADER_SUBS     8
#define D3D_HUB_MAX_PAIR_RESOLVERS  4
#define D3D_HUB_HW_SH_UNKNOWN      ((void *)(uintptr_t)1u)

/* Expected bytes for verified non-call detour sites (cross-EXE invariant) */
static const uint8_t k_exp_post_reset[6] = { 0x5F, 0x5E, 0x5D, 0xB0, 0x01, 0x5B };
static const uint8_t k_exp_rt_release[7] = { 0x8B, 0x4F, 0x18, 0x55, 0x83, 0xCD, 0xFF };

/* ---- Internal State ---- */
static int g_hub_active = 0;

static d3d_hub_lifecycle_t    g_lc_subs[D3D_HUB_MAX_LC_SUBS];
static volatile int           g_lc_sub_count = 0;

static d3d_hub_present_sub_t  g_pres_subs[D3D_HUB_MAX_PRESENT_SUBS];
static volatile int           g_pres_sub_count __attribute__((used)) = 0;
static volatile int           g_has_pre_pres   = 0;
static volatile int           g_has_post_pres  = 0;

static d3d_hub_shader_sub_t   g_sh_subs[D3D_HUB_MAX_SHADER_SUBS];
static volatile int           g_sh_sub_count    = 0;
static volatile int           g_has_set_vs_subs = 0;
static volatile int           g_has_set_ps_subs = 0;

static volatile uint32_t      g_want_slots    = 0u;
static volatile uint32_t      g_patched_slots = 0u;

static d3d_hub_orig_t         g_orig;
static void                  *volatile g_rawdev = NULL;
static void                 **volatile g_vt     = NULL;

static const d3d_hub_tracker_t *volatile g_active_tracker = NULL;

static d3d_hub_pair_resolver_t  g_pair_resolvers[D3D_HUB_MAX_PAIR_RESOLVERS];
static volatile int             g_pr_count      = 0;
static volatile int             g_pr_tex_count  = 0;
static void                    *g_hub_game_vs   = NULL;
static void                    *g_hub_game_ps   = NULL;
static void                    *g_hub_hw_vs     = D3D_HUB_HW_SH_UNKNOWN;
static void                    *g_hub_hw_ps     = D3D_HUB_HW_SH_UNKNOWN;
static int                      g_hub_active_pr = -1;

/* Diagnostic counters */
static uint32_t g_stat_dev_created  = 0u;
static uint32_t g_stat_pre_reset    = 0u;
static uint32_t g_stat_post_reset   = 0u;
static uint32_t g_stat_dev_shutdown = 0u;
static uint32_t g_stat_rt_release   = 0u;
static uint32_t g_stat_vs_created   = 0u;
static uint32_t g_stat_ps_created   = 0u;

/* Runtime targets used by asm stubs (bound dynamically from g_va.d3d) */
static uintptr_t g_hub_fn_init_cached    __attribute__((used)) = 0u;
static uintptr_t g_hub_fn_rel_objs       __attribute__((used)) = 0u;
static uintptr_t g_hub_orig_present_call __attribute__((used)) = 0u;
static void     *g_hub_tramp_post_reset  __attribute__((used)) = NULL;
static void     *g_hub_tramp_rt_release  __attribute__((used)) = NULL;

/* ---- Shader Pair Resolver Sync ---- */
static HRESULT hub_sync_shader_pair(void *dev)
{
    void *want_vs = g_hub_game_vs;
    void *want_ps = g_hub_game_ps;
    int   claimed = -1;
    int   n_pr    = g_pr_count;
    int   i;
    HRESULT hr;

    for (i = 0; i < n_pr; i++) {
        if (g_pair_resolvers[i].resolve_pair &&
            g_pair_resolvers[i].resolve_pair(dev, g_hub_game_vs, g_hub_game_ps,
                                             &want_vs, &want_ps)) {
            claimed = i;
            break;
        }
    }
    if (claimed < 0) {
        want_vs = g_hub_game_vs;
        want_ps = g_hub_game_ps;
    }

    if (want_vs != g_hub_hw_vs) {
        hr = g_orig.SetVS(dev, want_vs);
        if (hr != 0)
            return hr;
        g_hub_hw_vs = want_vs;
    }
    if (want_ps != g_hub_hw_ps) {
        hr = g_orig.SetPS(dev, want_ps);
        if (hr != 0)
            return hr;
        g_hub_hw_ps = want_ps;
    }

    if (g_hub_active_pr >= 0 && g_hub_active_pr != claimed) {
        if (g_pair_resolvers[g_hub_active_pr].on_pair_unbound)
            g_pair_resolvers[g_hub_active_pr].on_pair_unbound(dev);
    }
    g_hub_active_pr = claimed;
    if (claimed >= 0 && g_pair_resolvers[claimed].on_pair_bound)
        g_pair_resolvers[claimed].on_pair_bound(dev, g_hub_game_vs, g_hub_game_ps);

    return 0;
}

/* ---- Unified IDirect3DDevice9 Vtable Hook Trampolines ---- */

static HRESULT __attribute__((stdcall, force_align_arg_pointer))
hub_hk_SetRT(void *dev, DWORD idx, void *surf)
{
    const d3d_hub_tracker_t *t = g_active_tracker;
    if (SM5_UNLIKELY(t != NULL && t->hk_SetRT != NULL))
        return t->hk_SetRT(dev, idx, surf);
    return g_orig.SetRT(dev, idx, surf);
}

static HRESULT __attribute__((stdcall, force_align_arg_pointer))
hub_hk_SetRS(void *dev, DWORD rs, DWORD val)
{
    const d3d_hub_tracker_t *t = g_active_tracker;
    if (SM5_UNLIKELY(t != NULL && t->hk_SetRS != NULL))
        return t->hk_SetRS(dev, rs, val);
    return g_orig.SetRS(dev, rs, val);
}

static HRESULT __attribute__((stdcall, force_align_arg_pointer))
hub_hk_SetTex(void *dev, DWORD stage, void *tex)
{
    if (SM5_UNLIKELY(tex != NULL && g_d3d_ex_mtex_uninit > 0))
        d3d_ex_ensure_tex_initialized(dev, tex);
    const d3d_hub_tracker_t *t = g_active_tracker;
    HRESULT hr = SM5_UNLIKELY(t != NULL && t->hk_SetTex != NULL)
               ? t->hk_SetTex(dev, stage, tex)
               : g_orig.SetTex(dev, stage, tex);
    if (SM5_UNLIKELY(stage <= 2u && g_pr_tex_count > 0 && hr == 0)) {
        int n_pr = g_pr_count;
        int i;
        for (i = 0; i < n_pr; i++) {
            if (g_pair_resolvers[i].on_set_tex)
                g_pair_resolvers[i].on_set_tex(dev, stage, tex);
        }
    }
    return hr;
}

static HRESULT __attribute__((stdcall, force_align_arg_pointer))
hub_hk_SetSS(void *dev, DWORD stage, DWORD type, DWORD val)
{
    const d3d_hub_tracker_t *t = g_active_tracker;
    if (SM5_UNLIKELY(t != NULL && t->hk_SetSS != NULL))
        return t->hk_SetSS(dev, stage, type, val);
    return g_orig.SetSS(dev, stage, type, val);
}

static HRESULT __attribute__((stdcall, force_align_arg_pointer))
hub_hk_DrawPrim(void *dev, DWORD pt, UINT sv, UINT pc)
{
    const d3d_hub_tracker_t *t = g_active_tracker;
    if (SM5_UNLIKELY(t != NULL && t->hk_DrawPrim != NULL))
        return t->hk_DrawPrim(dev, pt, sv, pc);
    return g_orig.DrawPrim(dev, pt, sv, pc);
}

static HRESULT __attribute__((stdcall, force_align_arg_pointer))
hub_hk_DrawIP(void *dev, DWORD pt, INT bvi, UINT mvi, UINT nv, UINT si, UINT pc)
{
    const d3d_hub_tracker_t *t = g_active_tracker;
    if (SM5_UNLIKELY(t != NULL && t->hk_DrawIP != NULL))
        return t->hk_DrawIP(dev, pt, bvi, mvi, nv, si, pc);
    return g_orig.DrawIP(dev, pt, bvi, mvi, nv, si, pc);
}

static HRESULT __attribute__((stdcall, force_align_arg_pointer))
hub_hk_SetVDecl(void *dev, void *decl)
{
    const d3d_hub_tracker_t *t = g_active_tracker;
    if (SM5_UNLIKELY(t != NULL && t->hk_SetVDecl != NULL))
        return t->hk_SetVDecl(dev, decl);
    return g_orig.SetVDecl(dev, decl);
}

static HRESULT __attribute__((stdcall, force_align_arg_pointer))
hub_hk_CreateVS(void *dev, const DWORD *pFunc, void **ppShader)
{
    const DWORD *use_fn = pFunc;
    uint32_t len = 0u, crc = 0u;
    int sub_tags[D3D_HUB_MAX_SHADER_SUBS];
    int n_subs = g_sh_sub_count;
    int i;
    HRESULT hr;

    for (i = 0; i < n_subs; i++)
        sub_tags[i] = -1;

    if (pFunc && n_subs > 0) {
        len = sm5_shader_bytecode_len_typed((const uint32_t *)pFunc, 0xFFFE0000u, 8192u);
        if (len > 0u) {
            crc = sm5_crc32(pFunc, (size_t)len);
            for (i = 0; i < n_subs; i++) {
                if (g_sh_subs[i].intercept_vs) {
                    int tag = 0;
                    const DWORD *rep = g_sh_subs[i].intercept_vs((DWORD)crc, pFunc, (DWORD)len, &tag);
                    if (rep) {
                        use_fn = rep;
                        sub_tags[i] = tag;
                        break;
                    }
                }
            }
        }
    }

    hr = g_orig.CreateVS(dev, use_fn, ppShader);
    if (hr == 0 && ppShader && *ppShader) {
        g_stat_vs_created++;
        for (i = 0; i < n_subs; i++) {
            if (g_sh_subs[i].on_vs_created)
                g_sh_subs[i].on_vs_created(*ppShader, (DWORD)crc, pFunc, (DWORD)len, sub_tags[i]);
        }
    }
    return hr;
}

static HRESULT __attribute__((stdcall, force_align_arg_pointer))
hub_hk_SetVS(void *dev, void *pShader)
{
    HRESULT hr;
    if (g_pr_count > 0) {
        g_hub_game_vs = pShader;
        hr = hub_sync_shader_pair(dev);
    } else {
        hr = g_orig.SetVS(dev, pShader);
    }
    if (SM5_LIKELY(hr == 0)) {
        const d3d_hub_tracker_t *t = g_active_tracker;
        if (g_has_set_vs_subs) {
            int n_subs = g_sh_sub_count;
            int i;
            for (i = 0; i < n_subs; i++) {
                if (g_sh_subs[i].on_set_vs)
                    g_sh_subs[i].on_set_vs(dev, pShader);
            }
        }
        if (SM5_UNLIKELY(t != NULL && t->on_set_vs != NULL))
            t->on_set_vs(dev, pShader);
    }
    return hr;
}

static HRESULT __attribute__((stdcall, force_align_arg_pointer))
hub_hk_SetVSCF(void *dev, UINT start, const float *data, UINT cnt)
{
    const d3d_hub_tracker_t *t = g_active_tracker;
    if (SM5_UNLIKELY(t != NULL && t->hk_SetVSCF != NULL))
        return t->hk_SetVSCF(dev, start, data, cnt);
    return g_orig.SetVSCF(dev, start, data, cnt);
}

static HRESULT __attribute__((stdcall, force_align_arg_pointer))
hub_hk_SetVSCB(void *dev, UINT start, const BOOL *data, UINT cnt)
{
    const d3d_hub_tracker_t *t = g_active_tracker;
    if (SM5_UNLIKELY(t != NULL && t->hk_SetVSCB != NULL))
        return t->hk_SetVSCB(dev, start, data, cnt);
    return g_orig.SetVSCB(dev, start, data, cnt);
}

static HRESULT __attribute__((stdcall, force_align_arg_pointer))
hub_hk_SetStream(void *dev, UINT sn, void *vb, UINT off, UINT stride)
{
    const d3d_hub_tracker_t *t = g_active_tracker;
    if (SM5_UNLIKELY(t != NULL && t->hk_SetStream != NULL))
        return t->hk_SetStream(dev, sn, vb, off, stride);
    return g_orig.SetStream(dev, sn, vb, off, stride);
}

static HRESULT __attribute__((stdcall, force_align_arg_pointer))
hub_hk_SetIdx(void *dev, void *ib)
{
    const d3d_hub_tracker_t *t = g_active_tracker;
    if (SM5_UNLIKELY(t != NULL && t->hk_SetIdx != NULL))
        return t->hk_SetIdx(dev, ib);
    return g_orig.SetIdx(dev, ib);
}

static HRESULT __attribute__((stdcall, force_align_arg_pointer))
hub_hk_CreatePS(void *dev, const DWORD *pFunc, void **ppShader)
{
    const DWORD *use_fn = pFunc;
    uint32_t len = 0u, crc = 0u;
    int sub_tags[D3D_HUB_MAX_SHADER_SUBS];
    int n_subs = g_sh_sub_count;
    int i;
    HRESULT hr;

    for (i = 0; i < n_subs; i++)
        sub_tags[i] = -1;

    if (pFunc && n_subs > 0) {
        len = sm5_shader_bytecode_len_typed((const uint32_t *)pFunc, 0xFFFF0000u, 8192u);
        if (len > 0u) {
            crc = sm5_crc32(pFunc, (size_t)len);
            for (i = 0; i < n_subs; i++) {
                if (g_sh_subs[i].intercept_ps) {
                    int tag = 0;
                    const DWORD *rep = g_sh_subs[i].intercept_ps((DWORD)crc, pFunc, (DWORD)len, &tag);
                    if (rep) {
                        use_fn = rep;
                        sub_tags[i] = tag;
                        break;
                    }
                }
            }
        }
    }

    hr = g_orig.CreatePS(dev, use_fn, ppShader);
    if (hr == 0 && ppShader && *ppShader) {
        g_stat_ps_created++;
        for (i = 0; i < n_subs; i++) {
            if (g_sh_subs[i].on_ps_created)
                g_sh_subs[i].on_ps_created(*ppShader, (DWORD)crc, pFunc, (DWORD)len, sub_tags[i]);
        }
    }
    return hr;
}

static HRESULT __attribute__((stdcall, force_align_arg_pointer))
hub_hk_SetPS(void *dev, void *pShader)
{
    HRESULT hr;
    if (g_pr_count > 0) {
        g_hub_game_ps = pShader;
        hr = hub_sync_shader_pair(dev);
    } else {
        hr = g_orig.SetPS(dev, pShader);
    }
    if (SM5_LIKELY(hr == 0)) {
        const d3d_hub_tracker_t *t = g_active_tracker;
        if (g_has_set_ps_subs) {
            int n_subs = g_sh_sub_count;
            int i;
            for (i = 0; i < n_subs; i++) {
                if (g_sh_subs[i].on_set_ps)
                    g_sh_subs[i].on_set_ps(dev, pShader);
            }
        }
        if (SM5_UNLIKELY(t != NULL && t->on_set_ps != NULL))
            t->on_set_ps(dev, pShader);
    }
    return hr;
}

static HRESULT __attribute__((stdcall, force_align_arg_pointer))
hub_hk_SetPSCF(void *dev, UINT start, const float *data, UINT cnt)
{
    const d3d_hub_tracker_t *t = g_active_tracker;
    if (SM5_UNLIKELY(t != NULL && t->hk_SetPSCF != NULL))
        return t->hk_SetPSCF(dev, start, data, cnt);
    return g_orig.SetPSCF(dev, start, data, cnt);
}

/* ---- Vtable Installation (Demand-Driven, Single Layer) ---- */

int d3d_hub_ensure_device(void *rawdev)
{
    void **vt;
    uint32_t need;
    DWORD oldp = 0;

    if (!sm5_is_valid_ptr(rawdev))
        return 0;

    /* Lockless fast path: same device/vtable and all requested slots already patched */
    if (SM5_LIKELY(rawdev == g_rawdev && g_vt != NULL &&
                   *(void ***)rawdev == g_vt &&
                   (g_want_slots & ~g_patched_slots) == 0u)) {
        return 1;
    }

    if (!sm5_is_readable(rawdev, sizeof(void *)))
        return 0;
    vt = *(void ***)rawdev;
    if (!sm5_is_readable(vt, sizeof(void *) * (D3D_VT_GET_PSCF + 1u)))
        return 0;

    /* Serialize vtable inspection & VirtualProtect with d3d_ex.c (same 4KB page) */
    d3d_ex_vtable_lock();

    g_rawdev = rawdev;

    if (vt != g_vt) {
        /* Fresh vtable: capture true raw d3d9.dll originals BEFORE patching any slot
         * (defensive self-capture guard in case a 3rd-party overlay clones our vtable). */
        g_orig.StretchRect = (d3d_pfn_stretch_rect_t)vt[D3D_VT_STRETCH_RECT];
        if (vt[D3D_VT_SET_RT]      != (void *)hub_hk_SetRT)    g_orig.SetRT      = (d3d_pfn_set_rt_t)vt[D3D_VT_SET_RT];
        g_orig.GetRT       = (d3d_pfn_get_rt_t)vt[D3D_VT_GET_RT];
        g_orig.SetDS       = (d3d_pfn_set_ds_t)vt[D3D_VT_SET_DS];
        g_orig.GetDS       = (d3d_pfn_get_ds_t)vt[D3D_VT_GET_DS];
        g_orig.BeginScene  = (d3d_pfn_begin_scene_t)vt[D3D_VT_BEGIN_SCENE];
        g_orig.EndScene    = (d3d_pfn_end_scene_t)vt[D3D_VT_END_SCENE];
        g_orig.Clear       = (d3d_pfn_clear_t)vt[D3D_VT_CLEAR];
        g_orig.SetViewport = (d3d_pfn_set_vp_t)vt[D3D_VT_SET_VIEWPORT];
        g_orig.GetViewport = (d3d_pfn_get_vp_t)vt[D3D_VT_GET_VIEWPORT];
        if (vt[D3D_VT_SET_RS]      != (void *)hub_hk_SetRS)    g_orig.SetRS      = (d3d_pfn_set_rs_t)vt[D3D_VT_SET_RS];
        g_orig.GetRS       = (d3d_pfn_get_rs_t)vt[D3D_VT_GET_RS];
        g_orig.GetTex      = (d3d_pfn_get_tex_t)vt[D3D_VT_GET_TEX];
        if (vt[D3D_VT_SET_TEX]     != (void *)hub_hk_SetTex)   g_orig.SetTex     = (d3d_pfn_set_tex_t)vt[D3D_VT_SET_TEX];
        if (vt[D3D_VT_SET_SS]      != (void *)hub_hk_SetSS)    g_orig.SetSS      = (d3d_pfn_set_ss_t)vt[D3D_VT_SET_SS];
        if (vt[D3D_VT_DRAW_PRIM]   != (void *)hub_hk_DrawPrim) g_orig.DrawPrim   = (d3d_pfn_draw_prim_t)vt[D3D_VT_DRAW_PRIM];
        if (vt[D3D_VT_DRAW_IP]     != (void *)hub_hk_DrawIP)   g_orig.DrawIP     = (d3d_pfn_draw_ip_t)vt[D3D_VT_DRAW_IP];
        if (vt[D3D_VT_SET_VDECL]   != (void *)hub_hk_SetVDecl) g_orig.SetVDecl   = (d3d_pfn_set_vdecl_t)vt[D3D_VT_SET_VDECL];
        g_orig.GetVDecl    = (d3d_pfn_get_vdecl_t)vt[D3D_VT_GET_VDECL];
        if (vt[D3D_VT_CREATE_VS]   != (void *)hub_hk_CreateVS) g_orig.CreateVS   = (d3d_pfn_create_vs_t)vt[D3D_VT_CREATE_VS];
        if (vt[D3D_VT_SET_VS]      != (void *)hub_hk_SetVS)    g_orig.SetVS      = (d3d_pfn_set_vs_t)vt[D3D_VT_SET_VS];
        g_orig.GetVS       = (d3d_pfn_get_vs_t)vt[D3D_VT_GET_VS];
        if (vt[D3D_VT_SET_VSCF]    != (void *)hub_hk_SetVSCF)  g_orig.SetVSCF    = (d3d_pfn_set_vscf_t)vt[D3D_VT_SET_VSCF];
        g_orig.GetVSCF     = (d3d_pfn_get_vscf_t)vt[D3D_VT_GET_VSCF];
        if (vt[D3D_VT_SET_VSCB]    != (void *)hub_hk_SetVSCB)  g_orig.SetVSCB    = (d3d_pfn_set_vscb_t)vt[D3D_VT_SET_VSCB];
        g_orig.GetVSCB     = (d3d_pfn_get_vscb_t)vt[D3D_VT_GET_VSCB];
        if (vt[D3D_VT_SET_STREAM]  != (void *)hub_hk_SetStream)g_orig.SetStream  = (d3d_pfn_set_stream_t)vt[D3D_VT_SET_STREAM];
        g_orig.GetStream   = (d3d_pfn_get_stream_t)vt[D3D_VT_GET_STREAM];
        if (vt[D3D_VT_SET_INDICES] != (void *)hub_hk_SetIdx)   g_orig.SetIdx     = (d3d_pfn_set_idx_t)vt[D3D_VT_SET_INDICES];
        g_orig.GetIdx      = (d3d_pfn_get_idx_t)vt[D3D_VT_GET_INDICES];
        if (vt[D3D_VT_CREATE_PS]   != (void *)hub_hk_CreatePS) g_orig.CreatePS   = (d3d_pfn_create_ps_t)vt[D3D_VT_CREATE_PS];
        if (vt[D3D_VT_SET_PS]      != (void *)hub_hk_SetPS)    g_orig.SetPS      = (d3d_pfn_set_ps_t)vt[D3D_VT_SET_PS];
        g_orig.GetPS       = (d3d_pfn_get_ps_t)vt[D3D_VT_GET_PS];
        if (vt[D3D_VT_SET_PSCF]    != (void *)hub_hk_SetPSCF)  g_orig.SetPSCF    = (d3d_pfn_set_pscf_t)vt[D3D_VT_SET_PSCF];
        g_orig.GetPSCF     = (d3d_pfn_get_pscf_t)vt[D3D_VT_GET_PSCF];
        g_vt = vt;
        g_patched_slots = 0u;
    }

    need = g_want_slots & ~g_patched_slots;
    if (need == 0u) {
        d3d_ex_vtable_unlock();
        return 1;
    }

    if (!VirtualProtect(&vt[D3D_VT_SET_RT],
                        sizeof(void *) * (D3D_VT_SET_PSCF - D3D_VT_SET_RT + 1u),
                        PAGE_READWRITE, &oldp)) {
        DWORD err = GetLastError();
        d3d_ex_vtable_unlock();
        SM5_LOGE("d3d_hub", "vtable VirtualProtect failed (err=%lu)",
                 (unsigned long)err);
        return 0;
    }

    if (need & D3D_SLOT_SET_RT)      vt[D3D_VT_SET_RT]      = (void *)hub_hk_SetRT;
    if (need & D3D_SLOT_SET_RS)      vt[D3D_VT_SET_RS]      = (void *)hub_hk_SetRS;
    if (need & D3D_SLOT_SET_TEX)     vt[D3D_VT_SET_TEX]     = (void *)hub_hk_SetTex;
    if (need & D3D_SLOT_SET_SS)      vt[D3D_VT_SET_SS]      = (void *)hub_hk_SetSS;
    if (need & D3D_SLOT_DRAW_PRIM)   vt[D3D_VT_DRAW_PRIM]   = (void *)hub_hk_DrawPrim;
    if (need & D3D_SLOT_DRAW_IP)     vt[D3D_VT_DRAW_IP]     = (void *)hub_hk_DrawIP;
    if (need & D3D_SLOT_SET_VDECL)   vt[D3D_VT_SET_VDECL]   = (void *)hub_hk_SetVDecl;
    if (need & D3D_SLOT_CREATE_VS)   vt[D3D_VT_CREATE_VS]   = (void *)hub_hk_CreateVS;
    if (need & D3D_SLOT_SET_VS)      vt[D3D_VT_SET_VS]      = (void *)hub_hk_SetVS;
    if (need & D3D_SLOT_SET_VSCF)    vt[D3D_VT_SET_VSCF]    = (void *)hub_hk_SetVSCF;
    if (need & D3D_SLOT_SET_VSCB)    vt[D3D_VT_SET_VSCB]    = (void *)hub_hk_SetVSCB;
    if (need & D3D_SLOT_SET_STREAM)  vt[D3D_VT_SET_STREAM]  = (void *)hub_hk_SetStream;
    if (need & D3D_SLOT_SET_INDICES) vt[D3D_VT_SET_INDICES] = (void *)hub_hk_SetIdx;
    if (need & D3D_SLOT_CREATE_PS)   vt[D3D_VT_CREATE_PS]   = (void *)hub_hk_CreatePS;
    if (need & D3D_SLOT_SET_PS)      vt[D3D_VT_SET_PS]      = (void *)hub_hk_SetPS;
    if (need & D3D_SLOT_SET_PSCF)    vt[D3D_VT_SET_PSCF]    = (void *)hub_hk_SetPSCF;

    VirtualProtect(&vt[D3D_VT_SET_RT],
                   sizeof(void *) * (D3D_VT_SET_PSCF - D3D_VT_SET_RT + 1u),
                   oldp, &oldp);

    g_patched_slots |= need;
    {
        uint32_t cur_patched = g_patched_slots;
        d3d_ex_vtable_unlock();
        SM5_LOGI("d3d_hub", "Patched rawdev=%p vt=%p slots=0x%04X (added=0x%04X)",
                 rawdev, (void *)vt, cur_patched, need);
    }
    return 1;
}

/* ---- Lifecycle & Present C Dispatchers ---- */

static void __attribute__((used, cdecl, force_align_arg_pointer))
hub_on_dev_created_c(void *ksg_dev)
{
    void *rawdev = NULL;
    int n_lc = g_lc_sub_count;
    int i;

    if (sm5_is_valid_ptr(ksg_dev))
        rawdev = *(void * const *)((const uint8_t *)ksg_dev + SM5_OFF_DX9DEV_ID3DDEV);

    g_stat_dev_created++;
    g_hub_game_vs   = NULL;
    g_hub_game_ps   = NULL;
    g_hub_hw_vs     = D3D_HUB_HW_SH_UNKNOWN;
    g_hub_hw_ps     = D3D_HUB_HW_SH_UNKNOWN;
    g_hub_active_pr = -1;
    if (rawdev)
        d3d_hub_ensure_device(rawdev);

    for (i = 0; i < n_lc; i++) {
        if (g_lc_subs[i].on_device_created)
            g_lc_subs[i].on_device_created(ksg_dev, rawdev);
    }
    sm5_diag_rearm_uef();
    sm5_diag_snapshot_modules();
}

static void __attribute__((used, cdecl, force_align_arg_pointer))
hub_on_pre_reset_c(void *ksg_dev, int b_full)
{
    int n_lc = g_lc_sub_count;
    int i;

    b_full = ((b_full & 0xFF) != 0) ? 1 : 0; /* ReleaseDeviceObjects_R277 takes 1-byte bool */
    g_active_tracker = NULL;
    g_hub_game_vs    = NULL;
    g_hub_game_ps    = NULL;
    g_hub_hw_vs      = D3D_HUB_HW_SH_UNKNOWN;
    g_hub_hw_ps      = D3D_HUB_HW_SH_UNKNOWN;
    g_hub_active_pr  = -1;
    g_stat_pre_reset++;
    for (i = 0; i < n_lc; i++) {
        if (g_lc_subs[i].on_pre_reset)
            g_lc_subs[i].on_pre_reset(ksg_dev, b_full);
    }
}

static void __attribute__((used, cdecl, force_align_arg_pointer))
hub_on_post_reset_c(void *ksg_dev)
{
    void *rawdev = NULL;
    int n_lc = g_lc_sub_count;
    int i;

    if (sm5_is_valid_ptr(ksg_dev))
        rawdev = *(void * const *)((const uint8_t *)ksg_dev + SM5_OFF_DX9DEV_ID3DDEV);

    /* Reset/ResetEx clears hardware VS/PS to NULL; invalidate cached shader-pair state */
    g_hub_game_vs   = NULL;
    g_hub_game_ps   = NULL;
    g_hub_hw_vs     = D3D_HUB_HW_SH_UNKNOWN;
    g_hub_hw_ps     = D3D_HUB_HW_SH_UNKNOWN;
    g_hub_active_pr = -1;
    g_stat_post_reset++;
    if (rawdev)
        d3d_hub_ensure_device(rawdev);

    for (i = 0; i < n_lc; i++) {
        if (g_lc_subs[i].on_post_reset)
            g_lc_subs[i].on_post_reset(ksg_dev);
    }
}

static void __attribute__((used, cdecl, force_align_arg_pointer))
hub_on_dev_shutdown_c(void *ksg_dev)
{
    int n_lc = g_lc_sub_count;
    int i;

    g_active_tracker = NULL;
    g_hub_game_vs    = NULL;
    g_hub_game_ps    = NULL;
    g_hub_hw_vs      = D3D_HUB_HW_SH_UNKNOWN;
    g_hub_hw_ps      = D3D_HUB_HW_SH_UNKNOWN;
    g_hub_active_pr  = -1;
    g_stat_dev_shutdown++;
    for (i = 0; i < n_lc; i++) {
        if (g_lc_subs[i].on_device_shutdown)
            g_lc_subs[i].on_device_shutdown(ksg_dev);
    }
}

static void __attribute__((used, cdecl, force_align_arg_pointer))
hub_on_rt_release_c(void *rt_chain)
{
    int n_lc = g_lc_sub_count;
    int i;

    g_stat_rt_release++;
    for (i = 0; i < n_lc; i++) {
        if (g_lc_subs[i].on_rt_chain_release)
            g_lc_subs[i].on_rt_chain_release(rt_chain);
    }
}

static void __attribute__((used, cdecl, force_align_arg_pointer))
hub_on_pre_present_c(void *ksg_dev)
{
    int n_pres, i;
    if (!g_has_pre_pres)
        return;
    n_pres = g_pres_sub_count;
    for (i = 0; i < n_pres; i++) {
        if (g_pres_subs[i].on_pre_present)
            g_pres_subs[i].on_pre_present(ksg_dev);
    }
}

static void __attribute__((used, cdecl, force_align_arg_pointer))
hub_on_post_present_c(void *ksg_dev)
{
    int n_pres, i;
    if (!g_has_post_pres)
        return;
    n_pres = g_pres_sub_count;
    for (i = 0; i < n_pres; i++) {
        if (g_pres_subs[i].on_post_present)
            g_pres_subs[i].on_post_present(ksg_dev);
    }
}

/* ---- Naked Asm Trampolines (0 live XMM at all 5 sites) ---- */

/* 0x625B1E (5B call): post-CreateDevice, ESI = ksg_dev */
static void __attribute__((naked)) stub_dev_created(void)
{
    __asm__ __volatile__(
        "pushfd\n\t"
        "pushad\n\t"
        "push esi\n\t"
        "call %P[fn]\n\t"
        "add  esp, 4\n\t"
        "popad\n\t"
        "popfd\n\t"
        "jmp  dword ptr [%P[orig]]\n\t"
        : : [fn]"i"(hub_on_dev_created_c),
            [orig]"i"(&g_hub_fn_init_cached)
    );
}

/* 0x6257F4 (5B call): pre-Reset ReleaseDeviceObjects(edi=ksg_dev, [esp+4]=b_full) */
static void __attribute__((naked)) stub_pre_reset(void)
{
    __asm__ __volatile__(
        "pushfd\n\t"
        "pushad\n\t"
        "push dword ptr [esp+40]\n\t"  /* [esp+4] before pushfd+pushad (36B) = b_full */
        "push edi\n\t"                 /* ksg_dev */
        "call %P[fn]\n\t"
        "add  esp, 8\n\t"
        "popad\n\t"
        "popfd\n\t"
        "jmp  dword ptr [%P[orig]]\n\t"
        : : [fn]"i"(hub_on_pre_reset_c),
            [orig]"i"(&g_hub_fn_rel_objs)
    );
}

/* 0x625465 (5B call): device shutdown ReleaseDeviceObjects(edi=ksg_dev, [esp+4]=1); 0 live XMM */
static void __attribute__((naked)) stub_dev_shutdown(void)
{
    __asm__ __volatile__(
        "pushfd\n\t"
        "pushad\n\t"
        "push edi\n\t"
        "call %P[fn]\n\t"
        "add  esp, 4\n\t"
        "popad\n\t"
        "popfd\n\t"
        "jmp  dword ptr [%P[orig]]\n\t"
        : : [fn]"i"(hub_on_dev_shutdown_c),
            [orig]"i"(&g_hub_fn_rel_objs)
    );
}

/* 0x62630B (6B epilogue): post-Reset success, ESI = ksg_dev */
static void __attribute__((naked)) stub_post_reset(void)
{
    __asm__ __volatile__(
        "pushfd\n\t"
        "pushad\n\t"
        "push esi\n\t"
        "call %P[fn]\n\t"
        "add  esp, 4\n\t"
        "popad\n\t"
        "popfd\n\t"
        "jmp  dword ptr [%P[tramp]]\n\t"
        : : [fn]"i"(hub_on_post_reset_c),
            [tramp]"i"(&g_hub_tramp_post_reset)
    );
}

/* 0x423480 (7B entry): RG_RenderTargetChain_ReleaseSurfaces_R117, EDI = rt_chain */
static void __attribute__((naked)) stub_rt_release(void)
{
    __asm__ __volatile__(
        "pushfd\n\t"
        "pushad\n\t"
        "push edi\n\t"
        "call %P[fn]\n\t"
        "add  esp, 4\n\t"
        "popad\n\t"
        "popfd\n\t"
        "jmp  dword ptr [%P[tramp]]\n\t"
        : : [fn]"i"(hub_on_rt_release_c),
            [tramp]"i"(&g_hub_tramp_rt_release)
    );
}

/* 0x687CB5 (5B call): GG_KsgDX9Device_UpdateAudioAndPresent_S199 -> PresentFrame_R70
 * (__thiscall ECX=ksg_dev, returns LONGLONG in EDX:EAX).
 * Fast path when 0 subscribers: 3 instructions (~1 ns/frame). */
static void __attribute__((naked)) stub_call_present(void)
{
    __asm__ __volatile__(
        "cmp  dword ptr [%P[cnt]], 0\n\t"
        "jne  1f\n\t"
        "jmp  dword ptr [%P[orig]]\n\t"
        "1:\n\t"
        "push ecx\n\t"                 /* preserve ksg_dev across PresentFrame */
        "pushfd\n\t"
        "pushad\n\t"
        "push ecx\n\t"
        "call %P[pre]\n\t"
        "add  esp, 4\n\t"
        "popad\n\t"
        "popfd\n\t"
        "call dword ptr [%P[orig]]\n\t"/* ECX=ksg_dev -> returns EDX:EAX */
        "mov  ecx, dword ptr [esp]\n\t"/* reload saved ksg_dev without clobbering EDX:EAX */
        "pushfd\n\t"
        "pushad\n\t"
        "push ecx\n\t"
        "call %P[post]\n\t"
        "add  esp, 4\n\t"
        "popad\n\t"
        "popfd\n\t"
        "add  esp, 4\n\t"
        "ret\n\t"
        : : [cnt]"i"(&g_pres_sub_count),
            [orig]"i"(&g_hub_orig_present_call),
            [pre]"i"(hub_on_pre_present_c),
            [post]"i"(hub_on_post_present_c)
    );
}

/* ---- Registration & Query API ---- */

int d3d_hub_reg_lifecycle(const d3d_hub_lifecycle_t *cb)
{
    int idx;
    if (!cb)
        return 0;
    d3d_ex_vtable_lock();
    idx = g_lc_sub_count;
    if (idx >= D3D_HUB_MAX_LC_SUBS) {
        d3d_ex_vtable_unlock();
        return 0;
    }
    g_lc_subs[idx] = *cb;
    __asm__ __volatile__("" ::: "memory");
    g_lc_sub_count = idx + 1;
    d3d_ex_vtable_unlock();
    return 1;
}

int d3d_hub_reg_present(const d3d_hub_present_sub_t *sub)
{
    int idx;
    if (!sub || (!sub->on_pre_present && !sub->on_post_present))
        return 0;
    d3d_ex_vtable_lock();
    idx = g_pres_sub_count;
    if (idx >= D3D_HUB_MAX_PRESENT_SUBS) {
        d3d_ex_vtable_unlock();
        return 0;
    }
    g_pres_subs[idx] = *sub;
    if (sub->on_pre_present)  g_has_pre_pres  = 1;
    if (sub->on_post_present) g_has_post_pres = 1;
    __asm__ __volatile__("" ::: "memory");
    g_pres_sub_count = idx + 1;
    d3d_ex_vtable_unlock();
    return 1;
}

int d3d_hub_reg_shader(const d3d_hub_shader_sub_t *sub)
{
    void *dev;
    int idx;
    if (!sub)
        return 0;
    d3d_ex_vtable_lock();
    idx = g_sh_sub_count;
    if (idx >= D3D_HUB_MAX_SHADER_SUBS) {
        d3d_ex_vtable_unlock();
        return 0;
    }
    g_sh_subs[idx] = *sub;
    if (sub->on_set_vs) g_has_set_vs_subs = 1;
    if (sub->on_set_ps) g_has_set_ps_subs = 1;
    g_want_slots |= sub->want_slots;
    if (sub->intercept_vs || sub->on_vs_created) g_want_slots |= D3D_SLOT_CREATE_VS;
    if (sub->on_set_vs)                          g_want_slots |= D3D_SLOT_SET_VS;
    if (sub->intercept_ps || sub->on_ps_created) g_want_slots |= D3D_SLOT_CREATE_PS;
    if (sub->on_set_ps)                          g_want_slots |= D3D_SLOT_SET_PS;
    __asm__ __volatile__("" ::: "memory");
    g_sh_sub_count = idx + 1;
    dev = g_rawdev;
    d3d_ex_vtable_unlock();
    if (dev)
        d3d_hub_ensure_device(dev);
    return 1;
}

int d3d_hub_reg_tracker(const d3d_hub_tracker_t *trk)
{
    void *dev;
    if (!trk)
        return 0;
    d3d_ex_vtable_lock();
    g_want_slots |= trk->want_slots;
    if (trk->hk_SetRT)    g_want_slots |= D3D_SLOT_SET_RT;
    if (trk->hk_SetRS)    g_want_slots |= D3D_SLOT_SET_RS;
    if (trk->hk_SetTex)   g_want_slots |= D3D_SLOT_SET_TEX;
    if (trk->hk_SetSS)    g_want_slots |= D3D_SLOT_SET_SS;
    if (trk->hk_DrawPrim) g_want_slots |= D3D_SLOT_DRAW_PRIM;
    if (trk->hk_DrawIP)   g_want_slots |= D3D_SLOT_DRAW_IP;
    if (trk->hk_SetVDecl) g_want_slots |= D3D_SLOT_SET_VDECL;
    if (trk->on_set_vs)   g_want_slots |= D3D_SLOT_SET_VS;
    if (trk->hk_SetVSCF)  g_want_slots |= D3D_SLOT_SET_VSCF;
    if (trk->hk_SetVSCB)  g_want_slots |= D3D_SLOT_SET_VSCB;
    if (trk->hk_SetStream)g_want_slots |= D3D_SLOT_SET_STREAM;
    if (trk->hk_SetIdx)   g_want_slots |= D3D_SLOT_SET_INDICES;
    if (trk->on_set_ps)   g_want_slots |= D3D_SLOT_SET_PS;
    if (trk->hk_SetPSCF)  g_want_slots |= D3D_SLOT_SET_PSCF;
    dev = g_rawdev;
    d3d_ex_vtable_unlock();
    if (dev)
        d3d_hub_ensure_device(dev);
    return 1;
}

int d3d_hub_reg_pair_resolver(const d3d_hub_pair_resolver_t *res)
{
    void *dev;
    int idx;
    if (!res || !res->resolve_pair)
        return 0;
    d3d_ex_vtable_lock();
    idx = g_pr_count;
    if (idx >= D3D_HUB_MAX_PAIR_RESOLVERS) {
        d3d_ex_vtable_unlock();
        return 0;
    }
    g_pair_resolvers[idx] = *res;
    if (res->on_set_tex)
        g_pr_tex_count++;
    g_want_slots |= D3D_SLOT_SET_VS | D3D_SLOT_SET_PS;
    if (res->on_set_tex)
        g_want_slots |= D3D_SLOT_SET_TEX;
    __asm__ __volatile__("" ::: "memory");
    g_pr_count = idx + 1;
    dev = g_rawdev;
    d3d_ex_vtable_unlock();
    if (dev)
        d3d_hub_ensure_device(dev);
    return 1;
}

void d3d_hub_set_overlay_cb(d3d_overlay_present_cb_t cb)
{
    d3d_ex_set_overlay_cb(cb);
}

void d3d_hub_invalidate_hw_shaders(int restore_game_shaders)
{
    if (g_hub_active_pr >= 0 && g_hub_active_pr < g_pr_count) {
        if (g_pair_resolvers[g_hub_active_pr].on_pair_unbound && g_rawdev)
            g_pair_resolvers[g_hub_active_pr].on_pair_unbound(g_rawdev);
    }
    if (restore_game_shaders && g_rawdev) {
        if (g_hub_hw_vs != g_hub_game_vs && g_hub_hw_vs != D3D_HUB_HW_SH_UNKNOWN && g_orig.SetVS)
            g_orig.SetVS(g_rawdev, g_hub_game_vs);
        if (g_hub_hw_ps != g_hub_game_ps && g_hub_hw_ps != D3D_HUB_HW_SH_UNKNOWN && g_orig.SetPS)
            g_orig.SetPS(g_rawdev, g_hub_game_ps);
    }
    g_hub_hw_vs     = D3D_HUB_HW_SH_UNKNOWN;
    g_hub_hw_ps     = D3D_HUB_HW_SH_UNKNOWN;
    g_hub_active_pr = -1;
}

void d3d_hub_set_active_tracker(const d3d_hub_tracker_t *trk)
{
    g_active_tracker = trk;
}

const d3d_hub_orig_t *d3d_hub_orig(void)
{
    return &g_orig;
}

void *d3d_hub_rawdev(void)
{
    return g_rawdev;
}

int d3d_hub_install(void)
{
    void *existing_dev;

    if (g_hub_active)
        return 1;

    if (!g_va.d3d.va_hub_dev_created_call || !g_va.d3d.fn_init_cached_states ||
        !g_va.d3d.va_hub_pre_reset_call   || !g_va.d3d.fn_release_dev_objs ||
        !g_va.d3d.va_hub_post_reset_epi   || !g_va.d3d.fn_rt_chain_release ||
        !g_va.d3d.va_call_present_frame   || !g_va.d3d.fn_present_frame) {
        SM5_LOGW("d3d_hub", "Incomplete VA profile for d3d_hub -> skipped");
        return 0;
    }

    /* Atomic pre-check of all sites before writing a single byte */
    if (!sm5_hook_verify_rel32_target(g_va.d3d.va_hub_dev_created_call, 0xE8u,
                                      g_va.d3d.fn_init_cached_states) ||
        !sm5_hook_verify_rel32_target(g_va.d3d.va_hub_pre_reset_call, 0xE8u,
                                      g_va.d3d.fn_release_dev_objs) ||
        (g_va.d3d.va_hub_dev_shutdown_call &&
         !sm5_hook_verify_rel32_target(g_va.d3d.va_hub_dev_shutdown_call, 0xE8u,
                                       g_va.d3d.fn_release_dev_objs)) ||
        !sm5_hook_verify_masked(g_va.d3d.va_hub_post_reset_epi, k_exp_post_reset, NULL, 6) ||
        !sm5_hook_verify_masked(g_va.d3d.fn_rt_chain_release, k_exp_rt_release, NULL, 7) ||
        !sm5_hook_verify_rel32_target(g_va.d3d.va_call_present_frame, 0xE8u,
                                      g_va.d3d.fn_present_frame)) {
        SM5_LOGE("d3d_hub", "Pre-check failed -> 0 hub hooks installed");
        return 0;
    }

    g_hub_fn_init_cached    = g_va.d3d.fn_init_cached_states;
    g_hub_fn_rel_objs       = g_va.d3d.fn_release_dev_objs;
    g_hub_orig_present_call = g_va.d3d.fn_present_frame;

    if (!sm5_hook_patch_rel_call(g_va.d3d.va_hub_dev_created_call,
                                 (void *)stub_dev_created,
                                 g_va.d3d.fn_init_cached_states,
                                 &g_hub_fn_init_cached,
                                 "d3d_hub.dev_created"))
        return 0;

    if (!sm5_hook_patch_rel_call(g_va.d3d.va_hub_pre_reset_call,
                                 (void *)stub_pre_reset,
                                 g_va.d3d.fn_release_dev_objs,
                                 &g_hub_fn_rel_objs,
                                 "d3d_hub.pre_reset"))
        return 0;

    if (g_va.d3d.va_hub_dev_shutdown_call) {
        if (!sm5_hook_patch_rel_call(g_va.d3d.va_hub_dev_shutdown_call,
                                     (void *)stub_dev_shutdown,
                                     g_va.d3d.fn_release_dev_objs,
                                     NULL,
                                     "d3d_hub.dev_shutdown"))
            return 0;
    }

    if (!sm5_hook_install_detour(g_va.d3d.va_hub_post_reset_epi,
                                 k_exp_post_reset, NULL, 6,
                                 (void *)stub_post_reset,
                                 &g_hub_tramp_post_reset,
                                 "d3d_hub.post_reset"))
        return 0;

    if (!sm5_hook_install_detour(g_va.d3d.fn_rt_chain_release,
                                 k_exp_rt_release, NULL, 7,
                                 (void *)stub_rt_release,
                                 &g_hub_tramp_rt_release,
                                 "d3d_hub.rt_release"))
        return 0;

    /* Sole owner of PresentFrame call site (TW: 0x687CB5 -> PresentFrame_R70) */
    if (!sm5_hook_patch_rel_call(g_va.d3d.va_call_present_frame,
                                 (void *)stub_call_present,
                                 g_va.d3d.fn_present_frame,
                                 &g_hub_orig_present_call,
                                 "d3d_hub.call_present"))
        return 0;

    if (d3d_ex_is_enabled())
        g_want_slots |= D3D_SLOT_SET_TEX;

    /* If a D3D9 device already exists (late attach or D3D9Ex=0), bind immediately */
    existing_dev = d3d_ex_get_active_device();
    if (!existing_dev && g_va.d3d.dat_dx9dev_ptr &&
        sm5_is_readable((const void *)g_va.d3d.dat_dx9dev_ptr, sizeof(void *))) {
        const uint8_t *ksg_dev = *(const uint8_t * const *)g_va.d3d.dat_dx9dev_ptr;
        if (sm5_is_readable(ksg_dev + SM5_OFF_DX9DEV_ID3DDEV, sizeof(void *)))
            existing_dev = *(void * const *)(ksg_dev + SM5_OFF_DX9DEV_ID3DDEV);
    }
    if (existing_dev)
        d3d_hub_ensure_device(existing_dev);

    g_hub_active = 1;
    SM5_LOGI("d3d_hub", "ACTIVE (%u sites: dev_created/pre_reset%s/post_reset/rt_release/call_present)",
             g_va.d3d.va_hub_dev_shutdown_call ? 6u : 5u,
             g_va.d3d.va_hub_dev_shutdown_call ? "/dev_shutdown" : "");
    return 1;
}

void d3d_hub_shutdown(int proc_term)
{
    if (!g_hub_active)
        return;
    SM5_LOGI("d3d_hub", "stats: dev_created=%u pre_reset=%u post_reset=%u dev_shut=%u rt_rel=%u vs=%u ps=%u",
             g_stat_dev_created, g_stat_pre_reset, g_stat_post_reset, g_stat_dev_shutdown,
             g_stat_rt_release, g_stat_vs_created, g_stat_ps_created);
    g_active_tracker  = NULL;
    g_pres_sub_count  = 0;
    g_has_pre_pres    = 0;
    g_has_post_pres   = 0;
    g_lc_sub_count    = 0;
    g_sh_sub_count    = 0;
    g_has_set_vs_subs = 0;
    g_has_set_ps_subs = 0;
    g_pr_count        = 0;
    g_pr_tex_count    = 0;
    if (!proc_term) {
        g_hub_active = 0;
    }
}

int d3d_hub_is_active(void)
{
    return g_hub_active;
}
