/* ============================================================================
 * shadow_cascade.c - Shadow Map Resolution, Dual-Cascade Near/Far & Soft PCSS
 *
 * All 15 shaders (LNDB VS + 8 base PS + 6 P2.3 PCSS PS) are precompiled offline
 * by tools/compile_shaders.py -> zero runtime d3dx9_36.dll dependency.
 * All D3D9 device/shader interception goes through d3d_hub.h.
 * All game VAs are read from g_va (zero hardcoded addresses).
 * All pointer checks use 4GB-LAA-safe sm5_is_valid_ptr().
 * ============================================================================ */
#include "shadow_cascade.h"
#include "shadow_coverage.h"
#include "shadow_edge.h"
#include "atmo_fog.h"
#include "d3d/d3d_hub.h"
#include "sm5_va.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"

#include "compiled/shadow_cascade_shaders.h"
#include "compiled/shadow_p2_shaders.h"

#include <math.h>
#include <string.h>

/* ---- Verified Engine Struct Offsets ---- */
#define SHCAS_OFF_MAP_FIT          0x018u  /* 64B row-vector light VP matrix       */
#define SHCAS_OFF_MAP_SURF         0x0F8u  /* GSG_KsgDX9Surface*                   */
#define SHCAS_OFF_MAP_TEX          0x0FCu  /* GSG_KsgDX9Texture*                   */
#define SHCAS_OFF_MAP_ACCTYPE      0x104u  /* n_accum_type (1 = directional)       */
#define SHCAS_OFF_MAP_LIGHTDIR     0x108u  /* float3 directional light direction   */
#define SHCAS_OFF_MAP_EYE          0x168u  /* float3 camera eye                    */
#define SHCAS_OFF_MAP_LOOK         0x178u  /* float3 camera look target            */

#define SHCAS_OFF_DEV_RAW          0x0F8u  /* IDirect3DDevice9* inside KsgDX9Dev   */
#define SHCAS_OFF_DEV_TEXCACHE     0x2F0u  /* cached texture handle array (stride 0x20) */
#define SHCAS_OFF_TEX_RAW          0x008u  /* IDirect3DTexture9* inside KsgDX9Tex  */
#define SHCAS_OFF_TEX_W            0x020u  /* uint16_t width                       */
#define SHCAS_OFF_TEX_H            0x022u  /* uint16_t height                      */

#define SHCAS_OFF_SCENE_COORD4     0x970u  /* stage shadow coordinator #4          */
#define SHCAS_STRIDE_SCENE_VIEW    0xBCCu
#define SHCAS_OFF_COORD_N_PRIMA    0x214u
#define SHCAS_OFF_COORD_N_PRIMB    0x218u
#define SHCAS_OFF_COORD_PRIM_ARR   0x220u
#define SHCAS_OFF_COORD_USED_A     0x230u
#define SHCAS_OFF_COORD_USED_B     0x238u
#define SHCAS_OFF_OBJ_AABB         0x060u  /* float[8]: min.xyz, pad, max.xyz, pad */

#define SHCAS_OFF_ACTMGR_COMP      0x00Cu
#define SHCAS_OFF_COMP_SCLOTH      0xF9000u
#define SHCAS_OFF_COMP_SNORMAL     0xF9970u
#define SHCAS_STRIDE_COMP_VIEW     600u

/* ---- Shader Constants & Sampler Layout ---- */
#define SHCAS_NEAR_STAGE           7u      /* Fixed D3D9 sampler stage s7          */
#define SHCAS_LNDB_VS_REG          200u    /* c200..c209 (10 float4s)              */
#define SHCAS_LNDB_VS_CRC          0x94E6E33Fu
#define SHCAS_NUM_PS               6
#define SHCAS_MAX_HANDLES          256

#define SHCAS_CULL_INIT_CAP        2048u
#define SHCAS_CULL_MAX_CAP         131072u
#define SHCAS_UCULL_INIT_CAP       1024u
#define SHCAS_UCULL_MAX_CAP        65536u

typedef struct {
    DWORD       crc;
    int         bit;
    const char *name;
    uint32_t    replaced;
} shcas_ps_entry_t;

static shcas_ps_entry_t g_ps_table[SHCAS_NUM_PS] = {
    { 0xC363FD27u, 0, "C363FD27", 0 }, /* terrain LNDB overlay */
    { 0x9FB4F212u, 1, "9FB4F212", 0 }, /* lit textured A       */
    { 0xD796AC6Cu, 2, "D796AC6C", 0 }, /* lit textured B       */
    { 0xE6B834ABu, 3, "E6B834AB", 0 }, /* nStageNum lit        */
    { 0xD672DDB7u, 4, "D672DDB7", 0 }, /* untextured lit       */
    { 0x53A40F31u, 5, "53A40F31", 0 }, /* ps_3_0 water         */
};

/* ---- Configurable Parameters (1:1 aligned to shipping defaults) ---- */
static int   p_map_size          = 4096;     /* 0 = keep stock 1024, else 512..8192 */
static int   p_cascade_enable    = 1;
static int   p_near_size         = 4096;
static float p_near_radius       = 1800.0f;
static float p_near_offset       = 1400.0f;
static float p_near_zpad         = 12000.0f;
static int   p_ps_mask           = 63;       /* 0x3F = all 6 receiver PS            */
static int   p_near_every        = 1;
static int   p_near_stage_cull   = 1;
static float p_near_stage_pad    = 256.0f;
static int   p_far_cull          = 1;
static float p_far_unit_dist     = 12000.0f;
static int   p_near_unit_cull    = 1;
static float p_near_unit_pad     = 600.0f;
static int   p_shadow_fog        = -1;       /* -1 = auto, 0 = off, 1 = on          */

/* P2.3 Soft Shadow (PCSS) parameters */
static int   p_soft_enable       = 1;
static float p_soft_near_rad     = 4.5f;
static float p_soft_far_rad      = 1.75f;
static float p_soft_pcss_gain    = 45.0f;
static float p_soft_near_min     = 0.25f;
static float p_soft_slope_bias   = 0.00018f;
static float p_soft_sky_tint     = 0.0f;
static float p_soft_lndb_alpha   = 1.0f;
static float p_soft_fog_asoft    = 0.18f;
static float p_soft_fog_tint     = 0.09f;

/* ---- Boot-Latched Active Flags ---- */
static int g_installed           = 0;
static int g_cascade_active      = 0;
static int g_fog_active          = 0;
static int g_p2_boot             = 0;
static int g_eff_near_size       = 4096;

/* ---- Runtime Near RT & Shader State ---- */
static void *g_ksg_dev           = NULL;
static void *g_near_tex          = NULL;
static void *g_near_surf         = NULL;
static void *g_near_raw_tex      = NULL;
static void *g_sampler_init_dev  = NULL;
static uint32_t g_alloc_gen      = 0;

static void *g_ps_handles[SHCAS_MAX_HANDLES];
static int   g_ps_handle_count   = 0;
static void *g_vs_handles[SHCAS_MAX_HANDLES];
static int   g_vs_handle_count   = 0;
static uint32_t g_vs_replaced    = 0;
static int   g_fog_logged        = 0;
static int   g_bind_logged       = 0;

/* PS constant upload buffers:
 *   g_ps_c19_24[24] = c19..c22 (transposed T) + c23 (inv_n, inv_n, 0, 0) + c24 (-0.5, 0.48, 12.5, n_sz)
 *   g_p2_c28_30[12] = c28 (filt) + c29 (lndb sky/alpha) + c30 (near/bias/dbg) */
static float g_ps_c19_24[24];
static float g_p2_c28_30[12];
static int   g_const_ready       = 0;

static gfx_shadow_info_t g_shadow_info;
static float g_stat_lndb_base_a  = 0.0f;
static float g_stat_eff_alpha    = 1.0f;
static float g_stat_eff_tint     = 0.0f;

/* ---- Per-Pass State ---- */
static int    g_pass_active      = 0;
static int    g_have_m_near      = 0;
static void  *g_pass_mapper      = NULL;
static void  *g_pass_far_tex     = NULL;
static void  *g_pass_far_surf    = NULL;
static float  g_saved_m_far[16];
static double g_last_m_near[16];
static uint32_t g_pass_tick      = 0;
static uint32_t g_pass_ok        = 0;
static uint32_t g_pass_skip      = 0;

/* ---- Near/Far Culling State ---- */
static float g_nc_rx, g_nc_ry, g_nc_rz;
static float g_nc_vx, g_nc_vy, g_nc_vz;
static float g_nc_arx, g_nc_ary, g_nc_arz;
static float g_nc_avx, g_nc_avy, g_nc_avz;
static float g_nc_cx, g_nc_cy, g_nc_r;

static float g_fc_ex, g_fc_ey, g_fc_ez;
static float g_fc_fx, g_fc_fy, g_fc_fz;
static float g_fc_afx, g_fc_afy, g_fc_afz;
static float g_fc_udist2;

static DWORD   *g_stage_prim_buf = NULL;
static uint32_t g_stage_prim_cap = 0;
static int      g_stage_cull_active = 0;
static char    *g_stage_cull_coord  = NULL;
static void    *g_stage_orig_arr    = NULL;
static uint32_t g_stage_orig_a      = 0;
static uint32_t g_stage_orig_b      = 0;

typedef struct {
    DWORD   *buf;
    uint32_t cap;
    int      active;
    char    *coord;
    void    *orig_arr;
    uint32_t orig_a;
    uint32_t orig_b;
} shcas_ucull_slot_t;

static shcas_ucull_slot_t g_ucull_slots[2];
static uint32_t g_ucull_last_keep = 0;
static uint32_t g_ucull_last_tot  = 0;

static void (*g_pass_begin_cb)(void) = NULL;
static void (*g_pass_end_cb)(void)   = NULL;

/* ---- Asm-Visible Function Pointers ---- */
void *g_shcas_fn_texcreate   = NULL;
void *g_shcas_fn_surfcreate  = NULL;
void *g_shcas_fn_surfctor    = NULL;
void *g_shcas_fn_vf2         = NULL;
void *g_shcas_late_cont      = NULL;
void *g_shcas_shadow_tramp   = NULL;

extern void *shcas_texcreate_call(void *device, int w, int h, int count, int a4, int a5);
extern void *shcas_surface_create(void *device, int w, int h);
extern void *shcas_vf2_call(void *mapper, void *tex, void *surf);
extern void  shcas_call_shadow_tramp(int view_idx);
extern void  shcas_late_alloc_stub(void);
extern void  shcas_drawshadow_stub(void);

void shcas_late_alloc_c(void);
void shcas_draw_shadow_pass_c(int view_idx);

/* ---- Assembly Helpers & Hook Stubs ---- */
__asm__(
".intel_syntax noprefix\n"

/* GG_KsgDX9Device_CreateWrappedTextureWithSurfaces_R191: __thiscall, retn 14h */
".globl _shcas_texcreate_call\n"
"_shcas_texcreate_call:\n"
"    push ebp\n"
"    mov  ebp, esp\n"
"    push edi\n"
"    push esi\n"
"    mov  ecx, dword ptr [ebp+8]\n"
"    push dword ptr [ebp+28]\n"
"    push dword ptr [ebp+24]\n"
"    push dword ptr [ebp+20]\n"
"    push dword ptr [ebp+16]\n"
"    push dword ptr [ebp+12]\n"
"    call dword ptr [_g_shcas_fn_texcreate]\n"
"    pop  esi\n"
"    pop  edi\n"
"    pop  ebp\n"
"    ret\n"

/* GG_KsgDX9Device_CreateRawSurface_R90 + GG_KsgDX9Surface_ctor_R90 (linked into dev+0x68) */
".globl _shcas_surface_create\n"
"_shcas_surface_create:\n"
"    push ebp\n"
"    mov  ebp, esp\n"
"    push edi\n"
"    push esi\n"
"    mov  esi, dword ptr [ebp+8]\n"
"    mov  edx, dword ptr [ebp+12]\n"
"    push 0\n"
"    push 5\n"
"    push dword ptr [ebp+16]\n"
"    mov  eax, esi\n"
"    call dword ptr [_g_shcas_fn_surfcreate]\n"
"    test eax, eax\n"
"    jz   1f\n"
"    mov  edi, dword ptr [esi+0x68]\n"
"    push 1\n"
"    push edi\n"
"    push eax\n"
"    push 0\n"
"    push 5\n"
"    push esi\n"
"    call dword ptr [_g_shcas_fn_surfctor]\n"
"1:\n"
"    pop  esi\n"
"    pop  edi\n"
"    pop  ebp\n"
"    ret\n"

/* RG_ksg2_CLSPShadowMapper_vf2_R76: __thiscall(mapper, tex, surf, 0), retn 0Ch */
".globl _shcas_vf2_call\n"
"_shcas_vf2_call:\n"
"    push ebx\n"
"    mov  ecx, dword ptr [esp+8]\n"
"    mov  eax, dword ptr [esp+12]\n"
"    mov  edx, dword ptr [esp+16]\n"
"    push 0\n"
"    push edx\n"
"    push eax\n"
"    call dword ptr [_g_shcas_fn_vf2]\n"
"    pop  ebx\n"
"    ret\n"

/* Call original RG_BattleFrame_DrawShadowPass_R92 trampoline (EDI = view_idx) */
".globl _shcas_call_shadow_tramp\n"
"_shcas_call_shadow_tramp:\n"
"    push ebx\n"
"    push esi\n"
"    push edi\n"
"    push ebp\n"
"    mov  edi, dword ptr [esp+20]\n"
"    call dword ptr [_g_shcas_shadow_tramp]\n"
"    pop  ebp\n"
"    pop  edi\n"
"    pop  esi\n"
"    pop  ebx\n"
"    ret\n"

/* Late-alloc hook at va_shcas_late_alloc_call (tail of RG_Scene_InitShadowResources_R22) */
".globl _shcas_late_alloc_stub\n"
"_shcas_late_alloc_stub:\n"
"    pushfd\n"
"    pushad\n"
     SM5_ASM_SAVE_XMM
"    call _shcas_late_alloc_c\n"
     SM5_ASM_RESTORE_XMM
"    popad\n"
"    popfd\n"
"    jmp  dword ptr [_g_shcas_late_cont]\n"

/* Dual shadow pass hook at fn_draw_shadow_pass (EDI = view_idx, plain ret) */
".globl _shcas_drawshadow_stub\n"
"_shcas_drawshadow_stub:\n"
"    pushfd\n"
"    pushad\n"
     SM5_ASM_SAVE_XMM
"    push edi\n"
"    call _shcas_draw_shadow_pass_c\n"
"    add  esp, 4\n"
     SM5_ASM_RESTORE_XMM
"    popad\n"
"    popfd\n"
"    ret\n"
);

