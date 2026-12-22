/* ============================================================================
 * d3d_hub.h - Unified D3D9 Vtable, Shader, Pair Resolver, Lifecycle & Present Hub
 *
 * Single owner of:
 *   1) Device & RT lifecycle hooks:
 *        - va_hub_dev_created_call  (TW: 0x625B1E -> 0x629830) post-CreateDevice
 *        - va_hub_pre_reset_call    (TW: 0x6257F4 -> 0x625500) pre-Reset
 *        - va_hub_post_reset_epi    (TW: 0x62630B)             post-Reset success
 *        - fn_rt_chain_release      (TW: 0x423480)             RT chain release
 *   2) Unified Present frame boundary hook:
 *        - va_call_present_frame    (TW: 0x687CB5 -> 0x628460) pre/post-Present
 *          (sole owner; dispatches all present subscribers including hd_stream)
 *        - Forwarding bridge to d3d_ex_set_overlay_cb() for 0x628460 overlay slot
 *   3) Demand-driven IDirect3DDevice9 vtable dispatch (slots 37..109):
 *        - Disjoint from d3d_ex.c resource-creation slots (23..27).
 *        - Captures raw d3d9.dll originals once before patching any slot.
 *        - Shared CreateVS/CreatePS CRC32 + bytecode len via core/sm5_crc32.
 *        - Authoritative (game_vs/ps, hw_vs/ps) cache for VS+PS pair resolvers.
 * ============================================================================ */
#ifndef D3D_HUB_H
#define D3D_HUB_H

#include "sm5_core.h"
#include "d3d_ex.h"

/* ---- IDirect3DDevice9 Vtable Slot Indices ---- */
#define D3D_VT_STRETCH_RECT   34u
#define D3D_VT_SET_RT         37u
#define D3D_VT_GET_RT         38u
#define D3D_VT_SET_DS         39u
#define D3D_VT_GET_DS         40u
#define D3D_VT_BEGIN_SCENE    41u
#define D3D_VT_END_SCENE      42u
#define D3D_VT_CLEAR          43u
#define D3D_VT_SET_VIEWPORT   47u
#define D3D_VT_GET_VIEWPORT   48u
#define D3D_VT_SET_RS         57u
#define D3D_VT_GET_RS         58u
#define D3D_VT_GET_TEX        64u
#define D3D_VT_SET_TEX        65u
#define D3D_VT_SET_SS         69u
#define D3D_VT_DRAW_PRIM      81u
#define D3D_VT_DRAW_IP        82u
#define D3D_VT_SET_VDECL      87u
#define D3D_VT_GET_VDECL      88u
#define D3D_VT_CREATE_VS      91u
#define D3D_VT_SET_VS         92u
#define D3D_VT_GET_VS         93u
#define D3D_VT_SET_VSCF       94u
#define D3D_VT_GET_VSCF       95u
#define D3D_VT_SET_VSCB       98u
#define D3D_VT_GET_VSCB       99u
#define D3D_VT_SET_STREAM     100u
#define D3D_VT_GET_STREAM     101u
#define D3D_VT_SET_INDICES    104u
#define D3D_VT_GET_INDICES    105u
#define D3D_VT_CREATE_PS      106u
#define D3D_VT_SET_PS         107u
#define D3D_VT_GET_PS         108u
#define D3D_VT_SET_PSCF       109u
#define D3D_VT_GET_PSCF       110u