/* ---- Utility Helpers ---- */
static int shcas_f_finite(const float *p, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        if (!isfinite(p[i]))
            return 0;
    }
    return 1;
}

static void shcas_release_ksg_obj(void *o)
{
    volatile LONG *rc;
    void **vt;

    if (!sm5_is_valid_ptr(o))
        return;
    rc = (volatile LONG *)((char *)o + 4);
    if (InterlockedDecrement(rc) != 0)
        return;
    vt = *(void ***)o;
    if (sm5_is_valid_ptr(vt) && sm5_is_valid_ptr(vt[1]))
        ((void (__thiscall *)(void *))vt[1])(o);
}

static int shcas_is_valid_size(int sz)
{
    return (sz == 512 || sz == 1024 || sz == 2048 || sz == 4096 || sz == 8192);
}

/* ---- 4x4 Double-Precision Matrix Math (row-vector v * M) ---- */
static void mat4_to_uv(double out[16], const double m[16], double w, double h)
{
    double ox = 0.5 + 0.5 / w;
    double oy = 0.5 + 0.5 / h;
    int r;

    for (r = 0; r < 4; r++) {
        double c0 = m[r * 4 + 0];
        double c1 = m[r * 4 + 1];
        double c2 = m[r * 4 + 2];
        double c3 = m[r * 4 + 3];
        out[r * 4 + 0] =  0.5 * c0 + ox * c3;
        out[r * 4 + 1] = -0.5 * c1 + oy * c3;
        out[r * 4 + 2] =  c2;
        out[r * 4 + 3] =  c3;
    }
}

static void mat4_mul(double out[16], const double a[16], const double b[16])
{
    int r, c, k;
    for (r = 0; r < 4; r++) {
        for (c = 0; c < 4; c++) {
            double s = 0.0;
            for (k = 0; k < 4; k++)
                s += a[r * 4 + k] * b[k * 4 + c];
            out[r * 4 + c] = s;
        }
    }
}

static int mat4_inv(double out[16], const double src[16])
{
    double aug[4][8];
    int r, c, piv, k;

    for (r = 0; r < 4; r++) {
        for (c = 0; c < 4; c++) {
            aug[r][c]     = src[r * 4 + c];
            aug[r][4 + c] = (r == c) ? 1.0 : 0.0;
        }
    }
    for (c = 0; c < 4; c++) {
        double best = fabs(aug[c][c]);
        piv = c;
        for (r = c + 1; r < 4; r++) {
            double v = fabs(aug[r][c]);
            if (v > best) {
                best = v;
                piv = r;
            }
        }
        if (best < 1e-18)
            return 0;
        if (piv != c) {
            for (k = 0; k < 8; k++) {
                double t = aug[c][k];
                aug[c][k] = aug[piv][k];
                aug[piv][k] = t;
            }
        }
        {
            double inv_d = 1.0 / aug[c][c];
            for (k = 0; k < 8; k++)
                aug[c][k] *= inv_d;
        }
        for (r = 0; r < 4; r++) {
            double f;
            if (r == c)
                continue;
            f = aug[r][c];
            if (f == 0.0)
                continue;
            for (k = 0; k < 8; k++)
                aug[r][k] -= f * aug[c][k];
        }
    }
    for (r = 0; r < 4; r++)
        for (c = 0; c < 4; c++)
            out[r * 4 + c] = aug[r][4 + c];
    return 1;
}

/* Build world-locked, texel-snapped pure orthographic M_near (row-vector). */
static int shcas_build_near_matrix(double m_near[16], const void *mapper)
{
    const float *ld_p   = (const float *)((const char *)mapper + SHCAS_OFF_MAP_LIGHTDIR);
    const float *eye_p  = (const float *)((const char *)mapper + SHCAS_OFF_MAP_EYE);
    const float *look_p = (const float *)((const char *)mapper + SHCAS_OFF_MAP_LOOK);
    double lx, ly, lz, ll;
    double ux, uy, uz;
    double rx, ry, rz, rl;
    double vx, vy, vz;
    double fx, fy, fz, fl;
    double cx_w, cy_w, cz_w;
    double cx, cy, cz;
    double r_near = (p_near_radius > 50.0f) ? (double)p_near_radius : 1800.0;
    double d_cen  = (double)p_near_offset;
    double z_pad  = (p_near_zpad > 100.0f) ? (double)p_near_zpad : 12000.0;
    double inv_r, inv_zspan, texel;

    if (*(const uint32_t *)((const char *)mapper + SHCAS_OFF_MAP_ACCTYPE) != 1u)
        return 0;

    lx = ld_p[0]; ly = ld_p[1]; lz = ld_p[2];
    ll = sqrt(lx * lx + ly * ly + lz * lz);
    if (ll < 1e-6)
        return 0;
    lx /= ll; ly /= ll; lz /= ll;

    /* World-fixed up so the Near texel grid never rotates with camera yaw. */
    if (fabs(ly) < 0.99) {
        ux = 0.0; uy = 1.0; uz = 0.0;
    } else {
        ux = 0.0; uy = 0.0; uz = 1.0;
    }

    rx = uy * lz - uz * ly;
    ry = uz * lx - ux * lz;
    rz = ux * ly - uy * lx;
    rl = sqrt(rx * rx + ry * ry + rz * rz);
    if (rl < 1e-6)
        return 0;
    rx /= rl; ry /= rl; rz /= rl;

    vx = ly * rz - lz * ry;
    vy = lz * rx - lx * rz;
    vz = lx * ry - ly * rx;

    fx = (double)look_p[0] - (double)eye_p[0];
    fy = (double)look_p[1] - (double)eye_p[1];
    fz = (double)look_p[2] - (double)eye_p[2];
    fl = sqrt(fx * fx + fy * fy + fz * fz);
    if (fl > 1e-6) {
        fx /= fl; fy /= fl; fz /= fl;
    } else {
        fx = 0.0; fy = 0.0; fz = 1.0;
    }

    cx_w = (double)eye_p[0] + fx * d_cen;
    cy_w = (double)eye_p[1] + fy * d_cen;
    cz_w = (double)eye_p[2] + fz * d_cen;

    cx = cx_w * rx + cy_w * ry + cz_w * rz;
    cy = cx_w * vx + cy_w * vy + cz_w * vz;
    cz = cx_w * lx + cy_w * ly + cz_w * lz;

    texel = (2.0 * r_near) / (double)g_eff_near_size;
    cx = floor(cx / texel + 0.5) * texel;
    cy = floor(cy / texel + 0.5) * texel;

    inv_r     = 1.0 / r_near;
    inv_zspan = 1.0 / (2.0 * z_pad);

    m_near[0]  = rx * inv_r;  m_near[1]  = vx * inv_r;  m_near[2]  = lx * inv_zspan;            m_near[3]  = 0.0;
    m_near[4]  = ry * inv_r;  m_near[5]  = vy * inv_r;  m_near[6]  = ly * inv_zspan;            m_near[7]  = 0.0;
    m_near[8]  = rz * inv_r;  m_near[9]  = vz * inv_r;  m_near[10] = lz * inv_zspan;            m_near[11] = 0.0;
    m_near[12] = -cx * inv_r; m_near[13] = -cy * inv_r; m_near[14] = -(cz - z_pad) * inv_zspan; m_near[15] = 1.0;

    g_nc_rx  = (float)rx;  g_nc_ry  = (float)ry;  g_nc_rz  = (float)rz;
    g_nc_vx  = (float)vx;  g_nc_vy  = (float)vy;  g_nc_vz  = (float)vz;
    g_nc_arx = fabsf(g_nc_rx); g_nc_ary = fabsf(g_nc_ry); g_nc_arz = fabsf(g_nc_rz);
    g_nc_avx = fabsf(g_nc_vx); g_nc_avy = fabsf(g_nc_vy); g_nc_avz = fabsf(g_nc_vz);
    g_nc_cx  = (float)cx;  g_nc_cy  = (float)cy;  g_nc_r   = (float)r_near;
    return 1;
}

static int shcas_update_reproj(const float m_far_f[16], const double m_near[16],
                               double w_far, double h_far)
{
    double m_far[16], m_far_uv[16], m_near_uv[16], m_far_inv[16], t[16];
    float inv_n = 1.0f / (float)g_eff_near_size;
    int i, r, c;

    for (i = 0; i < 16; i++)
        m_far[i] = (double)m_far_f[i];

    mat4_to_uv(m_far_uv, m_far, w_far, h_far);
    mat4_to_uv(m_near_uv, m_near, (double)g_eff_near_size, (double)g_eff_near_size);

    for (i = 0; i < 16; i++) {
        g_shadow_info.m_near_uv[i] = (float)m_near_uv[i];
        g_shadow_info.m_far_uv[i]  = (float)m_far_uv[i];
    }
    g_shadow_info.near_size = g_eff_near_size;
    g_shadow_info.far_size  = (int)w_far;

    if (!mat4_inv(m_far_inv, m_far_uv))
        return 0;

    mat4_mul(t, m_far_inv, m_near_uv);

    /* c19..c22 = transposed T; c23 = (inv_n, inv_n, 0, 0); c24 = (-0.5, 0.48, 12.5, n_sz) */
    for (c = 0; c < 4; c++)
        for (r = 0; r < 4; r++)
            g_ps_c19_24[c * 4 + r] = (float)t[r * 4 + c];

    g_ps_c19_24[16] = inv_n;
    g_ps_c19_24[17] = inv_n;
    g_ps_c19_24[18] = 0.0f;
    g_ps_c19_24[19] = 0.0f;

    g_ps_c19_24[20] = -0.5f;
    g_ps_c19_24[21] =  0.48f;
    g_ps_c19_24[22] = 12.5f;
    g_ps_c19_24[23] = (float)g_eff_near_size;

    g_const_ready = 1;
    return 1;
}

/* ---- P2.3 Soft Shadow Constant Builder (c28..c30) ---- */
static void shcas_update_p2_consts(void)
{
    float inv_n = (g_eff_near_size > 0) ? (1.0f / (float)g_eff_near_size) : (1.0f / 4096.0f);
    float n_sz  = (g_eff_near_size > 0) ? (float)g_eff_near_size : 4096.0f;
    float amb_r = 0.0f, amb_g = 0.0f, amb_b = 0.0f;
    float base_a = -1.0f;

    if (g_va.gfx.dat_landscape_ptr) {
        const char *land = *(const char * const *)g_va.gfx.dat_landscape_ptr;
        if (sm5_is_valid_ptr(land)) {
            float a = *(const float *)(land + 0xD4);
            if (isfinite(a) && a >= 0.0f && a <= 2.0f)
                base_a = a;
        }
    }
    if (base_a < 0.0f && g_va.gfx.dat_stage_env_ptr) {
        const char *env = *(const char * const *)g_va.gfx.dat_stage_env_ptr;
        if (sm5_is_valid_ptr(env)) {
            float a = *(const float *)(env + 0x210);
            if (isfinite(a) && a >= 0.0f && a <= 2.0f)
                base_a = a;
        }
    }
    g_stat_lndb_base_a = (base_a >= 0.0f) ? base_a : 0.0f;

    if (p_soft_enable) {
        float clarity_f = gfx_fog_get_clarity_factor();
        float alpha_soft = 1.0f;
        float eff_alpha, eff_tint;
        void *mgr = g_va.fps.dat_shmgr_ptr ? *(void **)g_va.fps.dat_shmgr_ptr : NULL;

        if (!(clarity_f >= 0.0f)) clarity_f = 0.0f;
        if (clarity_f > 1.0f)     clarity_f = 1.0f;

        if (sm5_is_valid_ptr(mgr)) {
            const char *ctx = *(const char * const *)((const char *)mgr + 0x1C);
            if (sm5_is_valid_ptr(ctx)) {
                const float *amb = (const float *)(ctx + 0x20);
                if (shcas_f_finite(amb, 3)) {
                    amb_r = amb[0]; if (amb_r < 0.0f) amb_r = 0.0f; if (amb_r > 1.0f) amb_r = 1.0f;
                    amb_g = amb[1]; if (amb_g < 0.0f) amb_g = 0.0f; if (amb_g > 1.0f) amb_g = 1.0f;
                    amb_b = amb[2]; if (amb_b < 0.0f) amb_b = 0.0f; if (amb_b > 1.0f) amb_b = 1.0f;
                }
            }
        }

        if (base_a > 0.35f && clarity_f > 0.0f && p_soft_fog_asoft > 0.0f) {
            alpha_soft = 1.0f - p_soft_fog_asoft * clarity_f;
            if (alpha_soft < 0.65f) alpha_soft = 0.65f;
            if (alpha_soft > 1.0f)  alpha_soft = 1.0f;
        }
        eff_alpha = p_soft_lndb_alpha * alpha_soft;
        eff_tint  = p_soft_sky_tint + p_soft_fog_tint * clarity_f;
        if (eff_tint < 0.0f) eff_tint = 0.0f;
        if (eff_tint > 2.0f) eff_tint = 2.0f;

        g_p2_c28_30[0]  = p_soft_near_rad * inv_n;
        g_p2_c28_30[1]  = p_soft_far_rad;
        g_p2_c28_30[2]  = p_soft_pcss_gain;
        g_p2_c28_30[3]  = p_soft_near_min;

        g_p2_c28_30[4]  = amb_r * eff_tint;
        g_p2_c28_30[5]  = amb_g * eff_tint;
        g_p2_c28_30[6]  = amb_b * eff_tint;
        g_p2_c28_30[7]  = eff_alpha;

        g_p2_c28_30[8]  = inv_n;
        g_p2_c28_30[9]  = n_sz;
        g_p2_c28_30[10] = p_soft_slope_bias;
        g_p2_c28_30[11] = 0.0f;

        g_stat_eff_alpha = eff_alpha;
        g_stat_eff_tint  = eff_tint;
    } else {
        /* Live A/B bypass when booted with P2.3 shaders */
        g_p2_c28_30[0]  = 0.6f * inv_n;
        g_p2_c28_30[1]  = 0.4f;
        g_p2_c28_30[2]  = 0.0f;
        g_p2_c28_30[3]  = 1.0f;

        g_p2_c28_30[4]  = 0.0f;
        g_p2_c28_30[5]  = 0.0f;
        g_p2_c28_30[6]  = 0.0f;
        g_p2_c28_30[7]  = 1.0f;

        g_p2_c28_30[8]  = inv_n;
        g_p2_c28_30[9]  = n_sz;
        g_p2_c28_30[10] = 0.0f;
        g_p2_c28_30[11] = 0.0f;

        g_stat_eff_alpha = 1.0f;
        g_stat_eff_tint  = 0.0f;
    }
}

static void on_soft_param_changed(const sm5_param_t *p)
{
    (void)p;
    shcas_update_p2_consts();
}

/* ---- LNDB Terrain Shadow Atmospheric Fog Constants (c200..c209) ---- */
static int shcas_compute_scat_from_ctx(const char *ctx, float out[16])
{
    float amb_scale, esun, g, br[3], bm[3], scale[3], amb[4], f_att;
    const float *p_dir;
    uint32_t npt, k;
    const char *pt_arr;
    int ch;

    if (!sm5_is_valid_ptr(ctx))
        return 0;

    amb_scale = *(const float *)(ctx + 0x4C);
    br[0]     = *(const float *)(ctx + 0x50);
    br[1]     = *(const float *)(ctx + 0x54);
    br[2]     = *(const float *)(ctx + 0x58);
    esun      = *(const float *)(ctx + 0x5C);
    bm[0]     = *(const float *)(ctx + 0x60);
    bm[1]     = *(const float *)(ctx + 0x64);
    bm[2]     = *(const float *)(ctx + 0x68);
    g         = *(const float *)(ctx + 0x6C);
    if (!isfinite(amb_scale) || !isfinite(esun) || !isfinite(g) ||
        !shcas_f_finite(br, 3) || !shcas_f_finite(bm, 3))
        return 0;

    if (gfx_fog_is_active())
        gfx_fog_sync_lndb_scat_inputs(&amb_scale, br, &esun, bm, &g);

    p_dir = *(const float * const *)(ctx + 0x10);
    if (p_dir && !sm5_is_valid_ptr(p_dir + 4))
        p_dir = NULL;

    f_att = (1.0f - g) * (1.0f - g) * 0.07957746833562851f;
    for (ch = 0; ch < 3; ch++) {
        float s = bm[ch] + br[ch];
        out[8 + ch] = -s;
        if (s <= -1.1920928955078125e-5f || s >= 1.1920928955078125e-5f)
            scale[ch] = esun / s;
        else
            scale[ch] = s;
        if (p_dir && isfinite(p_dir[4 + ch]))
            scale[ch] *= p_dir[4 + ch];
        out[0 + ch] = br[ch] * 0.05968310311436653f * scale[ch];
        out[4 + ch] = bm[ch] * f_att * scale[ch];
    }
    out[3]  = g * -2.0f;
    out[7]  = g * g + 1.0f;
    out[11] = *(const float *)(ctx + 0x3C);

    memcpy(amb, ctx + 0x20, 16);
    if (!shcas_f_finite(amb, 4))
        return 0;
    npt    = *(const uint32_t *)(ctx + 0x0C);
    pt_arr = *(const char * const *)(ctx + 0x1C);
    if (npt > 0 && npt <= 64 && sm5_is_valid_ptr(pt_arr)) {
        for (k = 0; k < npt; k++) {
            const float *pc = (const float *)(pt_arr + k * 48u + 32u);
            if (shcas_f_finite(pc, 3)) {
                amb[0] += pc[0];
                amb[1] += pc[1];
                amb[2] += pc[2];
            }
        }
    }
    out[12] = amb[0] * amb_scale;
    out[13] = amb[1] * amb_scale;
    out[14] = amb[2] * amb_scale;
    out[15] = amb[3];

    if (gfx_fog_is_active())
        gfx_fog_sync_lndb_scat_post(out);

    return (shcas_f_finite(out, 16) && out[7] >= 0.0001f) ? 1 : 0;
}