/* ---- Vtable Slot Request Bitmask (demand-driven patching) ---- */
#define D3D_SLOT_SET_RT       (1u << 0)
#define D3D_SLOT_SET_RS       (1u << 1)
#define D3D_SLOT_SET_TEX      (1u << 2)
#define D3D_SLOT_SET_SS       (1u << 3)
#define D3D_SLOT_DRAW_PRIM    (1u << 4)
#define D3D_SLOT_DRAW_IP      (1u << 5)
#define D3D_SLOT_SET_VDECL    (1u << 6)
#define D3D_SLOT_CREATE_VS    (1u << 7)
#define D3D_SLOT_SET_VS       (1u << 8)
#define D3D_SLOT_SET_VSCF     (1u << 9)
#define D3D_SLOT_SET_VSCB     (1u << 10)
#define D3D_SLOT_SET_STREAM   (1u << 11)
#define D3D_SLOT_SET_INDICES  (1u << 12)
#define D3D_SLOT_CREATE_PS    (1u << 13)
#define D3D_SLOT_SET_PS       (1u << 14)
#define D3D_SLOT_SET_PSCF     (1u << 15)

/* ---- Raw IDirect3DDevice9 COM Method Function Pointer Types ---- */
typedef HRESULT (__stdcall *d3d_pfn_stretch_rect_t)(void *, void *, const RECT *, void *, const RECT *, DWORD);
typedef HRESULT (__stdcall *d3d_pfn_set_rt_t)(void *, DWORD, void *);
typedef HRESULT (__stdcall *d3d_pfn_get_rt_t)(void *, DWORD, void **);
typedef HRESULT (__stdcall *d3d_pfn_set_ds_t)(void *, void *);
typedef HRESULT (__stdcall *d3d_pfn_get_ds_t)(void *, void **);
typedef HRESULT (__stdcall *d3d_pfn_begin_scene_t)(void *);
typedef HRESULT (__stdcall *d3d_pfn_end_scene_t)(void *);
typedef HRESULT (__stdcall *d3d_pfn_clear_t)(void *, DWORD, const void *, DWORD, DWORD, float, DWORD);
typedef HRESULT (__stdcall *d3d_pfn_set_vp_t)(void *, const void *);
typedef HRESULT (__stdcall *d3d_pfn_get_vp_t)(void *, void *);
typedef HRESULT (__stdcall *d3d_pfn_set_rs_t)(void *, DWORD, DWORD);
typedef HRESULT (__stdcall *d3d_pfn_get_rs_t)(void *, DWORD, DWORD *);
typedef HRESULT (__stdcall *d3d_pfn_get_tex_t)(void *, DWORD, void **);
typedef HRESULT (__stdcall *d3d_pfn_set_tex_t)(void *, DWORD, void *);
typedef HRESULT (__stdcall *d3d_pfn_set_ss_t)(void *, DWORD, DWORD, DWORD);
typedef HRESULT (__stdcall *d3d_pfn_draw_prim_t)(void *, DWORD, UINT, UINT);
typedef HRESULT (__stdcall *d3d_pfn_draw_ip_t)(void *, DWORD, INT, UINT, UINT, UINT, UINT);
typedef HRESULT (__stdcall *d3d_pfn_set_vdecl_t)(void *, void *);
typedef HRESULT (__stdcall *d3d_pfn_get_vdecl_t)(void *, void **);
typedef HRESULT (__stdcall *d3d_pfn_create_vs_t)(void *, const DWORD *, void **);
typedef HRESULT (__stdcall *d3d_pfn_set_vs_t)(void *, void *);
typedef HRESULT (__stdcall *d3d_pfn_get_vs_t)(void *, void **);
typedef HRESULT (__stdcall *d3d_pfn_set_vscf_t)(void *, UINT, const float *, UINT);
typedef HRESULT (__stdcall *d3d_pfn_get_vscf_t)(void *, UINT, float *, UINT);
typedef HRESULT (__stdcall *d3d_pfn_set_vscb_t)(void *, UINT, const BOOL *, UINT);
typedef HRESULT (__stdcall *d3d_pfn_get_vscb_t)(void *, UINT, BOOL *, UINT);
typedef HRESULT (__stdcall *d3d_pfn_set_stream_t)(void *, UINT, void *, UINT, UINT);
typedef HRESULT (__stdcall *d3d_pfn_get_stream_t)(void *, UINT, void **, UINT *, UINT *);
typedef HRESULT (__stdcall *d3d_pfn_set_idx_t)(void *, void *);
typedef HRESULT (__stdcall *d3d_pfn_get_idx_t)(void *, void **);
typedef HRESULT (__stdcall *d3d_pfn_create_ps_t)(void *, const DWORD *, void **);
typedef HRESULT (__stdcall *d3d_pfn_set_ps_t)(void *, void *);
typedef HRESULT (__stdcall *d3d_pfn_get_ps_t)(void *, void **);
typedef HRESULT (__stdcall *d3d_pfn_set_pscf_t)(void *, UINT, const float *, UINT);
typedef HRESULT (__stdcall *d3d_pfn_get_pscf_t)(void *, UINT, float *, UINT);