static void shcas_upload_lndb_fog_consts(void *rawdev)
{
    const d3d_hub_orig_t *orig = d3d_hub_orig();
    float c[40]; /* 10 x float4 -> c200..c209 */
    void *mgr;
    char *p_mat, *blk_eye, *ctx, *land;
    int fog_en = 0, got_m = 0;
    float fog_start = 0.0f, fog_end = 0.0f;
    float cfog[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

    if (!rawdev || !orig || !orig->SetVSCF)
        return;

    /* Safe no-op default (ext=1 -> oT2=1, oT3=0) */
    memset(c, 0, sizeof(c));
    c[0] = 1.0f; c[5] = 1.0f; c[10] = 1.0f;
    c[15] = 1.0f;
    c[17] = -1.0f;
    c[31] = 1.0f;
    c[39] = 1.0f;

    mgr = g_va.fps.dat_shmgr_ptr ? *(void **)g_va.fps.dat_shmgr_ptr : NULL;
    if (sm5_is_valid_ptr(mgr)) {
        land = g_va.gfx.dat_landscape_ptr ? *(char **)g_va.gfx.dat_landscape_ptr : NULL;
        if (sm5_is_valid_ptr(land) && *(unsigned char *)(land + 0xF3) == 0) {
            float org[3];
            memcpy(org, land + 0xD8, 12);
            if (shcas_f_finite(org, 3)) {
                c[3]  = org[0];
                c[7]  = org[1];
                c[11] = org[2];
                got_m = 1;
            }
        }
        if (!got_m) {
            p_mat = *(char **)((char *)mgr + 0x44);
            if (sm5_is_valid_ptr(p_mat)) {
                float m[12];
                memcpy(m, p_mat + 64, 48);
                if (shcas_f_finite(m, 12))
                    memcpy(&c[0], m, 48);
            }
        }

        blk_eye = *(char **)((char *)mgr + 0x2C);
        if (sm5_is_valid_ptr(blk_eye)) {
            float e[4];
            memcpy(e, blk_eye + 0x60, 16);
            if (shcas_f_finite(e, 3)) {
                c[12] = e[0]; c[13] = e[1]; c[14] = e[2]; c[15] = 1.0f;
            }
        }

        ctx = *(char **)((char *)mgr + 0x1C);
        if (sm5_is_valid_ptr(ctx)) {
            float *p_dir = *(float **)(ctx + 0x10);
            if (sm5_is_valid_ptr(p_dir) && shcas_f_finite(p_dir, 3)) {
                c[16] = p_dir[0]; c[17] = p_dir[1]; c[18] = p_dir[2]; c[19] = 0.0f;
            } else if (g_va.fps.dat_subobj_alt_ptr) {
                void *alt = *(void **)g_va.fps.dat_subobj_alt_ptr;
                if (sm5_is_valid_ptr(alt)) {
                    void *mp = *(void **)((char *)alt + 0x14);
                    if (sm5_is_valid_ptr(mp)) {
                        const float *ld = (const float *)((char *)mp + SHCAS_OFF_MAP_LIGHTDIR);
                        if (shcas_f_finite(ld, 3)) {
                            c[16] = ld[0]; c[17] = ld[1]; c[18] = ld[2]; c[19] = 0.0f;
                        }
                    }
                }
            }

            if (*(unsigned char *)((char *)mgr + 0x80) != 0) {
                memcpy(cfog, ctx + 0x30, 16);
                fog_en    = *(int *)(ctx + 0x40);
                fog_start = *(float *)(ctx + 0x44);
                fog_end   = *(float *)(ctx + 0x48);
                if (!isfinite(fog_start) || !isfinite(fog_end) || !shcas_f_finite(cfog, 3))
                    fog_en = 0;
                else if (gfx_fog_is_active())
                    gfx_fog_sync_lndb_range(&fog_en, &fog_start, &fog_end, cfog);
            }
        }

        if (fog_en == 4) {
            float scat[16];
            int scat_ok = shcas_compute_scat_from_ctx(ctx, scat);
            if (!scat_ok) {
                memcpy(scat, (char *)mgr + 0x20C0, 64);
                scat_ok = (shcas_f_finite(scat, 16) && scat[7] >= 0.0001f);
            }
            if (fog_end > fog_start && scat_ok) {
                float inv = 1.0f / (fog_end - fog_start);
                c[20] = inv;
                c[21] = -fog_start * inv;
                c[22] = 0.0f;
                c[23] = 0.0f;
                memcpy(&c[24], scat, 64);
            }
        } else if (fog_en == 1) {
            if (fog_end > fog_start) {
                float inv = 1.0f / (fog_end - fog_start);
                c[20] = -inv;
                c[21] = fog_end * inv;
            } else {
                c[20] = 0.0f;
                c[21] = 1.0f;
            }
            c[22] = 1.0f;
            c[23] = 0.0f;
            c[36] = cfog[0]; c[37] = cfog[1]; c[38] = cfog[2]; c[39] = 1.0f;
        } else if (fog_en == 2) {
            if (fog_end > fog_start) {
                float inv = 1.0f / (fog_end - fog_start);
                c[20] = inv;
                c[21] = -fog_start * inv;
                c[32] = -2.99573227f;
                c[33] = -2.99573227f;
                c[34] = -2.99573227f;
            }
            c[36] = cfog[0]; c[37] = cfog[1]; c[38] = cfog[2]; c[39] = 1.0f;
        } else if (fog_en == 3) {
            if (fog_end > fog_start) {
                float denom = fog_end * fog_end - fog_start * fog_start;
                if (denom > 1e-6f) {
                    float inv = 1.0f / denom;
                    c[20] = inv;
                    c[21] = -(fog_start * fog_start) * inv;
                    c[23] = 1.0f;
                    c[32] = -2.99573227f;
                    c[33] = -2.99573227f;
                    c[34] = -2.99573227f;
                }
            }
            c[36] = cfog[0]; c[37] = cfog[1]; c[38] = cfog[2]; c[39] = 1.0f;
        }
    }

    orig->SetVSCF(rawdev, SHCAS_LNDB_VS_REG, c, 10);
    if (!g_fog_logged) {
        g_fog_logged = 1;
        SM5_LOGI("shcas", "LNDB shadow fog synced (mode=%d range=[%.0f..%.0f])",
                 fog_en, (double)fog_start, (double)fog_end);
    }
}

/* ---- Sampler State & Handle Tracking ---- */
static void shcas_init_sampler_state(void *rawdev)
{
    const d3d_hub_orig_t *orig = d3d_hub_orig();

    if (!rawdev || !orig || !orig->SetSS || g_sampler_init_dev == rawdev)
        return;

    /* POINT + BORDER(white) required for RGB-packed 24-bit depth map */
    orig->SetSS(rawdev, SHCAS_NEAR_STAGE, 1, 4);           /* ADDRESSU = BORDER */
    orig->SetSS(rawdev, SHCAS_NEAR_STAGE, 2, 4);           /* ADDRESSV = BORDER */
    orig->SetSS(rawdev, SHCAS_NEAR_STAGE, 3, 4);           /* ADDRESSW = BORDER */
    orig->SetSS(rawdev, SHCAS_NEAR_STAGE, 4, 0xFFFFFFFFu); /* BORDERCOLOR = 1.0 */
    orig->SetSS(rawdev, SHCAS_NEAR_STAGE, 5, 1);           /* MAGFILTER = POINT */
    orig->SetSS(rawdev, SHCAS_NEAR_STAGE, 6, 1);           /* MINFILTER = POINT */
    orig->SetSS(rawdev, SHCAS_NEAR_STAGE, 7, 0);           /* MIPFILTER = NONE  */
    orig->SetSS(rawdev, SHCAS_NEAR_STAGE, 8, 0);           /* MIPLODBIAS = 0    */
    orig->SetSS(rawdev, SHCAS_NEAR_STAGE, 10, 1);          /* MAXANISOTROPY = 1 */
    orig->SetSS(rawdev, SHCAS_NEAR_STAGE, 11, 0);          /* SRGBTEXTURE = 0   */
    g_sampler_init_dev = rawdev;
}

static void shcas_handle_add(void **arr, int *cnt, void *h)
{
    static uint32_t s_evict_cursor = 0;
    static int s_sat_warned = 0;
    int i;
    if (!h)
        return;
    for (i = 0; i < *cnt; i++) {
        if (arr[i] == h)
            return;
    }
    if (*cnt < SHCAS_MAX_HANDLES) {
        arr[(*cnt)++] = h;
    } else {
        if (!s_sat_warned) {
            s_sat_warned = 1;
            SM5_LOGW("shcas", "Shader handle table saturated (%d) -> ring-evicting oldest slots",
                     SHCAS_MAX_HANDLES);
        }
        arr[s_evict_cursor % (uint32_t)SHCAS_MAX_HANDLES] = h;
        s_evict_cursor++;
    }
}

static void shcas_handle_remove(void **arr, int *cnt, void *h)
{
    int i;
    for (i = 0; i < *cnt; i++) {
        if (arr[i] == h) {
            arr[i] = arr[--(*cnt)];
            return;
        }
    }
}

/* ---- Precompiled Shader Selection ---- */
static const DWORD *shcas_pick_ps_bytecode(int idx)
{
    if (g_cascade_active) {
        if (g_p2_boot && idx < 5) {
            switch (idx) {
            case 0: return g_fog_active ? k_shcas_p2_c363_fog : k_shcas_p2_c363_nofog;
            case 1: return k_shcas_p2_9fb4;
            case 2: return k_shcas_p2_d796;
            case 3: return k_shcas_p2_e6b8;
            case 4: return k_shcas_p2_d672;
            default: break;
            }
        }
        switch (idx) {
        case 0: return g_fog_active ? k_shcas_ps_c363_dual_fog : k_shcas_ps_c363_dual_nofog;
        case 1: return k_shcas_ps_9fb4_dual;
        case 2: return k_shcas_ps_d796_dual;
        case 3: return k_shcas_ps_e6b8_dual;
        case 4: return k_shcas_ps_d672_dual;
        case 5: return k_shcas_ps_53a4_dual;
        default: return NULL;
        }
    }
    if (g_fog_active && idx == 0)
        return k_shcas_ps_c363_far_fog;
    return NULL;
}

/* ---- D3D Hub Callbacks ---- */
static void shcas_hub_on_device_created(void *ksg_dev, void *rawdev)
{
    (void)ksg_dev;
    (void)rawdev;
    g_ps_handle_count  = 0;
    g_vs_handle_count  = 0;
    g_fog_logged       = 0;
    g_sampler_init_dev = NULL;
    g_const_ready      = 0;
    g_near_raw_tex     = NULL;
    memset(&g_shadow_info, 0, sizeof(g_shadow_info));
}

static void shcas_hub_on_pre_reset(void *ksg_dev, int b_full)
{
    (void)ksg_dev;
    (void)b_full;
    g_sampler_init_dev = NULL;
    g_const_ready      = 0;
    g_near_raw_tex     = NULL;
    memset(&g_shadow_info, 0, sizeof(g_shadow_info));
}

static void shcas_hub_on_post_reset(void *ksg_dev)
{
    (void)ksg_dev;
    g_sampler_init_dev = NULL;
    g_const_ready      = 0;
    g_near_raw_tex     = NULL;
    memset(&g_shadow_info, 0, sizeof(g_shadow_info));
}

static const DWORD *shcas_hub_intercept_vs(DWORD crc, const DWORD *bc, DWORD len, int *out_tag)
{
    (void)bc;
    (void)len;
    if (g_fog_active && crc == SHCAS_LNDB_VS_CRC) {
        if (out_tag) *out_tag = 1;
        return k_shcas_vs_lndb_fog;
    }
    return NULL;
}

static void shcas_hub_on_vs_created(void *handle, DWORD crc, const DWORD *orig_bc,
                                    DWORD orig_len, int replaced_tag)
{
    (void)crc;
    (void)orig_bc;
    (void)orig_len;
    if (replaced_tag == 1) {
        shcas_handle_add(g_vs_handles, &g_vs_handle_count, handle);
        g_vs_replaced++;
        if (g_vs_replaced <= 2)
            SM5_LOGI("shcas", "Replaced LNDB VS 0x%08X (#%u, active=%d)",
                     SHCAS_LNDB_VS_CRC, g_vs_replaced, g_vs_handle_count);
    } else if (g_fog_active) {
        shcas_handle_remove(g_vs_handles, &g_vs_handle_count, handle);
    }
}

static void shcas_hub_on_set_vs(void *rawdev, void *handle)
{
    int i;
    if (!handle || !g_fog_active || g_vs_handle_count <= 0)
        return;
    for (i = 0; i < g_vs_handle_count; i++) {
        if (g_vs_handles[i] == handle) {
            shcas_upload_lndb_fog_consts(rawdev);
            return;
        }
    }
}

static const DWORD *shcas_hub_intercept_ps(DWORD crc, const DWORD *bc, DWORD len, int *out_tag)
{
    int i;
    (void)bc;
    (void)len;

    if (g_cascade_active) {
        for (i = 0; i < SHCAS_NUM_PS; i++) {
            if (g_ps_table[i].crc == crc && (p_ps_mask & (1 << g_ps_table[i].bit))) {
                const DWORD *rep = shcas_pick_ps_bytecode(i);
                if (rep) {
                    if (out_tag) *out_tag = i;
                    return rep;
                }
                break;
            }
        }
    } else if (g_fog_active && crc == g_ps_table[0].crc) {
        const DWORD *rep = shcas_pick_ps_bytecode(0);
        if (rep) {
            if (out_tag) *out_tag = 0;
            return rep;
        }
    }
    return NULL;
}

static void shcas_hub_on_ps_created(void *handle, DWORD crc, const DWORD *orig_bc,
                                    DWORD orig_len, int replaced_tag)
{
    (void)crc;
    (void)orig_bc;
    (void)orig_len;
    if (replaced_tag >= 0 && replaced_tag < SHCAS_NUM_PS) {
        if (g_cascade_active)
            shcas_handle_add(g_ps_handles, &g_ps_handle_count, handle);
        g_ps_table[replaced_tag].replaced++;
        if (g_ps_table[replaced_tag].replaced <= 2)
            SM5_LOGI("shcas", "Replaced PS %s (#%u, active=%d, p2=%d, fog=%d)",
                     g_ps_table[replaced_tag].name, g_ps_table[replaced_tag].replaced,
                     g_ps_handle_count, (g_p2_boot && replaced_tag < 5) ? 1 : 0,
                     (replaced_tag == 0 && g_fog_active) ? 1 : 0);
    } else if (g_cascade_active) {
        shcas_handle_remove(g_ps_handles, &g_ps_handle_count, handle);
    }
}

static void shcas_hub_on_set_ps(void *rawdev, void *handle)
{
    const d3d_hub_orig_t *orig;
    int i;

    if (!handle || !g_const_ready || g_ps_handle_count <= 0)
        return;

    for (i = 0; i < g_ps_handle_count; i++) {
        if (g_ps_handles[i] == handle) {
            orig = d3d_hub_orig();
            if (orig && orig->SetPSCF) {
                orig->SetPSCF(rawdev, 19, g_ps_c19_24, 6);
                if (g_p2_boot)
                    orig->SetPSCF(rawdev, 28, g_p2_c28_30, 3);
            }
            if (g_near_raw_tex && orig && orig->SetTex) {
                shcas_init_sampler_state(rawdev);
                orig->SetTex(rawdev, SHCAS_NEAR_STAGE, g_near_raw_tex);
            }
            return;
        }
    }
}

/* ---- Near RT/DS Late Allocation (tail of RG_Scene_InitShadowResources_R22) ---- */
void __attribute__((used, noinline, force_align_arg_pointer))
shcas_late_alloc_c(void)
{
    void *dev = g_va.d3d.dat_dx9dev_ptr ? *(void **)g_va.d3d.dat_dx9dev_ptr : NULL;
    void *near_tex, *near_surf;

    if (!g_cascade_active || !sm5_is_valid_ptr(dev))
        return;

    /* Release old Near RT before allocating new one on the same device to avoid 2x VRAM peak. */
    if (g_ksg_dev && dev != g_ksg_dev) {
        g_near_tex  = NULL;
        g_near_surf = NULL;
    } else {
        if (g_near_tex) {
            void *old = g_near_tex;
            g_near_tex = NULL;
            shcas_release_ksg_obj(old);
        }
        if (g_near_surf) {
            void *old = g_near_surf;
            g_near_surf = NULL;
            shcas_release_ksg_obj(old);
        }
    }
    g_ksg_dev = dev;

    near_tex  = shcas_texcreate_call(dev, g_eff_near_size, g_eff_near_size, 1, 1, 0);
    near_surf = shcas_surface_create(dev, g_eff_near_size, g_eff_near_size);

    if (!near_tex || !near_surf) {
        SM5_LOGW("shcas", "Near RT alloc failed (gen=%u tex=%p surf=%p size=%d) -> releasing partial",
                 g_alloc_gen + 1u, near_tex, near_surf, g_eff_near_size);
        if (near_tex) {
            shcas_release_ksg_obj(near_tex);
            near_tex = NULL;
        }
        if (near_surf) {
            shcas_release_ksg_obj(near_surf);
            near_surf = NULL;
        }
    }

    g_near_tex     = near_tex;
    g_near_surf    = near_surf;
    g_const_ready  = 0;
    g_have_m_near  = 0;
    g_near_raw_tex = NULL;
    memset(&g_shadow_info, 0, sizeof(g_shadow_info));
    g_bind_logged  = 0;
    g_alloc_gen++;

    if (near_tex && near_surf) {
        SM5_LOGI("shcas", "Near RT allocated (gen=%u %dx%d R=%.0f Dc=%.0f Zpad=%.0f p2=%d)",
                 g_alloc_gen, g_eff_near_size, g_eff_near_size,
                 (double)p_near_radius, (double)p_near_offset, (double)p_near_zpad, g_p2_boot);
    }
}

/* ---- Near & Far Shadow Pass Culling ---- */
static int shcas_ensure_stage_buf(uint32_t need_pairs)
{
    uint32_t cap;
    DWORD *buf;

    if (need_pairs <= g_stage_prim_cap && g_stage_prim_buf)
        return 1;
    if (need_pairs > SHCAS_CULL_MAX_CAP)
        return 0;

    cap = g_stage_prim_cap ? g_stage_prim_cap : SHCAS_CULL_INIT_CAP;
    while (cap < need_pairs)
        cap <<= 1;
    if (cap > SHCAS_CULL_MAX_CAP)
        cap = SHCAS_CULL_MAX_CAP;

    buf = (DWORD *)VirtualAlloc(NULL, (SIZE_T)cap * 8u,
                                MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buf)
        return 0;
    if (g_stage_prim_buf)
        VirtualFree(g_stage_prim_buf, 0, MEM_RELEASE);
    g_stage_prim_buf = buf;
    g_stage_prim_cap = cap;
    return 1;
}

static int shcas_ensure_ucull_buf(shcas_ucull_slot_t *s, uint32_t need_pairs)
{
    uint32_t cap;
    DWORD *buf;

    if (need_pairs <= s->cap && s->buf)
        return 1;
    if (need_pairs > SHCAS_UCULL_MAX_CAP)
        return 0;

    cap = s->cap ? s->cap : SHCAS_UCULL_INIT_CAP;
    while (cap < need_pairs)
        cap <<= 1;
    if (cap > SHCAS_UCULL_MAX_CAP)
        cap = SHCAS_UCULL_MAX_CAP;

    buf = (DWORD *)VirtualAlloc(NULL, (SIZE_T)cap * 8u,
                                MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buf)
        return 0;
    if (s->buf)
        VirtualFree(s->buf, 0, MEM_RELEASE);
    s->buf = buf;
    s->cap = cap;
    return 1;
}

static int shcas_near_stage_hit(DWORD e1_raw, float r_limit)
{
    const void *slot1c = (const void *)(uintptr_t)e1_raw;
    const char *obj;
    const float *bb;
    float minx, miny, minz, maxx, maxy, maxz;
    float mx, my, mz, hx, hy, hz, pr, hr, pu, hu;

    if (!sm5_is_valid_ptr(slot1c))
        return 1;
    obj = *(const char * const *)slot1c;
    if (!sm5_is_valid_ptr(obj))
        return 1;

    bb = (const float *)(obj + SHCAS_OFF_OBJ_AABB);
    minx = bb[0]; miny = bb[1]; minz = bb[2];
    maxx = bb[4]; maxy = bb[5]; maxz = bb[6];

    if (!isfinite(minx) || !isfinite(miny) || !isfinite(minz) ||
        !isfinite(maxx) || !isfinite(maxy) || !isfinite(maxz) ||
        minx > maxx || miny > maxy || minz > maxz)
        return 1;
    if (minx == 0.0f && maxx == 0.0f && miny == 0.0f && maxy == 0.0f && minz == 0.0f && maxz == 0.0f)
        return 1;

    mx = 0.5f * (minx + maxx);
    my = 0.5f * (miny + maxy);
    mz = 0.5f * (minz + maxz);
    hx = 0.5f * (maxx - minx);
    hy = 0.5f * (maxy - miny);
    hz = 0.5f * (maxz - minz);

    pr = mx * g_nc_rx + my * g_nc_ry + mz * g_nc_rz - g_nc_cx;
    hr = hx * g_nc_arx + hy * g_nc_ary + hz * g_nc_arz;
    if (fabsf(pr) > r_limit + hr)
        return 0;

    pu = mx * g_nc_vx + my * g_nc_vy + mz * g_nc_vz - g_nc_cy;
    hu = hx * g_nc_avx + hy * g_nc_avy + hz * g_nc_avz;
    if (fabsf(pu) > r_limit + hu)
        return 0;

    return 1;
}

static int shcas_near_unit_hit(DWORD e1_raw, float r_limit)
{
    const void *slot1c = (const void *)(uintptr_t)e1_raw;
    const float *m44;
    float px, py, pz, pr, pu;

    if (!sm5_is_valid_ptr(slot1c))
        return 1;
    m44 = *(const float * const *)slot1c;
    if (!sm5_is_valid_ptr(m44))
        return 1;

    px = m44[12]; py = m44[13]; pz = m44[14];
    if (!isfinite(px) || !isfinite(py) || !isfinite(pz))
        return 1;

    pr = px * g_nc_rx + py * g_nc_ry + pz * g_nc_rz - g_nc_cx;
    if (fabsf(pr) > r_limit)
        return 0;

    pu = px * g_nc_vx + py * g_nc_vy + pz * g_nc_vz - g_nc_cy;
    if (fabsf(pu) > r_limit)
        return 0;

    return 1;
}

static void shcas_near_stage_cull_begin(int view)
{
    char *scene, *coord;
    DWORD *src, *dst;
    uint32_t n_a, n_b, used_a, used_b, tot, i;
    uint32_t keep_a = 0, keep_b = 0;
    float r_limit;

    g_stage_cull_active = 0;
    if (!p_near_stage_cull || (view != 0 && view != 1) || !g_va.gfx.dat_scene_ptr || !g_va.gfx.vft_stage_coord)
        return;

    scene = *(char **)g_va.gfx.dat_scene_ptr;
    if (!sm5_is_valid_ptr(scene))
        return;

    coord = scene + SHCAS_OFF_SCENE_COORD4 + (uint32_t)view * SHCAS_STRIDE_SCENE_VIEW;
    if (*(const uintptr_t *)coord != g_va.gfx.vft_stage_coord)
        return;

    used_a = *(const uint32_t *)(coord + SHCAS_OFF_COORD_USED_A);
    used_b = *(const uint32_t *)(coord + SHCAS_OFF_COORD_USED_B);
    if (used_a != 0 || used_b != 0)
        return;

    n_a = *(const uint32_t *)(coord + SHCAS_OFF_COORD_N_PRIMA);
    n_b = *(const uint32_t *)(coord + SHCAS_OFF_COORD_N_PRIMB);
    tot = n_a + n_b;
    if (tot == 0 || tot < n_a)
        return;

    src = *(DWORD **)(coord + SHCAS_OFF_COORD_PRIM_ARR);
    if (!sm5_is_valid_ptr(src) || !shcas_ensure_stage_buf(tot))
        return;

    r_limit = g_nc_r + p_near_stage_pad;
    dst = g_stage_prim_buf;

    for (i = 0; i < n_a; i++) {
        DWORD e0 = src[i * 2u], e1 = src[i * 2u + 1u];
        if (shcas_near_stage_hit(e1, r_limit)) {
            dst[keep_a * 2u] = e0;
            dst[keep_a * 2u + 1u] = e1;
            keep_a++;
        }
    }
    for (i = 0; i < n_b; i++) {
        uint32_t idx = n_a + i;
        DWORD e0 = src[idx * 2u], e1 = src[idx * 2u + 1u];
        if (shcas_near_stage_hit(e1, r_limit)) {
            uint32_t out_idx = keep_a + keep_b;
            dst[out_idx * 2u] = e0;
            dst[out_idx * 2u + 1u] = e1;
            keep_b++;
        }
    }

    g_stage_cull_coord = coord;
    g_stage_orig_arr   = src;
    g_stage_orig_a     = n_a;
    g_stage_orig_b     = n_b;
    *(DWORD **)(coord + SHCAS_OFF_COORD_PRIM_ARR) = dst;
    *(uint32_t *)(coord + SHCAS_OFF_COORD_N_PRIMA) = keep_a;
    *(uint32_t *)(coord + SHCAS_OFF_COORD_N_PRIMB) = keep_b;
    g_stage_cull_active = 1;
}

static void shcas_near_ucull_one(shcas_ucull_slot_t *s, char *coord, uintptr_t expect_vt,
                                 float r_limit, uint32_t *out_keep, uint32_t *out_tot)
{
    DWORD *src, *dst;
    uint32_t n_a, n_b, used_a, used_b, tot, i;
    uint32_t keep_a = 0, keep_b = 0;

    s->active = 0;
    s->coord  = NULL;
    if (!expect_vt || !sm5_is_valid_ptr(coord) || *(const uintptr_t *)coord != expect_vt)
        return;

    used_a = *(const uint32_t *)(coord + SHCAS_OFF_COORD_USED_A);
    used_b = *(const uint32_t *)(coord + SHCAS_OFF_COORD_USED_B);
    if (used_a != 0 || used_b != 0)
        return;

    n_a = *(const uint32_t *)(coord + SHCAS_OFF_COORD_N_PRIMA);
    n_b = *(const uint32_t *)(coord + SHCAS_OFF_COORD_N_PRIMB);
    tot = n_a + n_b;
    if (tot == 0 || tot < n_a)
        return;

    src = *(DWORD **)(coord + SHCAS_OFF_COORD_PRIM_ARR);
    if (!sm5_is_valid_ptr(src) || !shcas_ensure_ucull_buf(s, tot))
        return;

    dst = s->buf;
    for (i = 0; i < n_a; i++) {
        DWORD e0 = src[i * 2u], e1 = src[i * 2u + 1u];
        if (shcas_near_unit_hit(e1, r_limit)) {
            dst[keep_a * 2u] = e0;
            dst[keep_a * 2u + 1u] = e1;
            keep_a++;
        }
    }
    for (i = 0; i < n_b; i++) {
        uint32_t idx = n_a + i;
        DWORD e0 = src[idx * 2u], e1 = src[idx * 2u + 1u];
        if (shcas_near_unit_hit(e1, r_limit)) {
            uint32_t out_idx = keep_a + keep_b;
            dst[out_idx * 2u] = e0;
            dst[out_idx * 2u + 1u] = e1;
            keep_b++;
        }
    }

    s->coord    = coord;
    s->orig_arr = src;
    s->orig_a   = n_a;
    s->orig_b   = n_b;
    *(DWORD **)(coord + SHCAS_OFF_COORD_PRIM_ARR) = dst;
    *(uint32_t *)(coord + SHCAS_OFF_COORD_N_PRIMA) = keep_a;
    *(uint32_t *)(coord + SHCAS_OFF_COORD_N_PRIMB) = keep_b;
    s->active = 1;

    *out_keep += keep_a + keep_b;
    *out_tot  += tot;
}

static void shcas_near_unit_cull_begin(int view)
{
    char *act_mgr, *comp;
    uint32_t keep = 0, tot = 0;
    float r_limit;

    g_ucull_slots[0].active = 0;
    g_ucull_slots[1].active = 0;
    if (!p_near_unit_cull || (view != 0 && view != 1) || !g_va.gfx.dat_action_mgr_ptr) {
        g_ucull_last_keep = 0;
        g_ucull_last_tot  = 0;
        return;
    }

    act_mgr = *(char **)g_va.gfx.dat_action_mgr_ptr;
    if (!sm5_is_valid_ptr(act_mgr))
        return;
    comp = *(char **)(act_mgr + SHCAS_OFF_ACTMGR_COMP);
    if (!sm5_is_valid_ptr(comp))
        return;

    r_limit = g_nc_r + (p_near_unit_pad >= 0.0f ? p_near_unit_pad : 600.0f);
    shcas_near_ucull_one(&g_ucull_slots[0],
                         comp + SHCAS_OFF_COMP_SCLOTH + (uint32_t)view * SHCAS_STRIDE_COMP_VIEW,
                         g_va.fps.vft_shadow_coord_cloth, r_limit, &keep, &tot);
    shcas_near_ucull_one(&g_ucull_slots[1],
                         comp + SHCAS_OFF_COMP_SNORMAL + (uint32_t)view * SHCAS_STRIDE_COMP_VIEW,
                         g_va.fps.vft_shadow_coord_normal, r_limit, &keep, &tot);

    g_ucull_last_keep = keep;
    g_ucull_last_tot  = tot;
}

static void shcas_cull_restore(void)
{
    int k;
    for (k = 0; k < 2; k++) {
        shcas_ucull_slot_t *s = &g_ucull_slots[k];
        if (!s->active || !s->coord)
            continue;
        *(void **)(s->coord + SHCAS_OFF_COORD_PRIM_ARR) = s->orig_arr;
        *(uint32_t *)(s->coord + SHCAS_OFF_COORD_N_PRIMA) = s->orig_a;
        *(uint32_t *)(s->coord + SHCAS_OFF_COORD_N_PRIMB) = s->orig_b;
        s->active = 0;
        s->coord  = NULL;
    }
    if (g_stage_cull_active && g_stage_cull_coord) {
        *(void **)(g_stage_cull_coord + SHCAS_OFF_COORD_PRIM_ARR) = g_stage_orig_arr;
        *(uint32_t *)(g_stage_cull_coord + SHCAS_OFF_COORD_N_PRIMA) = g_stage_orig_a;
        *(uint32_t *)(g_stage_cull_coord + SHCAS_OFF_COORD_N_PRIMB) = g_stage_orig_b;
        g_stage_cull_active = 0;
        g_stage_cull_coord  = NULL;
    }
}

static int shcas_far_stage_hit(DWORD e1_raw)
{
    const void *slot1c = (const void *)(uintptr_t)e1_raw;
    const char *obj;
    const float *bb;
    float minx, miny, minz, maxx, maxy, maxz;
    float mx, my, mz, hx, hy, hz, df, hf;

    if (!sm5_is_valid_ptr(slot1c)) return 1;
    obj = *(const char * const *)slot1c;
    if (!sm5_is_valid_ptr(obj)) return 1;
    bb = (const float *)(obj + SHCAS_OFF_OBJ_AABB);
    minx = bb[0]; miny = bb[1]; minz = bb[2];
    maxx = bb[4]; maxy = bb[5]; maxz = bb[6];
    if (!isfinite(minx) || !isfinite(miny) || !isfinite(minz) ||
        !isfinite(maxx) || !isfinite(maxy) || !isfinite(maxz) ||
        minx > maxx || miny > maxy || minz > maxz)
        return 1;
    if (minx == 0.0f && maxx == 0.0f && miny == 0.0f && maxy == 0.0f && minz == 0.0f && maxz == 0.0f)
        return 1;

    mx = 0.5f * (minx + maxx) - g_fc_ex;
    my = 0.5f * (miny + maxy) - g_fc_ey;
    mz = 0.5f * (minz + maxz) - g_fc_ez;
    hx = 0.5f * (maxx - minx);
    hy = 0.5f * (maxy - miny);
    hz = 0.5f * (maxz - minz);

    df = mx * g_fc_fx + my * g_fc_fy + mz * g_fc_fz;
    hf = hx * g_fc_afx + hy * g_fc_afy + hz * g_fc_afz;
    if (df + hf < -8000.0f)
        return 0;
    return 1;
}

static int shcas_far_unit_hit(DWORD e1_raw)
{
    const void *slot1c = (const void *)(uintptr_t)e1_raw;
    const float *m44;
    float dx, dy, dz, d2, df;

    if (!sm5_is_valid_ptr(slot1c)) return 1;
    m44 = *(const float * const *)slot1c;
    if (!sm5_is_valid_ptr(m44)) return 1;

    dx = m44[12] - g_fc_ex;
    dy = m44[13] - g_fc_ey;
    dz = m44[14] - g_fc_ez;
    if (!isfinite(dx) || !isfinite(dy) || !isfinite(dz))
        return 1;

    d2 = dx * dx + dy * dy + dz * dz;
    if (g_fc_udist2 > 0.0f && d2 > g_fc_udist2)
        return 0;
    df = dx * g_fc_fx + dy * g_fc_fy + dz * g_fc_fz;
    if (df < -2200.0f)
        return 0;
    return 1;
}

static void shcas_far_ucull_one(shcas_ucull_slot_t *s, char *coord, uintptr_t expect_vt)
{
    DWORD *src, *dst;
    uint32_t n_a, n_b, used_a, used_b, tot, i;
    uint32_t keep_a = 0, keep_b = 0;

    s->active = 0;
    s->coord  = NULL;
    if (!expect_vt || !sm5_is_valid_ptr(coord) || *(const uintptr_t *)coord != expect_vt)
        return;

    used_a = *(const uint32_t *)(coord + SHCAS_OFF_COORD_USED_A);
    used_b = *(const uint32_t *)(coord + SHCAS_OFF_COORD_USED_B);
    if (used_a != 0 || used_b != 0)
        return;

    n_a = *(const uint32_t *)(coord + SHCAS_OFF_COORD_N_PRIMA);
    n_b = *(const uint32_t *)(coord + SHCAS_OFF_COORD_N_PRIMB);
    tot = n_a + n_b;
    if (tot == 0 || tot < n_a)
        return;

    src = *(DWORD **)(coord + SHCAS_OFF_COORD_PRIM_ARR);
    if (!sm5_is_valid_ptr(src) || !shcas_ensure_ucull_buf(s, tot))
        return;

    dst = s->buf;
    for (i = 0; i < n_a; i++) {
        DWORD e0 = src[i * 2u], e1 = src[i * 2u + 1u];
        if (shcas_far_unit_hit(e1)) {
            dst[keep_a * 2u] = e0; dst[keep_a * 2u + 1u] = e1; keep_a++;
        }
    }
    for (i = 0; i < n_b; i++) {
        uint32_t idx = n_a + i;
        DWORD e0 = src[idx * 2u], e1 = src[idx * 2u + 1u];
        if (shcas_far_unit_hit(e1)) {
            uint32_t out_idx = keep_a + keep_b;
            dst[out_idx * 2u] = e0; dst[out_idx * 2u + 1u] = e1; keep_b++;
        }
    }

    s->coord = coord; s->orig_arr = src; s->orig_a = n_a; s->orig_b = n_b;
    *(DWORD **)(coord + SHCAS_OFF_COORD_PRIM_ARR) = dst;
    *(uint32_t *)(coord + SHCAS_OFF_COORD_N_PRIMA) = keep_a;
    *(uint32_t *)(coord + SHCAS_OFF_COORD_N_PRIMB) = keep_b;
    s->active = 1;
}

static void shcas_far_cull_begin(int view)
{
    void *alt, *mapper;
    const float *eye_p, *look_p;
    float fx, fy, fz, fl;
    char *scene, *coord, *act_mgr, *comp;

    g_stage_cull_active     = 0;
    g_ucull_slots[0].active = 0;
    g_ucull_slots[1].active = 0;
    if (!p_far_cull || (view != 0 && view != 1) || !g_va.fps.dat_subobj_alt_ptr)
        return;

    alt = *(void **)g_va.fps.dat_subobj_alt_ptr;
    if (!sm5_is_valid_ptr(alt)) return;
    mapper = *(void **)((char *)alt + 0x14);
    if (!sm5_is_valid_ptr(mapper)) return;

    eye_p  = (const float *)((const char *)mapper + SHCAS_OFF_MAP_EYE);
    look_p = (const float *)((const char *)mapper + SHCAS_OFF_MAP_LOOK);
    fx = look_p[0] - eye_p[0];
    fy = look_p[1] - eye_p[1];
    fz = look_p[2] - eye_p[2];
    fl = sqrtf(fx * fx + fy * fy + fz * fz);
    if (fl < 1e-4f) return;

    g_fc_ex = eye_p[0]; g_fc_ey = eye_p[1]; g_fc_ez = eye_p[2];
    g_fc_fx = fx / fl;  g_fc_fy = fy / fl;  g_fc_fz = fz / fl;
    g_fc_afx = fabsf(g_fc_fx); g_fc_afy = fabsf(g_fc_fy); g_fc_afz = fabsf(g_fc_fz);
    g_fc_udist2 = (p_far_unit_dist > 0.0f) ? (p_far_unit_dist * p_far_unit_dist) : 0.0f;

    /* 1) Stage behind-camera cull */
    if (g_va.gfx.dat_scene_ptr && g_va.gfx.vft_stage_coord) {
        scene = *(char **)g_va.gfx.dat_scene_ptr;
        if (sm5_is_valid_ptr(scene)) {
            coord = scene + SHCAS_OFF_SCENE_COORD4 + (uint32_t)view * SHCAS_STRIDE_SCENE_VIEW;
            if (*(const uintptr_t *)coord == g_va.gfx.vft_stage_coord &&
                *(const uint32_t *)(coord + SHCAS_OFF_COORD_USED_A) == 0u &&
                *(const uint32_t *)(coord + SHCAS_OFF_COORD_USED_B) == 0u) {
                uint32_t n_a = *(const uint32_t *)(coord + SHCAS_OFF_COORD_N_PRIMA);
                uint32_t n_b = *(const uint32_t *)(coord + SHCAS_OFF_COORD_N_PRIMB);
                uint32_t tot = n_a + n_b;
                DWORD *src = *(DWORD **)(coord + SHCAS_OFF_COORD_PRIM_ARR);
                if (tot > 0u && tot >= n_a && sm5_is_valid_ptr(src) && shcas_ensure_stage_buf(tot)) {
                    DWORD *dst = g_stage_prim_buf;
                    uint32_t i, keep_a = 0, keep_b = 0;
                    for (i = 0; i < n_a; i++) {
                        DWORD e0 = src[i * 2u], e1 = src[i * 2u + 1u];
                        if (shcas_far_stage_hit(e1)) {
                            dst[keep_a * 2u] = e0; dst[keep_a * 2u + 1u] = e1; keep_a++;
                        }
                    }
                    for (i = 0; i < n_b; i++) {
                        uint32_t idx = n_a + i;
                        DWORD e0 = src[idx * 2u], e1 = src[idx * 2u + 1u];
                        if (shcas_far_stage_hit(e1)) {
                            uint32_t out_idx = keep_a + keep_b;
                            dst[out_idx * 2u] = e0; dst[out_idx * 2u + 1u] = e1; keep_b++;
                        }
                    }
                    g_stage_cull_coord = coord; g_stage_orig_arr = src;
                    g_stage_orig_a = n_a; g_stage_orig_b = n_b;
                    *(DWORD **)(coord + SHCAS_OFF_COORD_PRIM_ARR) = dst;
                    *(uint32_t *)(coord + SHCAS_OFF_COORD_N_PRIMA) = keep_a;
                    *(uint32_t *)(coord + SHCAS_OFF_COORD_N_PRIMB) = keep_b;
                    g_stage_cull_active = 1;
                }
            }
        }
    }

    /* 2) Dynamic units distance + behind-camera cull */
    if (g_va.gfx.dat_action_mgr_ptr) {
        act_mgr = *(char **)g_va.gfx.dat_action_mgr_ptr;
        if (sm5_is_valid_ptr(act_mgr)) {
            comp = *(char **)(act_mgr + SHCAS_OFF_ACTMGR_COMP);
            if (sm5_is_valid_ptr(comp)) {
                shcas_far_ucull_one(&g_ucull_slots[0],
                                    comp + SHCAS_OFF_COMP_SCLOTH + (uint32_t)view * SHCAS_STRIDE_COMP_VIEW,
                                    g_va.fps.vft_shadow_coord_cloth);
                shcas_far_ucull_one(&g_ucull_slots[1],
                                    comp + SHCAS_OFF_COMP_SNORMAL + (uint32_t)view * SHCAS_STRIDE_COMP_VIEW,
                                    g_va.fps.vft_shadow_coord_normal);
            }
        }
    }
}

/* ---- Dual Shadow Pass Orchestration ---- */
static int shcas_pass_begin(int view)
{
    void *alt, *mapper;
    uintptr_t vt;
    double m_near[16];
    float  m_near_f[16];
    int i;

    if (!g_cascade_active || g_pass_active || !g_near_tex || !g_near_surf ||
        !g_va.fps.dat_subobj_alt_ptr)
        return 0;

    alt = *(void **)g_va.fps.dat_subobj_alt_ptr;
    if (!sm5_is_valid_ptr(alt))
        return 0;
    mapper = *(void **)((char *)alt + 0x14);
    if (!sm5_is_valid_ptr(mapper))
        return 0;
    vt = *(const uintptr_t *)mapper;
    if (vt != g_va.fps.vft_lsp_shadow_mapper && vt != g_va.fps.vft_shadow_mapper)
        return 0;

    if (p_near_every > 1 && (g_pass_tick++ % (uint32_t)p_near_every) != 0) {
        memcpy(g_saved_m_far, (char *)mapper + SHCAS_OFF_MAP_FIT, 64);
        g_pass_mapper  = mapper;
        g_pass_far_tex = *(void **)((char *)mapper + SHCAS_OFF_MAP_TEX);
        g_pass_skip++;
        return -1;
    }

    if (!shcas_build_near_matrix(m_near, mapper)) {
        g_pass_skip++;
        return 0;
    }

    g_pass_mapper   = mapper;
    g_pass_far_tex  = *(void **)((char *)mapper + SHCAS_OFF_MAP_TEX);
    g_pass_far_surf = *(void **)((char *)mapper + SHCAS_OFF_MAP_SURF);
    memcpy(g_saved_m_far, (char *)mapper + SHCAS_OFF_MAP_FIT, 64);
    memcpy(g_last_m_near, m_near, sizeof(m_near));
    g_have_m_near = 1;

    for (i = 0; i < 16; i++)
        m_near_f[i] = (float)m_near[i];

    memcpy((char *)mapper + SHCAS_OFF_MAP_FIT, m_near_f, 64);
    shcas_vf2_call(mapper, g_near_tex, g_near_surf);
    shcas_near_stage_cull_begin(view);
    shcas_near_unit_cull_begin(view);
    g_pass_active = 1;
    return 1;
}

static void shcas_pass_end(void)
{
    shcas_cull_restore();
    if (!g_pass_active || !g_pass_mapper)
        return;

    memcpy((char *)g_pass_mapper + SHCAS_OFF_MAP_FIT, g_saved_m_far, 64);
    shcas_vf2_call(g_pass_mapper, g_pass_far_tex, g_pass_far_surf);
    g_pass_active = 0;
    g_pass_ok++;
}

static void shcas_after_far(void)
{
    void *wrap, *rawdev, *rawtex;
    const d3d_hub_orig_t *orig;
    double w_far = 4096.0, h_far = 4096.0;

    /* Maintain forced low-alpha stages above alpha floor across weather lerps */
    gfx_shadow_edge_maintain_alpha();

    if (!g_cascade_active || !g_have_m_near || !sm5_is_valid_ptr(g_near_tex))
        return;

    if (sm5_is_valid_ptr(g_pass_far_tex)) {
        uint16_t w = *(const uint16_t *)((const char *)g_pass_far_tex + SHCAS_OFF_TEX_W);
        uint16_t h = *(const uint16_t *)((const char *)g_pass_far_tex + SHCAS_OFF_TEX_H);
        if (w > 0 && h > 0) {
            w_far = (double)w;
            h_far = (double)h;
        }
    }

    if (!shcas_update_reproj(g_saved_m_far, g_last_m_near, w_far, h_far)) {
        g_const_ready = 0;
        return;
    }

    if (!g_va.d3d.dat_dx9dev_ptr)
        return;
    wrap = *(void **)g_va.d3d.dat_dx9dev_ptr;
    if (!sm5_is_valid_ptr(wrap))
        return;
    rawdev = *(void **)((char *)wrap + SHCAS_OFF_DEV_RAW);
    if (!sm5_is_valid_ptr(rawdev))
        return;

    d3d_hub_ensure_device(rawdev);

    rawtex = *(void **)((char *)g_near_tex + SHCAS_OFF_TEX_RAW);
    if (!sm5_is_valid_ptr(rawtex))
        return;
    if (rawtex != g_near_raw_tex) {
        g_near_raw_tex     = rawtex;
        g_sampler_init_dev = NULL;
    }

    shcas_update_p2_consts();
    g_shadow_info.near_raw_tex = rawtex;
    g_shadow_info.far_raw_tex  = sm5_is_valid_ptr(g_pass_far_tex)
                                 ? *(void **)((char *)g_pass_far_tex + SHCAS_OFF_TEX_RAW) : NULL;
    g_shadow_info.valid        = (rawtex && g_shadow_info.far_raw_tex) ? 1 : 0;

    orig = d3d_hub_orig();
    shcas_init_sampler_state(rawdev);
    if (orig && orig->SetTex)
        orig->SetTex(rawdev, SHCAS_NEAR_STAGE, rawtex);
    if (orig && orig->SetPSCF) {
        orig->SetPSCF(rawdev, 19, g_ps_c19_24, 6);
        if (g_p2_boot)
            orig->SetPSCF(rawdev, 28, g_p2_c28_30, 3);
    }

    /* Invalidate engine's cached texture handle for stage s7 */
    *(DWORD *)((char *)wrap + SHCAS_OFF_DEV_TEXCACHE + SHCAS_NEAR_STAGE * 0x20u) = 0xFFFFFFFFu;

    if (!g_bind_logged) {
        g_bind_logged = 1;
        SM5_LOGI("shcas", "Dual-cascade active (far=%.0fx%.0f near=%d stage=s%u ps=%d p2=%d)",
                 w_far, h_far, g_eff_near_size, SHCAS_NEAR_STAGE, g_ps_handle_count, g_p2_boot);
    }
}

void __attribute__((used, noinline, force_align_arg_pointer))
shcas_draw_shadow_pass_c(int view_idx)
{
    if (g_pass_begin_cb)
        g_pass_begin_cb();
    if (shcas_pass_begin(view_idx) > 0) {
        shcas_call_shadow_tramp(view_idx);
        shcas_pass_end();
    }
    shcas_far_cull_begin(view_idx);
    shcas_call_shadow_tramp(view_idx);
    shcas_cull_restore();
    shcas_after_far();
    if (g_pass_end_cb)
        g_pass_end_cb();
}

/* ---- Stock Far Shadow Map Resolution Patch (4 sites in 0x40EF00) ---- */
static int shcas_apply_map_size(void)
{
    static const uint8_t exp_push[5] = { 0x68, 0x00, 0x04, 0x00, 0x00 }; /* push 1024    */
    static const uint8_t exp_mov[5]  = { 0xBA, 0x00, 0x04, 0x00, 0x00 }; /* mov edx,1024 */
    uint8_t pat_push[5];
    uint8_t pat_mov[5];
    uint32_t sz;
    int i;

    if (p_map_size <= 0)
        return 0;
    if (!shcas_is_valid_size(p_map_size)) {
        SM5_LOGW("shcas", "Unsupported Shadow.MapSize=%d (valid: 0/512/1024/2048/4096/8192); keeping stock 1024",
                 p_map_size);
        return 0;
    }
    if (p_map_size == 1024)
        return 0;

    for (i = 0; i < 4; i++) {
        if (!g_va.gfx.va_shcas_map_size[i]) {
            SM5_LOGW("shcas", "Shadow.MapSize VA[%d] missing for this EXE; skipping", i);
            return 0;
        }
    }

    /* Pre-verify all 4 sites before patching any */
    for (i = 0; i < 3; i++) {
        if (!sm5_hook_verify_masked(g_va.gfx.va_shcas_map_size[i], exp_push, NULL, 5)) {
            SM5_LOGW("shcas", "Shadow.MapSize verify failed at site[%d] 0x%08X",
                     i, (unsigned)g_va.gfx.va_shcas_map_size[i]);
            return 0;
        }
    }
    if (!sm5_hook_verify_masked(g_va.gfx.va_shcas_map_size[3], exp_mov, NULL, 5)) {
        SM5_LOGW("shcas", "Shadow.MapSize verify failed at site[3] 0x%08X",
                 (unsigned)g_va.gfx.va_shcas_map_size[3]);
        return 0;
    }

    sz = (uint32_t)p_map_size;
    pat_push[0] = 0x68;
    memcpy(pat_push + 1, &sz, 4);
    pat_mov[0] = 0xBA;
    memcpy(pat_mov + 1, &sz, 4);

    {
        uint32_t mark = sm5_hook_region_mark();
        for (i = 0; i < 3; i++) {
            if (!sm5_hook_patch_masked(g_va.gfx.va_shcas_map_size[i], exp_push, NULL,
                                       pat_push, 5, "shcas.map_size")) {
                sm5_hook_rollback_regions(mark);
                return 0;
            }
        }
        if (!sm5_hook_patch_masked(g_va.gfx.va_shcas_map_size[3], exp_mov, NULL,
                                   pat_mov, 5, "shcas.map_size")) {
            sm5_hook_rollback_regions(mark);
            return 0;
        }
    }

    SM5_LOGI("shcas", "Stock shadow map size patched: 1024 -> %u", sz);
    return 1;
}

/* ---- Parameter Registration ---- */
static const char *const k_sh_map_size_names[]  = { "Vanilla (1024)", "512", "1024", "2048", "4096", "8192" };
static const int         k_sh_map_size_vals[]   = { 0, 512, 1024, 2048, 4096, 8192 };
static const char *const k_sh_near_size_names[] = { "512", "1024", "2048", "4096", "8192" };
static const int         k_sh_near_size_vals[]  = { 512, 1024, 2048, 4096, 8192 };
static const char *const k_sh_fog_names[]       = { "Auto", "Off", "Force On" };
static const int         k_sh_fog_vals[]        = { -1, 0, 1 };

static const sm5_param_t k_shcas_params[] = {
    { "Shadow", "MapSize",                "SM5GFX_SHADOW",          "Far Shadow Map Size",
      "0=stock 1024, or power-of-two 512/1024/2048/4096/8192",
      SM5_PARAM_ENUM,  SM5_APPLY_RESTART, SM5_PF_NONE, &p_map_size,        0, 4096, 0, 8192, 0, NULL, k_sh_map_size_names, 6, NULL, NULL, NULL, k_sh_map_size_vals },
    { "Shadow", "CascadeEnable",          "SM5GFX_B89N",            "Dual-Cascade Shadows",
      "Enable world-locked Near ortho shadow cascade alongside Far cascade",
      SM5_PARAM_BOOL,  SM5_APPLY_RESTART, SM5_PF_NONE, &p_cascade_enable,  0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Shadow", "NearSize",               "SM5GFX_B89NEARSIZE",     "Near Cascade Resolution",
      "Power-of-two Near shadow map size (512/1024/2048/4096/8192)",
      SM5_PARAM_ENUM,  SM5_APPLY_RESTART, SM5_PF_NONE, &p_near_size,       0, 4096, 512, 8192, 0, NULL, k_sh_near_size_names, 5, NULL, NULL, NULL, k_sh_near_size_vals },
    { "Shadow", "NearRadius",             "SM5GFX_B89NR",           "Near Cascade Radius",
      "Half-width of Near ortho box in world units",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE,    SM5_PF_NONE, &p_near_radius,     0, 1800.0, 200.0, 12000.0, 100.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Shadow", "NearCenterOffset",       "SM5GFX_B89NDC",          "Near Center Forward Offset",
      "Distance ahead of camera to center Near cascade",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE,    SM5_PF_NONE, &p_near_offset,     0, 1400.0, 0.0, 8000.0, 100.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Shadow", "NearZPad",               "SM5GFX_B89NZPAD",        "Near Light-Space Z Pad",
      "Light-space depth half-extent for tall shadow casters",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE,    SM5_PF_NONE, &p_near_zpad,       0, 12000.0, 1000.0, 40000.0, 500.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Shadow", "CascadePsMask",          "SM5GFX_B89NPSMASK",      "Cascade Receiver PS Mask",
      "Bitmask of the 6 shadow-receiving PS (0x3F = all 6)",
      SM5_PARAM_INT,   SM5_APPLY_RESTART, SM5_PF_ADVANCED, &p_ps_mask,     0, 63, 0, 63, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Shadow", "NearEvery",              "SM5GFX_B89NEVERY",       "Near Redraw Divider",
      "Redraw Near cascade every N shadow passes (1 = every pass)",
      SM5_PARAM_INT,   SM5_APPLY_LIVE,    SM5_PF_ADVANCED, &p_near_every,  0, 1, 1, 8, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Shadow", "NearStageCull",          "SM5GFX_B89NCULL",        "Near Stage AABB Cull",
      "Cull stage objects outside Near ortho box during Near pass",
      SM5_PARAM_BOOL,  SM5_APPLY_LIVE,    SM5_PF_NONE, &p_near_stage_cull, 0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Shadow", "NearStageCullPad",       "SM5GFX_B89NCULLPAD",     "Near Stage Cull Pad",
      "Extra world-unit margin around Near ortho box for stage casters",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE,    SM5_PF_ADVANCED, &p_near_stage_pad, 0, 256.0, 0.0, 4000.0, 32.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Shadow", "FarCull",                "SM5GFX_B89NFARCULL",     "Far Behind-Camera Cull",
      "Cull stage/unit shadow casters far behind camera in Far pass",
      SM5_PARAM_BOOL,  SM5_APPLY_LIVE,    SM5_PF_NONE, &p_far_cull,        0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Shadow", "FarUnitCullDist",        "SM5GFX_B89NFARUDIST",    "Far Unit Cull Distance",
      "Drop distant dynamic unit shadow casters beyond this distance (0=off)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE,    SM5_PF_NONE, &p_far_unit_dist,   0, 12000.0, 0.0, 60000.0, 500.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Shadow", "NearUnitCull",           "SM5GFX_B89NUCULL",       "Near Unit Shadow Cull",
      "Cull dynamic units outside Near ortho box during Near pass",
      SM5_PARAM_BOOL,  SM5_APPLY_LIVE,    SM5_PF_NONE, &p_near_unit_cull,  0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Shadow", "NearUnitCullPad",        "SM5GFX_B89NUCULLPAD",    "Near Unit Cull Pad",
      "Extra world-unit margin around Near ortho box for unit casters",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE,    SM5_PF_ADVANCED, &p_near_unit_pad, 0, 600.0, 0.0, 4000.0, 50.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Shadow", "ShadowFog",              "SM5GFX_SHADOW_FOG",      "Terrain Shadow Fog Sync",
      "-1=auto (ON when cascade or coverage active), 0=off, 1=force on",
      SM5_PARAM_ENUM,  SM5_APPLY_RESTART, SM5_PF_NONE, &p_shadow_fog,      0, -1, -1, 1, 1, NULL, k_sh_fog_names, 3, NULL, NULL, NULL, k_sh_fog_vals },

    { "Shadow", "SoftShadowEnable",       "SM5GFX_P2_SHADOW",       "Soft Shadows (PCSS)",
      "Contact-hardening rotated Vogel/Poisson PCF soft shadows (ps_2_b; restart required if booted off)",
      SM5_PARAM_BOOL,  SM5_APPLY_RESTART, SM5_PF_NONE, &p_soft_enable,     0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, on_soft_param_changed },
    { "Shadow", "SoftShadowNearRad",      "SM5GFX_P2_SH_NRAD",      "Soft Shadow Near Radius",
      "Max penumbra radius in Near shadow texels",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE,    SM5_PF_NONE, &p_soft_near_rad,   0, 4.5, 0.0, 24.0, 0.25, NULL, NULL, 0, NULL, NULL, on_soft_param_changed },
    { "Shadow", "SoftShadowFarRad",       "SM5GFX_P2_SH_FRAD",      "Soft Shadow Far Radius",
      "Filter radius in Far shadow texels",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE,    SM5_PF_NONE, &p_soft_far_rad,    0, 1.75, 0.0, 12.0, 0.25, NULL, NULL, 0, NULL, NULL, on_soft_param_changed },
    { "Shadow", "SoftShadowPcssGain",     "SM5GFX_P2_SH_PCSS",      "PCSS Contact Hardening",
      "Blocker-distance penumbra gain (0 = fixed PCF)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE,    SM5_PF_NONE, &p_soft_pcss_gain,  0, 45.0, 0.0, 500.0, 5.0, NULL, NULL, 0, NULL, NULL, on_soft_param_changed },
    { "Shadow", "SoftShadowNearMinRatio", "SM5GFX_P2_SH_NMIN",      "PCSS Min Penumbra Ratio",
      "Minimum penumbra fraction at contact point",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE,    SM5_PF_ADVANCED, &p_soft_near_min, 0, 0.25, 0.05, 1.0, 0.05, NULL, NULL, 0, NULL, NULL, on_soft_param_changed },
    { "Shadow", "SoftShadowSlopeBias",    "SM5GFX_P2_SH_BIAS",      "Soft Shadow Depth Bias",
      "Slope/depth bias at max penumbra",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE,    SM5_PF_ADVANCED, &p_soft_slope_bias, 0, 0.00018, 0.0, 0.01, 0.00002, NULL, NULL, 0, NULL, NULL, on_soft_param_changed },
    { "Shadow", "SoftShadowSkyTint",      "SM5GFX_P2_SH_TINT",      "Terrain Shadow Sky Tint",
      "Base skylight ambient tint strength on terrain shadows",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE,    SM5_PF_ADVANCED, &p_soft_sky_tint, 0, 0.0, 0.0, 2.0, 0.02, NULL, NULL, 0, NULL, NULL, on_soft_param_changed },
    { "Shadow", "SoftShadowLndbAlphaScale", "SM5GFX_P2_SH_ALPHA",   "Terrain Shadow Alpha Scale",
      "Multiplier for terrain shadow overlay opacity",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE,    SM5_PF_ADVANCED, &p_soft_lndb_alpha, 0, 1.0, 0.0, 2.0, 0.05, NULL, NULL, 0, NULL, NULL, on_soft_param_changed },
    { "Shadow", "SoftShadowFogAlphaSoft", "SM5GFX_P2_SH_ALPHA_SOFT","Clarity Shadow Alpha Soften",
      "Deep-shadow alpha softening proportional to fog clarity factor",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE,    SM5_PF_ADVANCED, &p_soft_fog_asoft, 0, 0.18, 0.0, 0.35, 0.02, NULL, NULL, 0, NULL, NULL, on_soft_param_changed },
    { "Shadow", "SoftShadowFogTint",      "SM5GFX_P2_SH_FOG_TINT",  "Clarity Shadow Sky Lift",
      "Cool skylight lift proportional to fog clarity factor",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE,    SM5_PF_ADVANCED, &p_soft_fog_tint, 0, 0.09, 0.0, 0.50, 0.01, NULL, NULL, 0, NULL, NULL, on_soft_param_changed },
};

void gfx_shadow_cascade_register_params(void)
{
    sm5_param_register_list(k_shcas_params, SM5_ARRAY_LEN(k_shcas_params));
}

/* ---- Install & Shutdown ---- */
int gfx_shadow_cascade_install(void)
{
    uint32_t want_slots = 0u;
    uint32_t cascade_mark = 0u;
    int cascade_hooked = 0;
    int map_patched;

    if (g_installed)
        return 1;

    map_patched = shcas_apply_map_size();

    g_eff_near_size = shcas_is_valid_size(p_near_size) ? p_near_size : 4096;
    if (p_near_size != g_eff_near_size)
        SM5_LOGW("shcas", "Unsupported Shadow.NearSize=%d; falling back to %d", p_near_size, g_eff_near_size);

    g_cascade_active = p_cascade_enable ? 1 : 0;
    g_p2_boot        = 0;

    if (g_cascade_active) {
        uint8_t exp_shadow[6];
        uintptr_t orig_late = 0;

        if (!g_va.gfx.va_shcas_late_alloc_call || !g_va.gfx.fn_asyncio_release_sem ||
            !g_va.fps.fn_draw_shadow_pass || !g_va.gfx.dat_scene_ptr ||
            !g_va.d3d.fn_create_wrapped_tex || !g_va.d3d.fn_create_raw_surf ||
            !g_va.gfx.fn_dx9_surface_ctor || !g_va.gfx.fn_shadow_mapper_vf2) {
            SM5_LOGW("shcas", "Required cascade VAs missing for this EXE -> disabling cascade");
            g_cascade_active = 0;
        } else {
            g_shcas_fn_texcreate  = (void *)g_va.d3d.fn_create_wrapped_tex;
            g_shcas_fn_surfcreate = (void *)g_va.d3d.fn_create_raw_surf;
            g_shcas_fn_surfctor   = (void *)g_va.gfx.fn_dx9_surface_ctor;
            g_shcas_fn_vf2        = (void *)g_va.gfx.fn_shadow_mapper_vf2;
            /* Pre-initialize continuation target BEFORE patching E8 call to prevent race. */
            g_shcas_late_cont     = (void *)g_va.gfx.fn_asyncio_release_sem;

            exp_shadow[0] = 0x8B;
            exp_shadow[1] = 0x15;
            memcpy(exp_shadow + 2, &g_va.gfx.dat_scene_ptr, 4);

            cascade_mark = sm5_hook_region_mark();
            if (!sm5_hook_patch_rel_call(g_va.gfx.va_shcas_late_alloc_call,
                                         (void *)shcas_late_alloc_stub,
                                         g_va.gfx.fn_asyncio_release_sem,
                                         &orig_late, "shcas.late_alloc") ||
                !sm5_hook_install_detour(g_va.fps.fn_draw_shadow_pass,
                                         exp_shadow, NULL, 6,
                                         (void *)shcas_drawshadow_stub,
                                         &g_shcas_shadow_tramp,
                                         "shcas.draw_shadow_pass")) {
                sm5_hook_rollback_regions(cascade_mark);
                g_shcas_late_cont    = NULL;
                g_shcas_shadow_tramp = NULL;
                SM5_LOGE("shcas", "Cascade hook installation failed -> rolled back");
                g_cascade_active = 0;
            } else {
                if (orig_late && orig_late != g_va.gfx.fn_asyncio_release_sem)
                    g_shcas_late_cont = (void *)orig_late;
                cascade_hooked = 1;
                g_p2_boot      = p_soft_enable ? 1 : 0;
            }
        }
    }

    /* Evaluate ShadowFog AFTER cascade VA validation/install so auto mode reflects live state. */
    if (p_shadow_fog < 0)
        g_fog_active = (g_cascade_active || gfx_shadow_cov_is_active()) ? 1 : 0;
    else
        g_fog_active = p_shadow_fog ? 1 : 0;
    if (g_fog_active && !g_va.fps.dat_shmgr_ptr) {
        SM5_LOGW("shcas", "dat_shmgr_ptr missing for this EXE -> disabling ShadowFog");
        g_fog_active = 0;
    }

    if (!g_cascade_active && !g_fog_active) {
        g_installed = map_patched ? 1 : 0;
        SM5_LOGI("shcas", "Cascade & ShadowFog inactive (MapSize patched=%d)", map_patched);
        return g_installed;
    }

    shcas_update_p2_consts();

    if (g_fog_active)
        want_slots |= D3D_SLOT_CREATE_VS | D3D_SLOT_SET_VS | D3D_SLOT_CREATE_PS;
    if (g_cascade_active)
        want_slots |= D3D_SLOT_CREATE_PS | D3D_SLOT_SET_PS;

    {
        static const d3d_hub_lifecycle_t k_lc = {
            .name              = "shadow_cascade",
            .on_device_created = shcas_hub_on_device_created,
            .on_pre_reset      = shcas_hub_on_pre_reset,
            .on_post_reset     = shcas_hub_on_post_reset,
            .on_rt_chain_release = NULL,
            .on_device_shutdown  = NULL
        };
        d3d_hub_shader_sub_t sh;
        memset(&sh, 0, sizeof(sh));
        sh.name          = "shadow_cascade";
        sh.want_slots    = want_slots;
        sh.intercept_vs  = g_fog_active ? shcas_hub_intercept_vs : NULL;
        sh.on_vs_created = g_fog_active ? shcas_hub_on_vs_created : NULL;
        sh.on_set_vs     = g_fog_active ? shcas_hub_on_set_vs : NULL;
        sh.intercept_ps  = shcas_hub_intercept_ps;
        sh.on_ps_created = shcas_hub_on_ps_created;
        sh.on_set_ps     = g_cascade_active ? shcas_hub_on_set_ps : NULL;

        if (!d3d_hub_reg_lifecycle(&k_lc) || !d3d_hub_reg_shader(&sh)) {
            SM5_LOGE("shcas", "d3d_hub subscriber registration failed -> rolling back");
            if (cascade_hooked)
                sm5_hook_rollback_regions(cascade_mark);
            g_shcas_late_cont    = NULL;
            g_shcas_shadow_tramp = NULL;
            g_cascade_active     = 0;
            g_fog_active         = 0;
            g_p2_boot            = 0;
            g_installed          = map_patched ? 1 : 0;
            return g_installed;
        }
    }

    g_installed = 1;
    SM5_LOGI("shcas", "Installed (MapSize=%d Cascade=%d Near=%d R=%.0f Dc=%.0f Fog=%d SoftPCSS=%d)",
             p_map_size, g_cascade_active, g_eff_near_size,
             (double)p_near_radius, (double)p_near_offset, g_fog_active, g_p2_boot);
    return 1;
}

void gfx_shadow_cascade_shutdown(int proc_term)
{
    int k;
    if (!proc_term) {
        shcas_cull_restore();
        if (g_near_tex) {
            void *old = g_near_tex;
            g_near_tex = NULL;
            shcas_release_ksg_obj(old);
        }
        if (g_near_surf) {
            void *old = g_near_surf;
            g_near_surf = NULL;
            shcas_release_ksg_obj(old);
        }
        if (g_stage_prim_buf) {
            VirtualFree(g_stage_prim_buf, 0, MEM_RELEASE);
            g_stage_prim_buf = NULL;
            g_stage_prim_cap = 0;
        }
        for (k = 0; k < 2; k++) {
            if (g_ucull_slots[k].buf) {
                VirtualFree(g_ucull_slots[k].buf, 0, MEM_RELEASE);
                g_ucull_slots[k].buf = NULL;
                g_ucull_slots[k].cap = 0;
            }
        }
    } else {
        /* Process terminating: never write to game heaps or call VirtualFree. */
        g_stage_cull_active = 0;
        g_stage_cull_coord  = NULL;
        g_stage_prim_buf    = NULL;
        g_stage_prim_cap    = 0;
        for (k = 0; k < 2; k++) {
            g_ucull_slots[k].active = 0;
            g_ucull_slots[k].coord  = NULL;
            g_ucull_slots[k].buf    = NULL;
            g_ucull_slots[k].cap    = 0;
        }
        g_near_tex  = NULL;
        g_near_surf = NULL;
    }
    g_ksg_dev          = NULL;
    g_near_raw_tex     = NULL;
    g_sampler_init_dev = NULL;
    g_ps_handle_count  = 0;
    g_vs_handle_count  = 0;
    g_have_m_near      = 0;
    g_p2_boot          = 0;
    g_cascade_active   = 0;
    g_fog_active       = 0;
    g_const_ready      = 0;
    g_installed        = 0;
    g_pass_begin_cb    = NULL;
    g_pass_end_cb      = NULL;
    memset(&g_shadow_info, 0, sizeof(g_shadow_info));
}

/* ---- Public Queries & Native fps_shadow_rate.c Direct API ---- */
int gfx_shadow_cascade_is_active(void)
{
    return g_cascade_active;
}

int gfx_shadow_cascade_is_fog_active(void)
{
    return g_fog_active;
}

void gfx_shadow_cascade_get_flags(int *out_cascade_ready, int *out_soft_live)
{
    if (out_cascade_ready)
        *out_cascade_ready = (g_cascade_active && g_const_ready && g_near_raw_tex != NULL) ? 1 : 0;
    if (out_soft_live)
        *out_soft_live = (g_p2_boot && p_soft_enable) ? 1 : 0;
}

int gfx_shadow_cascade_get_info(gfx_shadow_info_t *out)
{
    if (!out)
        return 0;
    if (!g_shadow_info.valid || !g_shadow_info.far_raw_tex) {
        memset(out, 0, sizeof(*out));
        return 0;
    }
    *out = g_shadow_info;
    return 1;
}

void gfx_shadow_cascade_get_lndb_stats(float *out_base_a, float *out_eff_alpha,
                                       float *out_eff_tint)
{
    if (out_base_a)    *out_base_a    = g_stat_lndb_base_a;
    if (out_eff_alpha) *out_eff_alpha = g_stat_eff_alpha;
    if (out_eff_tint)  *out_eff_tint  = g_stat_eff_tint;
}

void gfx_shadow_cascade_set_unit_cull(int enable)
{
    p_near_unit_cull = enable ? 1 : 0;
}

int gfx_shadow_cascade_run_near_only(int view_idx)
{
    int rc;
    if (!g_cascade_active || !g_shcas_shadow_tramp)
        return 0;
    if (g_pass_begin_cb)
        g_pass_begin_cb();
    rc = shcas_pass_begin(view_idx);
    if (rc == 0) {
        if (g_pass_end_cb)
            g_pass_end_cb();
        return 0;
    }
    if (rc > 0) {
        shcas_call_shadow_tramp(view_idx);
        shcas_pass_end();
    }
    shcas_after_far();
    if (g_pass_end_cb)
        g_pass_end_cb();
    return 1;
}

void gfx_shadow_cascade_get_unit_cull_stats(uint32_t *out_kept, uint32_t *out_total)
{
    if (out_kept)  *out_kept  = g_ucull_last_keep;
    if (out_total) *out_total = g_ucull_last_tot;
}

void gfx_shadow_cascade_set_pass_cb(void (*on_begin)(void), void (*on_end)(void))
{
    g_pass_begin_cb = on_begin;
    g_pass_end_cb   = on_end;
}