typedef struct d3d_hub_orig_s {
    d3d_pfn_stretch_rect_t StretchRect;
    d3d_pfn_set_rt_t       SetRT;
    d3d_pfn_get_rt_t       GetRT;
    d3d_pfn_set_ds_t       SetDS;
    d3d_pfn_get_ds_t       GetDS;
    d3d_pfn_begin_scene_t  BeginScene;
    d3d_pfn_end_scene_t    EndScene;
    d3d_pfn_clear_t        Clear;
    d3d_pfn_set_vp_t       SetViewport;
    d3d_pfn_get_vp_t       GetViewport;
    d3d_pfn_set_rs_t       SetRS;
    d3d_pfn_get_rs_t       GetRS;
    d3d_pfn_get_tex_t      GetTex;
    d3d_pfn_set_tex_t      SetTex;
    d3d_pfn_set_ss_t       SetSS;
    d3d_pfn_draw_prim_t    DrawPrim;
    d3d_pfn_draw_ip_t      DrawIP;
    d3d_pfn_set_vdecl_t    SetVDecl;
    d3d_pfn_get_vdecl_t    GetVDecl;
    d3d_pfn_create_vs_t    CreateVS;
    d3d_pfn_set_vs_t       SetVS;
    d3d_pfn_get_vs_t       GetVS;
    d3d_pfn_set_vscf_t     SetVSCF;
    d3d_pfn_get_vscf_t     GetVSCF;
    d3d_pfn_set_vscb_t     SetVSCB;
    d3d_pfn_get_vscb_t     GetVSCB;
    d3d_pfn_set_stream_t   SetStream;
    d3d_pfn_get_stream_t   GetStream;
    d3d_pfn_set_idx_t      SetIdx;
    d3d_pfn_get_idx_t      GetIdx;
    d3d_pfn_create_ps_t    CreatePS;
    d3d_pfn_set_ps_t       SetPS;
    d3d_pfn_get_ps_t       GetPS;
    d3d_pfn_set_pscf_t     SetPSCF;
    d3d_pfn_get_pscf_t     GetPSCF;
} d3d_hub_orig_t;

/* ---- Lifecycle Subscriber ---- */
typedef struct d3d_hub_lifecycle_s {
    const char *name;
    void (*on_device_created)(void *ksg_dev, void *rawdev);
    void (*on_pre_reset)(void *ksg_dev, int b_full);
    void (*on_post_reset)(void *ksg_dev);
    void (*on_rt_chain_release)(void *rt_chain);
    void (*on_device_shutdown)(void *ksg_dev);
} d3d_hub_lifecycle_t;

/* ---- Present Frame Boundary Subscriber (0x687CB5: DLSS async kick, HD stream) ---- */
typedef struct d3d_hub_present_sub_s {
    const char *name;
    void (*on_pre_present)(void *ksg_dev);
    void (*on_post_present)(void *ksg_dev);
} d3d_hub_present_sub_t;

/* ---- Shader Interception & Bind Subscriber ---- */
typedef struct d3d_hub_shader_sub_s {
    const char *name;
    uint32_t    want_slots;
    const DWORD *(*intercept_vs)(DWORD crc, const DWORD *bc, DWORD len, int *out_tag);
    void         (*on_vs_created)(void *handle, DWORD crc, const DWORD *orig_bc, DWORD orig_len, int replaced_tag);
    void         (*on_set_vs)(void *rawdev, void *handle);
    const DWORD *(*intercept_ps)(DWORD crc, const DWORD *bc, DWORD len, int *out_tag);
    void         (*on_ps_created)(void *handle, DWORD crc, const DWORD *orig_bc, DWORD orig_len, int replaced_tag);
    void         (*on_set_ps)(void *rawdev, void *handle);
} d3d_hub_shader_sub_t;

/* ---- Scoped Hot-Path Scene Tracker (MSAA Z-Replay OR DLSS Velocity) ---- */
typedef struct d3d_hub_tracker_s {
    const char *name;
    uint32_t    want_slots;
    d3d_pfn_set_rt_t       hk_SetRT;
    d3d_pfn_set_rs_t       hk_SetRS;
    d3d_pfn_set_tex_t      hk_SetTex;
    d3d_pfn_set_ss_t       hk_SetSS;
    d3d_pfn_draw_prim_t    hk_DrawPrim;
    d3d_pfn_draw_ip_t      hk_DrawIP;
    d3d_pfn_set_vdecl_t    hk_SetVDecl;
    void (*on_set_vs)(void *rawdev, void *vs);
    d3d_pfn_set_vscf_t     hk_SetVSCF;
    d3d_pfn_set_vscb_t     hk_SetVSCB;
    d3d_pfn_set_stream_t   hk_SetStream;
    d3d_pfn_set_idx_t      hk_SetIdx;
    void (*on_set_ps)(void *rawdev, void *ps);
    d3d_pfn_set_pscf_t     hk_SetPSCF;
} d3d_hub_tracker_t;

/* ---- Multi-Module Matched VS+PS Pair Resolver (PBR, Water, etc.) ---- */
typedef struct d3d_hub_pair_resolver_s {
    const char *name;
    int  (*resolve_pair)(void *rawdev, void *orig_vs, void *orig_ps,
                         void **out_vs, void **out_ps);
    void (*on_pair_bound)(void *rawdev, void *orig_vs, void *orig_ps);
    void (*on_pair_unbound)(void *rawdev);
    void (*on_set_tex)(void *rawdev, DWORD stage, void *tex);
} d3d_hub_pair_resolver_t;

/* ---- Boot, Shutdown & Registration API ---- */
int  d3d_hub_install(void);
void d3d_hub_shutdown(int proc_term);
int  d3d_hub_is_active(void);

int  d3d_hub_reg_lifecycle(const d3d_hub_lifecycle_t *cb);
int  d3d_hub_reg_present(const d3d_hub_present_sub_t *sub);
int  d3d_hub_reg_shader(const d3d_hub_shader_sub_t *sub);
int  d3d_hub_reg_tracker(const d3d_hub_tracker_t *trk);
int  d3d_hub_reg_pair_resolver(const d3d_hub_pair_resolver_t *res);

/* Forwarder to d3d_ex overlay slot (runs inside PresentFrame after screenshot, before PresentEx). */
void d3d_hub_set_overlay_cb(d3d_overlay_present_cb_t cb);

void d3d_hub_invalidate_hw_shaders(int restore_game_shaders);

/* Ensure vtable hooks are installed on rawdev (fast pointer check when unchanged). */
int  d3d_hub_ensure_device(void *rawdev);

/* Activate / deactivate the current scene hot-path tracker (NULL = none). */
void d3d_hub_set_active_tracker(const d3d_hub_tracker_t *trk);

/* Read true raw d3d9.dll originals (NULL fields until device created). */
const d3d_hub_orig_t *d3d_hub_orig(void);
void                 *d3d_hub_rawdev(void);

#endif /* D3D_HUB_H */
