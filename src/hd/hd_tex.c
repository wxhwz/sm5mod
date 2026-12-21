/* ============================================================================
 * hd_tex.c - Per-Texture G1T Interception, Generation-Safe Registry,
 *            Parallel Container Prefetch, Progressive Promotion, Live Hot-Reload,
 *            3D 16x AF Repair, Mip-Skip Bypass & Companion BC5 Normal Maps
 *
 * Hook footprint (7 pure G1T/UI sites, 0 per-frame draw-loop hooks):
 *   1) g_va.hd.fn_load_ui_tex_pack     (TW: 0x573C90, 6B detour)
 *   2) g_va.hd.fn_create_upload_gt1g   (TW: 0x6270E0, 8B detour)
 *   3) g_va.hd.fn_create_gt1g_surf     (TW: 0x627170, 8B detour)
 *   4) g_va.hd.fn_upload_gt1g_surf     (TW: 0x627260, 8B detour)
 *   5) g_va.hd.va_call_create_tex2d    (TW: 0x6274EA, 5B rel call)
 *   6) g_va.hd.va_call_upload_tex2d    (TW: 0x627504, 5B rel call)
 *   7) g_va.hd.fn_tex_ctx_list_release (TW: 0x6276B0, 6B detour)
 *
 * Device Reset/Shutdown lifecycle is handled via d3d_hub_reg_lifecycle().
 * Post-Present work is handled by hd_stream via d3d_hub_reg_present().
 * LINKDATA block tracking is fed by vfs_dispatch via hd_vfs_record_block().
 *
 * XMM liveness audit (IDA read-only, docs/SYMBOL_MAP.md Phase 6A):
 *   All 7 hook sites are cold loading/teardown paths with 16..21 depth<=10
 *   ancestors using XMM; naked stubs preserve XMM0..XMM7 via SM5_ASM_SAVE_XMM
 *   around C callbacks.
 * ============================================================================ */
#ifndef COBJMACROS
#define COBJMACROS
#endif

#include "hd_tex.h"
#include "hd_dds.h"
#include "hd_io.h"
#include "hd_sm5pak.h"
#include "hd_stream.h"
#include "hd_vfs.h"
#include "d3d/d3d_hub.h"
#include "gfx/render/pbr_material.h"
#include "platform/win_input.h"
#include "vfs/vfs_dispatch.h"
#include "sm5_hook.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include <stdlib.h>
#include <string.h>

#define HD_REG_CAP       4096u /* power of 2 */
#define HD_TLS_STACK_MAX 8

/* Verified entry byte signatures for the 5 non-call detour sites (cross-EXE masked) */
static const uint8_t k_exp_load_ui_pack[6] = { 0x8B, 0x0D, 0x00, 0x00, 0x00, 0x00 };
static const uint8_t k_msk_load_ui_pack[6] = { 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
static const uint8_t k_exp_create_up[8]    = { 0x83, 0xEC, 0x20, 0x53, 0x8B, 0x5C, 0x24, 0x28 };
static const uint8_t k_exp_create_g1t[8]   = { 0x83, 0xEC, 0x1C, 0x53, 0x8B, 0x5C, 0x24, 0x28 };
static const uint8_t k_exp_upload_g1t[8]   = { 0x83, 0xEC, 0x1C, 0x56, 0x8B, 0x74, 0x24, 0x28 };
static const uint8_t k_exp_ctx_release[6]  = { 0x53, 0x33, 0xDB, 0x39, 0x5E, 0x10 };

typedef struct hd_tex_record_s {
    uint8_t            used;        /* 0=empty, 1=occupied, 2=tombstone */
    uint8_t            uploaded;
    uint16_t           tex_idx;
    uint32_t           gen;         /* monotonically increasing generation (ABA guard) */
    int32_t            entry_id;
    uint64_t           sample_hash;
    hd_tex_slot_t     *p_slot;
    hd_tex_ctx_list_t *p_ctx_list;
    IDirect3DTexture9 *gpu_tex;
    IDirect3DTexture9 *stock_tex;   /* optional twin for instant toggle (survives Reset) */
    hd_vfs_source_t    source;      /* snapshot of active source (PAK or loose DDS) */
    uint32_t           mip_skip;        /* currently resident mip_skip on GPU */
    uint32_t           target_mip_skip; /* desired full-quality mip_skip */
    uint32_t           cur_w, cur_h, cur_mips;
    uint32_t           stock_w, stock_h, stock_mips;
    uint8_t            stock_fmt_idx;
    uint8_t            showing_stock;   /* 0=p_slot->p_texture is gpu_tex, 1=stock_tex */
    uint8_t            lod_bias_synced; /* 1=captured game's post-load f_lod_bias */
    float              hd_lod_bias;
    float              stock_lod_bias;
    uint64_t           vram_bytes;
    uint64_t           target_vram_bytes;
    hd_io_ticket_t    *prefetch_ticket;
    /* Companion BC5/ATI2 normal map (D3DPOOL_DEFAULT) */
    IDirect3DTexture9 *nrm_tex;
    hd_vfs_source_t    nrm_source;
    uint8_t            has_nrm;
    uint8_t            nrm_uploaded;
    uint32_t           nrm_mip_skip;
    uint64_t           nrm_vram_bytes;
    hd_io_ticket_t    *nrm_prefetch_ticket;
} hd_tex_record_t;

typedef struct hd_gt1g_frame_s {
    int                       entry_id;
    uint64_t                  sample_hash;
    uint32_t                  flags;       /* 1=create, 2=upload, 3=both */
    const hd_vfs_container_t *vfs_cont;
    uint32_t                  overridden_in_frame;
    uint32_t                  uploaded_in_frame;
    uint64_t                  vram_in_frame;
    LARGE_INTEGER             t_enter;
    /* Prefetch fan-out maps for flags==3 containers (lazy allocated on multi-tex hit) */
    hd_io_ticket_t          **batch_tickets;
    uint32_t                 *batch_skips;
    hd_io_ticket_t          **batch_nrm_tickets;
    uint32_t                 *batch_nrm_skips;
} hd_gt1g_frame_t;

typedef struct hd_tls_state_s {
    int             ui_entry_id;
    int             depth;
    hd_gt1g_frame_t frames[HD_TLS_STACK_MAX];
} hd_tls_state_t;

/* ---- Global & Static State ---- */
static hd_tex_record_t  g_reg[HD_REG_CAP];
static CRITICAL_SECTION g_reg_cs;
static volatile LONG    g_reg_cs_ready          = 0;
static int              g_hd_tex_active         = 0;
static int              g_lc_registered         = 0;
static uint32_t         g_reg_active_count      = 0u;
static uint64_t         g_reg_vram_bytes        = 0u;
static uint64_t         g_reg_target_vram_bytes = 0u;
static uint32_t         g_reg_comp_active       = 0u;
static uint64_t         g_reg_comp_vram_bytes   = 0u;
static uint32_t         g_reg_next_gen          = 1u;
static volatile LONG    g_hd_bypass             = 0; /* 0 = HD ON, 1 = HD OFF (stock) */
static DWORD            g_tls_idx               = TLS_OUT_OF_INDEXES;

/* D3D9Ex ResetEx VRAM-preservation probe cache */
static const GUID k_hd_iid_d3ddev9ex =
    { 0xB18B10CEu, 0x2649u, 0x405Au, { 0x87, 0x0F, 0x95, 0xF7, 0x77, 0xD4, 0x31, 0x3A } };
static IDirect3DDevice9 *g_ex_probe_dev     = NULL;
static int               g_ex_probe_is_ex   = 0;
static IDirect3DDevice9 *g_d3d9ex_preserved = NULL;

/* Runtime trampoline & target pointers accessed by asm stubs */
void     *__attribute__((used)) g_hd_tramp_load_ui_pack  = NULL;
void     *__attribute__((used)) g_hd_tramp_create_up_g1t = NULL;
void     *__attribute__((used)) g_hd_tramp_create_g1t    = NULL;
void     *__attribute__((used)) g_hd_tramp_upload_g1t    = NULL;
void     *__attribute__((used)) g_hd_tramp_ctx_release   = NULL;
uintptr_t __attribute__((used)) g_hd_orig_create_tex2d   = 0u;
uintptr_t __attribute__((used)) g_hd_orig_upload_tex2d   = 0u;

/* ---- Declarative Parameter Registration ---- */
static void on_action_hot_reload(const sm5_param_t *p)
{
    (void)p;
    hd_stream_request_hot_reload();
}

static void on_action_toggle_hd(const sm5_param_t *p)
{
    (void)p;
    hd_stream_request_toggle_hd();
}

static const char *const k_hd_mip_skip_names[]   = { "Full (0)", "Skip 1 (1/2)", "Skip 2 (1/4)", "Skip 3 (1/8)", "Skip 4 (1/16)" };
static const int         k_hd_mip_skip_vals[]    = { 0, 1, 2, 3, 4 };
static const char *const k_comp_mip_skip_names[] = { "Full (0)", "Skip 1 (1/2)", "Skip 2 (1/4)", "Skip 3 (1/8)" };
static const int         k_comp_mip_skip_vals[]  = { 0, 1, 2, 3 };

static const sm5_param_t k_hd_params[] = {
    { "HD", "Enable", "SM5HD_ENABLE", "Enable HD Asset Engine",
      "Master switch for HD texture replacement and companion normal maps",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_hd_cfg.enable,
      0, 1, 0, 1, 1, NULL, NULL, 0, "Modules.HDAssets", NULL, NULL },
    { "HD", "OverridesDir", "SM5HD_OVERRIDES", "Loose Overrides Directory",
      "Highest-priority loose DDS directory (blank = auto-detect mod/overrides)",
      SM5_PARAM_STRING, SM5_APPLY_RESTART, SM5_PF_ADVANCED | SM5_PF_NO_BULK_RESET, g_hd_cfg.overrides_dir,
      MAX_PATH, 0, 0, 0, 0, "", NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "EnableLooseOverrides", "SM5HD_LOOSE", "Enable Loose DDS Overrides",
      "Scan overrides\\ directory at highest priority above .sm5pak archives",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_hd_cfg.enable_loose,
      0, 1, 0, 1, 1, NULL, NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "PacksDir", "SM5HD_PACKS", "Packs Directory",
      "Directory containing .sm5pak LZ4 archives (blank = auto-detect)",
      SM5_PARAM_STRING, SM5_APPLY_RESTART, SM5_PF_ADVANCED | SM5_PF_NO_BULK_RESET, g_hd_cfg.packs_dir,
      MAX_PATH, 0, 0, 0, 0, "", NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "EnablePacks", "SM5HD_ENABLE_PACKS", "Enable .sm5pak Archives",
      "Mount .sm5pak LZ4 texture packs in alphabetical order",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_hd_cfg.enable_packs,
      0, 1, 0, 1, 1, NULL, NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "VramBudgetMB", "SM5HD_VRAM_BUDGET", "VRAM Budget (MB)",
      "0 = unlimited; non-zero auto-applies mip-skip when HD VRAM exceeds budget",
      SM5_PARAM_INT, SM5_APPLY_STAGE_RELOAD, SM5_PF_NONE, &g_hd_cfg.vram_budget_mb,
      0, 0, 0, 16384, 256, NULL, NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "HdMipSkip", "SM5HD_MIP_SKIP", "Global HD Mip Skip",
      "0 = full resolution, 1 = drop mip0 (4K -> 2K), 2 = drop mip0..1",
      SM5_PARAM_ENUM, SM5_APPLY_STAGE_RELOAD, SM5_PF_NONE, &g_hd_cfg.hd_mip_skip,
      0, 0, 0, 4, 1, NULL, k_hd_mip_skip_names, 5, "HD.Enable", NULL, NULL, k_hd_mip_skip_vals },
    { "HD", "Fix3DAniso", "SM5HD_FIX_ANISO", "Upgrade 3D Anisotropic Filter",
      "Upgrade MINFILTER from LINEAR to ANISOTROPIC on 3D mipmapped textures",
      SM5_PARAM_BOOL, SM5_APPLY_STAGE_RELOAD, SM5_PF_NONE, &g_hd_cfg.fix_3d_aniso,
      0, 1, 0, 1, 1, NULL, NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "BypassMipSkip", "SM5HD_BYPASS_MIPSKIP", "Bypass Game Mip Skip",
      "Ignore game implicit mip_skip on overridden & stock textures",
      SM5_PARAM_BOOL, SM5_APPLY_STAGE_RELOAD, SM5_PF_NONE, &g_hd_cfg.bypass_mip_skip,
      0, 1, 0, 1, 1, NULL, NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "HdLodBias", "SM5HD_LOD_BIAS", "HD Terrain/Env LOD Bias",
      "Texture mip LOD bias for HD terrain & environment textures",
      SM5_PARAM_FLOAT, SM5_APPLY_STAGE_RELOAD, SM5_PF_ADVANCED, &g_hd_cfg.hd_lod_bias,
      0, 0.0, -3.0, 2.0, 0.25, NULL, NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "UnitLodBias", "SM5HD_UNIT_LOD_BIAS", "HD 3D Unit LOD Bias",
      "Texture mip LOD bias for HD 3D officers, soldiers, horses, weapons & items",
      SM5_PARAM_FLOAT, SM5_APPLY_STAGE_RELOAD, SM5_PF_ADVANCED, &g_hd_cfg.unit_lod_bias,
      0, -1.0, -3.0, 2.0, 0.25, NULL, NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "StageObjLodBias", "SM5HD_STAGE_LOD_BIAS", "HD Stage Object LOD Bias",
      "Texture mip LOD bias for static 3D stage object models",
      SM5_PARAM_FLOAT, SM5_APPLY_STAGE_RELOAD, SM5_PF_ADVANCED, &g_hd_cfg.stage_obj_lod_bias,
      0, -0.25, -3.0, 2.0, 0.25, NULL, NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "StagingCacheMB", "SM5HD_STAGING_MB", "Staging Texture Cache (MB)",
      "Reusable D3DPOOL_SYSTEMMEM upload staging buffer cap (0 = release immediately)",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hd_cfg.staging_cache_mb,
      0, 24, 0, 128, 8, NULL, NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "IoThreads", "SM5HD_IO_THREADS", "Async I/O Worker Threads",
      "0 = auto min(4, max(2, cores/2)), range 1..8",
      SM5_PARAM_INT, SM5_APPLY_RESTART, SM5_PF_ADVANCED, &g_hd_cfg.io_threads,
      0, 0, 0, 8, 1, NULL, NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "PrefetchBudgetMB", "SM5HD_PREFETCH_MB", "Prefetch RAM Budget (MB)",
      "Bounded CPU prefetch sliding window for parallel container decoding",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hd_cfg.prefetch_budget_mb,
      0, 64, 8, 256, 16, NULL, NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "ProgressiveStreaming", "SM5HD_PROGRESSIVE", "Progressive Mip Streaming",
      "0 = sync full-res load; 1 = instant MipTail + frame-budgeted async 4K promotion",
      SM5_PARAM_BOOL, SM5_APPLY_STAGE_RELOAD, SM5_PF_NONE, &g_hd_cfg.progressive_streaming,
      0, 0, 0, 1, 1, NULL, NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "StreamTailMaxDim", "SM5HD_TAIL_DIM", "Progressive Tail Max Dim (px)",
      "Maximum dimension of initial MipTail placeholder when ProgressiveStreaming=1",
      SM5_PARAM_INT, SM5_APPLY_STAGE_RELOAD, SM5_PF_ADVANCED, &g_hd_cfg.stream_tail_max_dim,
      0, 512, 64, 2048, 64, NULL, NULL, 0, "HD.ProgressiveStreaming", NULL, NULL },
    { "HD", "StreamBudgetMB", "SM5HD_STREAM_MB", "Per-Frame Promotion Budget (MB)",
      "Maximum megabytes promoted to GPU per frame during progressive streaming",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hd_cfg.stream_budget_mb,
      0, 16, 1, 128, 4, NULL, NULL, 0, "HD.ProgressiveStreaming", NULL, NULL },
    { "HD", "StreamBudgetUs", "SM5HD_STREAM_US", "Per-Frame Promotion Budget (us)",
      "Maximum microseconds spent promoting textures per frame",
      SM5_PARAM_INT, SM5_APPLY_LIVE, SM5_PF_ADVANCED, &g_hd_cfg.stream_budget_us,
      0, 1500, 200, 16000, 250, NULL, NULL, 0, "HD.ProgressiveStreaming", NULL, NULL },
    { "HD", "HotReload", "SM5HD_HOTRELOAD", "Enable Live Hot-Reload",
      "Allow rescanning and reloading loose DDS overrides in-game",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hd_cfg.hot_reload,
      0, 1, 0, 1, 1, NULL, NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "InstantToggle", "SM5HD_INSTANT_TOGGLE", "Instant HD/Stock Toggle Twin",
      "Keep lightweight stock twin textures for <1ms live A/B comparison",
      SM5_PARAM_BOOL, SM5_APPLY_STAGE_RELOAD, SM5_PF_NONE, &g_hd_cfg.instant_toggle,
      0, 1, 0, 1, 1, NULL, NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "EnableCompanionMaps", "SM5HD_COMPANION", "Companion BC5 Normal Maps",
      "Load BC5/ATI2 normal maps (*_nrm.dds / 5x_nrm_*.sm5pak) for PBR lighting",
      SM5_PARAM_BOOL, SM5_APPLY_STAGE_RELOAD, SM5_PF_NONE, &g_hd_cfg.enable_companion_maps,
      0, 1, 0, 1, 1, NULL, NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "CompanionMipSkip", "SM5HD_COMPANION_SKIP", "Companion Normal Mip Skip",
      "0 = full resolution normal maps; 1 = half resolution (4x less VRAM)",
      SM5_PARAM_ENUM, SM5_APPLY_STAGE_RELOAD, SM5_PF_NONE, &g_hd_cfg.companion_mip_skip,
      0, 0, 0, 3, 1, NULL, k_comp_mip_skip_names, 4, "HD.EnableCompanionMaps", NULL, NULL, k_comp_mip_skip_vals },
    { "HD", "HotReloadHotkey", "SM5HD_KEY_RELOAD", "Hot-Reload Hotkey",
      "Packed (mods<<16 | vk), default 0x00030074 = Ctrl+Alt+F5 (0 disables)",
      SM5_PARAM_HOTKEY, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hd_cfg.hotkey_reload,
      0, (double)WIN_HOTKEY_PACK(WIN_MOD_CTRL | WIN_MOD_ALT, VK_F5), 0, 0x0007FFFF, 1,
      NULL, NULL, 0, "HD.HotReload", NULL, NULL },
    { "HD", "ToggleHotkey", "SM5HD_KEY_TOGGLE", "HD/Stock Toggle Hotkey",
      "Packed (mods<<16 | vk), default 0x00030075 = Ctrl+Alt+F6 (0 disables)",
      SM5_PARAM_HOTKEY, SM5_APPLY_LIVE, SM5_PF_NONE, &g_hd_cfg.hotkey_toggle,
      0, (double)WIN_HOTKEY_PACK(WIN_MOD_CTRL | WIN_MOD_ALT, VK_F6), 0, 0x0007FFFF, 1,
      NULL, NULL, 0, "HD.Enable", NULL, NULL },
    { "HD", "ActionHotReload", NULL, "Reload Loose DDS Now",
      "Immediately rescan overrides\\ and reload modified DDS textures",
      SM5_PARAM_ACTION, SM5_APPLY_LIVE, SM5_PF_NO_SAVE, NULL,
      0, 0, 0, 0, 0, NULL, NULL, 0, "HD.HotReload", NULL, on_action_hot_reload },
    { "HD", "ActionToggleHD", NULL, "Toggle HD / Stock Now",
      "Live swap all active textures between Full HD and Stock Original",
      SM5_PARAM_ACTION, SM5_APPLY_LIVE, SM5_PF_NO_SAVE, NULL,
      0, 0, 0, 0, 0, NULL, NULL, 0, "HD.Enable", NULL, on_action_toggle_hd },
};

void hd_tex_register_params(void)
{
    hd_config_init_defaults();
    sm5_param_register_list(k_hd_params, SM5_ARRAY_LEN(k_hd_params));
}

/* ---- Helpers ---- */
static inline void sync_stats_locked(void)
{
    g_hd_stats.active_count         = g_reg_active_count;
    g_hd_stats.vram_bytes           = g_reg_vram_bytes;
    g_hd_stats.companion_active     = g_reg_comp_active;
    g_hd_stats.companion_vram_bytes = g_reg_comp_vram_bytes;
}

static uint32_t choose_nrm_mip_skip(const hd_dds_info_t *info)
{
    uint32_t skip = (g_hd_cfg.companion_mip_skip > 0) ? (uint32_t)g_hd_cfg.companion_mip_skip : 0u;
    if (info && info->mips > 0u) {
        if (skip >= info->mips)
            skip = info->mips - 1u;
        while (skip > 0u && (((info->width >> skip) < 4u) || ((info->height >> skip) < 4u)))
            skip--;
    }
    return skip;
}

uint64_t hd_tex_get_vram_bytes(void)
{
    uint64_t v;
    if (InterlockedCompareExchange(&g_reg_cs_ready, 0, 0) == 0)
        return 0u;
    EnterCriticalSection(&g_reg_cs);
    v = (g_reg_target_vram_bytes > g_reg_vram_bytes) ? g_reg_target_vram_bytes : g_reg_vram_bytes;
    LeaveCriticalSection(&g_reg_cs);
    return v;
}

static hd_tls_state_t *get_tls(void)
{
    hd_tls_state_t *st;
    if (g_tls_idx == TLS_OUT_OF_INDEXES)
        return NULL;
    st = (hd_tls_state_t *)TlsGetValue(g_tls_idx);
    if (!st) {
        st = (hd_tls_state_t *)calloc(1, sizeof(hd_tls_state_t));
        if (st) {
            st->ui_entry_id = -1;
            TlsSetValue(g_tls_idx, st);
        }
    }
    return st;
}

static inline uint32_t ptr_hash(const void *p)
{
    uint32_t x = (uint32_t)(uintptr_t)p;
    x ^= x >> 16;
    x *= 0x85EBCA6Bu;
    x ^= x >> 13;
    return x & (HD_REG_CAP - 1u);
}

static hd_tex_record_t *reg_find_locked(const hd_tex_slot_t *p_slot)
{
    uint32_t idx = ptr_hash(p_slot);
    uint32_t k;
    for (k = 0u; k < HD_REG_CAP; k++) {
        hd_tex_record_t *r = &g_reg[(idx + k) & (HD_REG_CAP - 1u)];
        if (r->used == 0u)
            return NULL;
        if (r->used == 1u && r->p_slot == p_slot)
            return r;
    }
    return NULL;
}

static hd_tex_record_t *reg_upsert_locked(hd_tex_slot_t *p_slot,
                                          void **out_old_alb,
                                          IDirect3DTexture9 **out_old_nrm,
                                          IDirect3DTexture9 **out_old_gpu,
                                          IDirect3DTexture9 **out_old_stock)
{
    uint32_t idx = ptr_hash(p_slot);
    int first_tomb = -1;
    uint32_t k;

    *out_old_alb   = NULL;
    *out_old_nrm   = NULL;
    *out_old_gpu   = NULL;
    *out_old_stock = NULL;

    for (k = 0u; k < HD_REG_CAP; k++) {
        uint32_t pos = (idx + k) & (HD_REG_CAP - 1u);
        hd_tex_record_t *r = &g_reg[pos];
        if (r->used == 1u && r->p_slot == p_slot) {
            if (g_reg_vram_bytes >= r->vram_bytes)
                g_reg_vram_bytes -= r->vram_bytes;
            if (g_reg_target_vram_bytes >= r->target_vram_bytes)
                g_reg_target_vram_bytes -= r->target_vram_bytes;
            if (r->prefetch_ticket) {
                hd_io_release_ticket(r->prefetch_ticket);
                r->prefetch_ticket = NULL;
            }
            if (r->nrm_prefetch_ticket) {
                hd_io_release_ticket(r->nrm_prefetch_ticket);
                r->nrm_prefetch_ticket = NULL;
            }
            if (r->nrm_tex) {
                if (g_reg_comp_vram_bytes >= r->nrm_vram_bytes)
                    g_reg_comp_vram_bytes -= r->nrm_vram_bytes;
                if (g_reg_comp_active > 0u)
                    g_reg_comp_active--;
                *out_old_alb      = (void *)r->gpu_tex;
                *out_old_nrm      = r->nrm_tex;
                r->nrm_tex        = NULL;
                r->has_nrm        = 0u;
                r->nrm_uploaded   = 0u;
                r->nrm_vram_bytes = 0u;
            }
            /* Release whichever hidden twin we owned (the other was owned by p_slot). */
            if (r->showing_stock) {
                if (r->gpu_tex && r->gpu_tex != p_slot->p_texture)
                    *out_old_gpu = r->gpu_tex;
            } else {
                if (r->stock_tex && r->stock_tex != p_slot->p_texture)
                    *out_old_stock = r->stock_tex;
            }
            r->gpu_tex       = NULL;
            r->stock_tex     = NULL;
            r->showing_stock = 0u;
            r->gen           = ++g_reg_next_gen;
            return r;
        }
        if (r->used == 2u && first_tomb < 0)
            first_tomb = (int)pos;
        if (r->used == 0u) {
            uint32_t dst = (first_tomb >= 0) ? (uint32_t)first_tomb : pos;
            hd_tex_record_t *out = &g_reg[dst];
            memset(out, 0, sizeof(*out));
            out->used   = 1u;
            out->p_slot = p_slot;
            out->gen    = ++g_reg_next_gen;
            g_reg_active_count++;
            return out;
        }
    }
    if (first_tomb >= 0) {
        hd_tex_record_t *out = &g_reg[first_tomb];
        memset(out, 0, sizeof(*out));
        out->used   = 1u;
        out->p_slot = p_slot;
        out->gen    = ++g_reg_next_gen;
        g_reg_active_count++;
        return out;
    }
    return NULL;
}

static void unbind_tex_from_stages(void *p_ksg_dev, IDirect3DTexture9 *old_tex)
{
    IDirect3DDevice9 *d3d;
    hd_stage_cache_row_t *stages;
    uint32_t s;

    if (!sm5_is_valid_ptr(p_ksg_dev) || !old_tex)
        return;
    d3d    = hd_ksg_get_d3d9(p_ksg_dev);
    stages = hd_ksg_get_stage_cache(p_ksg_dev);
    if (!d3d || !stages)
        return;
    for (s = 0u; s < 8u; s++) {
        if (stages[s].p_texture == (IDirect3DBaseTexture9 *)old_tex) {
            IDirect3DDevice9_SetTexture(d3d, s, NULL);
            stages[s].p_texture       = NULL;
            stages[s].p_sampler_state = NULL;
        }
    }
}

static int build_stock_dds_info(uint32_t format_bits, hd_dds_info_t *out)
{
    uint32_t mips, w, h;
    uint8_t fmt_idx;

    memset(out, 0, sizeof(*out));
    mips    = (format_bits >> 4) & 0xFu;
    fmt_idx = (uint8_t)((format_bits >> 8) & 0xFFu);
    w       = 1u << ((format_bits >> 16) & 0xFu);
    h       = 1u << ((format_bits >> 20) & 0xFu);
    if (mips == 0u || w == 0u || h == 0u)
        return 0;

    out->width       = w;
    out->height      = h;
    out->mips        = mips;
    out->ksg_fmt_idx = fmt_idx;

    switch (fmt_idx) {
    case 0:
        out->d3d_fmt = D3DFMT_A8B8G8R8; out->is_compressed = 0; out->bytes_per_pixel = 4; return 1;
    case 1:
        out->d3d_fmt = D3DFMT_A8R8G8B8; out->is_compressed = 0; out->bytes_per_pixel = 4; return 1;
    case 6:
        out->d3d_fmt = MAKEFOURCC('D','X','T','1'); out->is_compressed = 1; out->block_bytes = 8; return 1;
    case 7:
        out->d3d_fmt = MAKEFOURCC('D','X','T','3'); out->is_compressed = 1; out->block_bytes = 16; return 1;
    case 8:
        out->d3d_fmt = MAKEFOURCC('D','X','T','5'); out->is_compressed = 1; out->block_bytes = 16; return 1;
    case 15:
        out->d3d_fmt = D3DFMT_L8; out->is_compressed = 0; out->bytes_per_pixel = 1; return 1;
    case 20:
        out->d3d_fmt = D3DFMT_A8L8; out->is_compressed = 0; out->bytes_per_pixel = 2; return 1;
    default:
        return 0;
    }
}

static uint32_t calc_orig_gt1g_2d_bytes(uint32_t format_bits)
{
    uint32_t mips    = (format_bits >> 4) & 0xFu;
    uint8_t  fmt_idx = (uint8_t)((format_bits >> 8) & 0xFFu);
    uint32_t w       = 1u << ((format_bits >> 16) & 0xFu);
    uint32_t h       = 1u << ((format_bits >> 20) & 0xFu);
    const uint32_t *bpp_lut = (const uint32_t *)g_va.hd.dat_fmt_bpp_lut;
    uint32_t bpp     = (bpp_lut && fmt_idx < 32u) ? bpp_lut[fmt_idx] : 0u;
    int is_dxt       = (fmt_idx < 32u && (((1u << fmt_idx) & 0x701C0u) != 0u));
    uint32_t total   = 0u;
    uint32_t m;

    for (m = 0u; m < mips; m++) {
        if (is_dxt) {
            uint32_t bw  = (w < 4u) ? 1u : (w >> 2);
            uint32_t bh  = (h < 4u) ? 1u : (h >> 2);
            uint32_t bsz = (bpp == 4u) ? 8u : 16u;
            total += bw * bh * bsz;
        } else {
            total += w * h * (bpp >> 3);
        }
        if (w > 1u) w >>= 1;
        if (h > 1u) h >>= 1;
    }
    return total;
}

static int path_starts_with_ci(const char *s, const char *prefix)
{
    if (!s || !prefix)
        return 0;
    while (*prefix) {
        char a = *s++;
        char b = *prefix++;
        if (a >= 'A' && a <= 'Z') a = (char)(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = (char)(b + ('a' - 'A'));
        if (a != b)
            return 0;
    }
    return 1;
}

static int should_upgrade_aniso(int entry_id, uint32_t mips, uint32_t addr_uv)
{
    const char *path;
    if (!g_hd_cfg.fix_3d_aniso || mips <= 1u)
        return 0;
    path = (entry_id >= 0) ? hd_vfs_entry_path(entry_id) : NULL;
    /* Terrain weight maps (sWMap / far_weight) use CLAMP+CLAMP (0x11) across stock + virtual slots */
    if ((path && path_starts_with_ci(path, "stage/ground/")) ||
        (entry_id >= 2840 && entry_id <= 2874) || (entry_id >= 2920 && entry_id <= 2954)) {
        if ((addr_uv & 0xFFu) == 0x11u)
            return 0;
    }
    if (path && path_starts_with_ci(path, "ui/"))
        return 0;
    return 1;
}

static uint32_t compute_init_skip(const hd_vfs_source_t *src, uint32_t target_skip)
{
    uint32_t tail_skip;
    if (!g_hd_cfg.progressive_streaming || !src->info_valid || src->info.mips <= 1u)
        return target_skip;
    tail_skip = src->tail_start_mip;
    if (tail_skip == 0u)
        tail_skip = hd_dds_calc_tail_start(&src->info, (uint32_t)g_hd_cfg.stream_tail_max_dim);
    if (tail_skip > target_skip && tail_skip < src->info.mips)
        return tail_skip;
    return target_skip;
}

static float choose_hd_lod_bias(int entry_id, uint32_t mips)
{
    const char *path;
    if (mips <= 1u)
        return 0.0f;
    if (entry_id == -1)
        return g_hd_cfg.unit_lod_bias;
    path = hd_vfs_entry_path(entry_id);
    /* 3D units (officers/soldiers/horses/siege), weapons/flags, and by_hash moving drops */
    if (path && (path_starts_with_ci(path, "action/unit/") ||
                 path_starts_with_ci(path, "action/weapon/")))
        return g_hd_cfg.unit_lod_bias;
    /* Static 3D stage object models (stock + ported virtual slots) */
    if ((path && path_starts_with_ci(path, "stage/obj/")) ||
        (entry_id >= 2600 && entry_id <= 2634))
        return g_hd_cfg.stage_obj_lod_bias;
    return g_hd_cfg.hd_lod_bias;
}

static void fill_hd_slot_desc(hd_tex_slot_t *p_slot, uint32_t sampler_word,
                              uint32_t w, uint32_t h, uint32_t mips,
                              uint8_t ksg_fmt_idx, int entry_id)
{
    uint16_t addr_u = (uint16_t)(sampler_word & 0xFu);
    uint16_t addr_v = (uint16_t)((sampler_word >> 4) & 0xFu);
    uint8_t mag     = (uint8_t)((sampler_word >> 12) & 0xFu);
    uint8_t min     = (uint8_t)((sampler_word >> 16) & 0xFu);
    uint8_t mipf;
    uint32_t mips_clamped;

    p_slot->n_addr_uvw_word = (uint16_t)(addr_u | (addr_v << 4));
    if (min == 1u && should_upgrade_aniso(entry_id, mips, sampler_word & 0xFFu)) {
        min = 2u; /* D3DTEXF_ANISOTROPIC */
        InterlockedIncrement(&g_hd_stats.aniso_upgraded);
    }
    p_slot->n_min_mag_filter   = (uint8_t)(mag | (min << 4));
    mipf                       = (mips <= 1u) ? 0u : (uint8_t)((sampler_word >> 20) & 0xFu);
    p_slot->n_mip_filter       = (uint8_t)(mipf & 0xFu);
    p_slot->n_aniso_index      = (uint8_t)((sampler_word >> 24) & 0xFu);
    p_slot->n_max_mip_level    = 0u;
    p_slot->n_applied_mip_skip = 0u;
    p_slot->pad_0F             = 0u;
    p_slot->f_lod_bias         = choose_hd_lod_bias(entry_id, mips);
    p_slot->unk_14             = 0u;
    p_slot->n_width_18         = (uint16_t)(w > 65535u ? 65535u : w);
    p_slot->n_height_1A        = (uint16_t)(h > 65535u ? 65535u : h);
    p_slot->n_field_1C         = 1u;
    mips_clamped               = (mips > 31u) ? 31u : mips;
    p_slot->n_format_mips_1E   = (uint16_t)(ksg_fmt_idx | (mips_clamped << 11));
}

static void update_slot_dims(hd_tex_slot_t *p_slot, uint32_t w, uint32_t h,
                             uint32_t mips, uint8_t ksg_fmt_idx)
{
    uint32_t mips_clamped = (mips > 31u) ? 31u : mips;
    p_slot->n_width_18       = (uint16_t)(w > 65535u ? 65535u : w);
    p_slot->n_height_1A      = (uint16_t)(h > 65535u ? 65535u : h);
    p_slot->n_format_mips_1E = (uint16_t)(ksg_fmt_idx | (mips_clamped << 11));
    if (mips <= 1u)
        p_slot->n_mip_filter = (uint8_t)(p_slot->n_mip_filter & 0xF0u);
}

static int upload_source_sync(IDirect3DDevice9 *d3d, const hd_vfs_source_t *src,
                              uint32_t mip_skip, IDirect3DTexture9 *dst_tex)
{
    if (src->kind == HD_SRC_PAK_ENTRY) {
        uint8_t *buf = NULL;
        uint32_t bytes = 0u, disk_bytes = 0u;
        int ok;
        if (!hd_sm5pak_read_mips(src->pak_idx, src->pak_ent_idx, mip_skip, 0u,
                                 &buf, &bytes, &disk_bytes))
            return 0;
        InterlockedExchangeAdd64((volatile LONGLONG *)&g_hd_stats.io_bytes_read, (LONGLONG)disk_bytes);
        InterlockedExchangeAdd64((volatile LONGLONG *)&g_hd_stats.io_bytes_decoded, (LONGLONG)bytes);
        ok = hd_dds_upload_mem(d3d, buf, bytes, &src->info, mip_skip, dst_tex);
        free(buf);
        return ok;
    }
    if (src->kind == HD_SRC_DDS_FILE && src->dds_path[0])
        return hd_dds_upload_file(d3d, src->dds_path, &src->info, mip_skip, dst_tex);
    return 0;
}

/* External asm helpers (defined below) */
extern uint8_t  hd_call_orig_create_tex2d(uint32_t mip_lim, hd_tex_slot_t *p_slot,
                                          void *p_dev, uint32_t fmt_bits,
                                          uint32_t sampler_word, int mip_skip);
extern uint8_t  hd_call_orig_upload_tex2d(uint32_t *p_fmt_bits, hd_byte_stream_t *p_stream,
                                          hd_tex_slot_t *p_slot);
extern uint32_t hd_stream_skip_thiscall(hd_byte_stream_t *p_stream, uint32_t bytes);

extern void hd_detour_load_ui_pack(void);
extern void hd_detour_create_up_g1t(void);
extern void hd_detour_create_g1t(void);
extern void hd_detour_upload_g1t(void);
extern void hd_call_create_tex2d_stub(void);
extern void hd_call_upload_tex2d_stub(void);
extern void hd_detour_ctx_release(void);

/* ---- C Callbacks Invoked by Naked Asm Stubs ---- */

void __attribute__((used, cdecl, force_align_arg_pointer)) hd_on_ui_pack_enter_c(int ui_entry_id)
{
    hd_tls_state_t *tls = get_tls();
    if (tls)
        tls->ui_entry_id = ui_entry_id;
}

void __attribute__((used, cdecl, force_align_arg_pointer)) hd_on_ui_pack_leave_c(void)
{
    hd_tls_state_t *tls = get_tls();
    if (tls)
        tls->ui_entry_id = -1;
}

void __attribute__((used, cdecl, force_align_arg_pointer)) hd_on_gt1g_enter_c(hd_byte_stream_t *p_stream, uint32_t flags)
{
    hd_tls_state_t *tls;
    hd_gt1g_frame_t *f;
    const uint8_t *gt1g_base = NULL;
    size_t gt1g_avail = 0u;

    InterlockedIncrement(&g_hd_stats.containers_seen);
    tls = get_tls();
    if (!tls)
        return;
    if (tls->depth >= HD_TLS_STACK_MAX) {
        tls->depth++;
        return;
    }

    f = &tls->frames[tls->depth++];
    memset(f, 0, sizeof(*f));
    f->entry_id = (tls->ui_entry_id >= 0) ? tls->ui_entry_id : -1;
    f->flags    = flags;
    QueryPerformanceCounter(&f->t_enter);

    if (sm5_is_valid_ptr(p_stream) &&
        (uintptr_t)p_stream->vftable == g_va.hd.dat_stream_vftable &&
        sm5_is_valid_ptr(p_stream->p_data) &&
        p_stream->n_position < p_stream->n_size) {
        gt1g_base  = p_stream->p_data + p_stream->n_position;
        gt1g_avail = (size_t)(p_stream->n_size - p_stream->n_position);

        if (f->entry_id < 0) {
            int eid = hd_vfs_lookup_block(p_stream->p_data);
            if (eid < 0 && gt1g_base != p_stream->p_data)
                eid = hd_vfs_lookup_block(gt1g_base);
            f->entry_id = eid;
        }
        f->sample_hash = hd_vfs_sample_gt1g_hash(gt1g_base, gt1g_avail);
    }

    f->vfs_cont = hd_vfs_find_container_ex(f->entry_id, gt1g_base, gt1g_avail, &f->sample_hash);

    /* Parallel prefetch fan-out for flags==3 (Create+Upload single-pass containers) */
    if (f->vfs_cont && flags == 3u) {
        uint16_t indices[HD_MAX_TEX_PER_CONT];
        uint32_t n = hd_vfs_enum_container_indices(f->vfs_cont, indices, HD_MAX_TEX_PER_CONT);
        if (n > 1u) {
            f->batch_tickets = (hd_io_ticket_t **)calloc(HD_MAX_TEX_PER_CONT, sizeof(hd_io_ticket_t *));
            f->batch_skips   = (uint32_t *)calloc(HD_MAX_TEX_PER_CONT, sizeof(uint32_t));
            if (f->batch_tickets && f->batch_skips) {
                uint64_t proj_vram = hd_tex_get_vram_bytes();
                uint32_t i;
                for (i = 0u; i < n; i++) {
                    uint16_t ti = indices[i];
                    hd_vfs_source_t src;
                    if (hd_vfs_get_source(f->vfs_cont, ti, &src) && src.info_valid) {
                        uint32_t tskip = hd_dds_choose_mip_skip(&src.info, proj_vram);
                        uint32_t iskip = compute_init_skip(&src, tskip);
                        f->batch_skips[ti]   = iskip;
                        f->batch_tickets[ti] = hd_io_submit_prefetch(&src, iskip);
                        proj_vram += hd_dds_chain_bytes(&src.info, iskip, src.info.mips - iskip);
                    }
                }
            }
        }
        if (g_hd_cfg.enable_companion_maps) {
            uint16_t nidx[HD_MAX_TEX_PER_CONT];
            uint32_t nn = hd_vfs_enum_companion_indices(f->vfs_cont, nidx, HD_MAX_TEX_PER_CONT);
            if (nn > 0u) {
                f->batch_nrm_tickets = (hd_io_ticket_t **)calloc(HD_MAX_TEX_PER_CONT, sizeof(hd_io_ticket_t *));
                f->batch_nrm_skips   = (uint32_t *)calloc(HD_MAX_TEX_PER_CONT, sizeof(uint32_t));
                if (f->batch_nrm_tickets && f->batch_nrm_skips) {
                    uint32_t i;
                    for (i = 0u; i < nn; i++) {
                        uint16_t ti = nidx[i];
                        hd_vfs_source_t nsrc;
                        if (hd_vfs_get_companion_source(f->vfs_cont, ti, &nsrc) && nsrc.info_valid) {
                            uint32_t nskip = choose_nrm_mip_skip(&nsrc.info);
                            f->batch_nrm_skips[ti]   = nskip;
                            f->batch_nrm_tickets[ti] = hd_io_submit_prefetch(&nsrc, nskip);
                        }
                    }
                }
            }
        }
    }

    if (f->vfs_cont) {
        SM5_LOGD("hd_tex", "gt1g enter: flags=%u entry=%d (%s) hash=%016llX -> OVERRIDE_MOUNTED",
                 flags, f->entry_id, hd_vfs_entry_path(f->entry_id),
                 (unsigned long long)f->sample_hash);
    }
}

void __attribute__((used, cdecl, force_align_arg_pointer)) hd_on_gt1g_leave_c(void)
{
    hd_tls_state_t *tls = get_tls();
    if (!tls || tls->depth <= 0)
        return;
    tls->depth--;
    if (tls->depth < HD_TLS_STACK_MAX) {
        hd_gt1g_frame_t *f = &tls->frames[tls->depth];
        uint32_t i;

        if (f->batch_tickets) {
            for (i = 0u; i < HD_MAX_TEX_PER_CONT; i++) {
                if (f->batch_tickets[i]) {
                    hd_io_release_ticket(f->batch_tickets[i]);
                    f->batch_tickets[i] = NULL;
                }
            }
            free(f->batch_tickets);
            f->batch_tickets = NULL;
        }
        if (f->batch_skips) {
            free(f->batch_skips);
            f->batch_skips = NULL;
        }
        if (f->batch_nrm_tickets) {
            for (i = 0u; i < HD_MAX_TEX_PER_CONT; i++) {
                if (f->batch_nrm_tickets[i]) {
                    hd_io_release_ticket(f->batch_nrm_tickets[i]);
                    f->batch_nrm_tickets[i] = NULL;
                }
            }
            free(f->batch_nrm_tickets);
            f->batch_nrm_tickets = NULL;
        }
        if (f->batch_nrm_skips) {
            free(f->batch_nrm_skips);
            f->batch_nrm_skips = NULL;
        }

        if (f->overridden_in_frame > 0u || f->uploaded_in_frame > 0u) {
            LARGE_INTEGER t1, freq;
            double ms;
            QueryPerformanceFrequency(&freq);
            QueryPerformanceCounter(&t1);
            ms = freq.QuadPart
               ? (double)(t1.QuadPart - f->t_enter.QuadPart) * 1000.0 / (double)freq.QuadPart
               : 0.0;
            SM5_LOGD("hd_tex",
                     "Container done: entry=%d (%s) flags=%u created=%u uploaded=%u vram=%.2fMB elapsed=%.1fms",
                     f->entry_id, hd_vfs_entry_path(f->entry_id), f->flags,
                     f->overridden_in_frame, f->uploaded_in_frame,
                     (double)f->vram_in_frame / (1024.0 * 1024.0), ms);
        }
    }
}

uint8_t __attribute__((used, cdecl, force_align_arg_pointer)) hd_create_tex2d_c(
    void *p_ksg_dev, hd_tex_slot_t *p_slot, uint32_t tex_idx,
    uint32_t format_bits, uint32_t sampler_word, int mip_skip, uint32_t mip_lim)
{
    hd_tls_state_t *tls = get_tls();
    hd_gt1g_frame_t *frame = (tls && tls->depth > 0 && tls->depth <= HD_TLS_STACK_MAX)
                           ? &tls->frames[tls->depth - 1]
                           : NULL;
    int entry_id         = frame ? frame->entry_id : -1;
    uint64_t sample_hash = frame ? frame->sample_hash : 0u;
    hd_vfs_source_t src;
    int bypass_new = (!g_hd_cfg.instant_toggle && InterlockedCompareExchange(&g_hd_bypass, 0, 0) != 0);
    int has_src    = (!bypass_new && frame && frame->vfs_cont)
                   ? hd_vfs_get_source(frame->vfs_cont, tex_idx, &src)
                   : 0;

    if (has_src && sm5_is_valid_ptr(p_slot)) {
        if (!src.info_valid && src.kind == HD_SRC_DDS_FILE) {
            if (hd_dds_probe_file(src.dds_path, &src.info, &src.mtime)) {
                src.info_valid     = 1u;
                src.tail_start_mip = hd_dds_calc_tail_start(&src.info, (uint32_t)g_hd_cfg.stream_tail_max_dim);
            }
        }

        if (src.info_valid) {
            IDirect3DDevice9 *d3d = hd_ksg_get_d3d9(p_ksg_dev);
            uint64_t cur_vram     = hd_tex_get_vram_bytes();
            uint32_t target_skip  = hd_dds_choose_mip_skip(&src.info, cur_vram);
            uint32_t init_skip    = compute_init_skip(&src, target_skip);
            hd_io_ticket_t *ticket = NULL;
            IDirect3DTexture9 *gpu_tex = NULL;
            uint32_t rw = 0u, rh = 0u, rmips = 0u;
            uint64_t rbytes = 0u;

            if (frame && frame->batch_tickets && tex_idx < HD_MAX_TEX_PER_CONT && frame->batch_tickets[tex_idx]) {
                if (frame->batch_skips[tex_idx] == init_skip) {
                    ticket = frame->batch_tickets[tex_idx];
                    frame->batch_tickets[tex_idx] = NULL;
                } else {
                    hd_io_release_ticket(frame->batch_tickets[tex_idx]);
                    frame->batch_tickets[tex_idx] = NULL;
                }
            }
            if (!ticket && frame && frame->flags == 1u)
                ticket = hd_io_submit_prefetch(&src, init_skip);

            if (hd_dds_create_default_tex(d3d, &src.info, init_skip, &gpu_tex, &rw, &rh, &rmips, &rbytes)) {
                hd_tex_ctx_list_t *ctx_list = (hd_tex_ctx_list_t *)((uint8_t *)p_slot - (size_t)tex_idx * 32u - 24u);
                IDirect3DTexture9 *nrm_tex = NULL;
                hd_vfs_source_t nrm_src;
                hd_io_ticket_t *nrm_ticket = NULL;
                uint32_t nrm_skip = 0u;
                uint64_t nrm_bytes = 0u;
                int has_nrm = 0;
                void *old_alb = NULL;
                IDirect3DTexture9 *old_nrm = NULL;
                IDirect3DTexture9 *old_gpu = NULL;
                IDirect3DTexture9 *old_stock = NULL;
                hd_tex_record_t *rec;

                if (!sm5_is_valid_ptr(ctx_list) || ctx_list->vftable != g_va.hd.dat_tex_ctx_list_vft)
                    ctx_list = NULL;

                p_slot->p_texture = gpu_tex;
                fill_hd_slot_desc(p_slot, sampler_word, rw, rh, rmips, src.info.ksg_fmt_idx, entry_id);

                if (g_hd_cfg.enable_companion_maps && frame && frame->vfs_cont &&
                    hd_vfs_get_companion_source(frame->vfs_cont, tex_idx, &nrm_src)) {
                    if (!nrm_src.info_valid && nrm_src.kind == HD_SRC_DDS_FILE) {
                        if (hd_dds_probe_file(nrm_src.dds_path, &nrm_src.info, &nrm_src.mtime))
                            nrm_src.info_valid = 1u;
                    }
                    if (nrm_src.info_valid) {
                        nrm_skip = choose_nrm_mip_skip(&nrm_src.info);
                        if (frame->batch_nrm_tickets && tex_idx < HD_MAX_TEX_PER_CONT && frame->batch_nrm_tickets[tex_idx]) {
                            if (frame->batch_nrm_skips[tex_idx] == nrm_skip) {
                                nrm_ticket = frame->batch_nrm_tickets[tex_idx];
                                frame->batch_nrm_tickets[tex_idx] = NULL;
                            } else {
                                hd_io_release_ticket(frame->batch_nrm_tickets[tex_idx]);
                                frame->batch_nrm_tickets[tex_idx] = NULL;
                            }
                        }
                        if (!nrm_ticket && frame->flags == 1u)
                            nrm_ticket = hd_io_submit_prefetch(&nrm_src, nrm_skip);
                        if (hd_dds_create_default_tex(d3d, &nrm_src.info, nrm_skip, &nrm_tex,
                                                      NULL, NULL, NULL, &nrm_bytes)) {
                            has_nrm = 1;
                        } else {
                            if (nrm_ticket) {
                                hd_io_release_ticket(nrm_ticket);
                                nrm_ticket = NULL;
                            }
                            InterlockedIncrement(&g_hd_stats.companion_fail);
                        }
                    }
                }

                EnterCriticalSection(&g_reg_cs);
                rec = reg_upsert_locked(p_slot, &old_alb, &old_nrm, &old_gpu, &old_stock);
                if (rec) {
                    rec->p_ctx_list        = ctx_list;
                    rec->gpu_tex           = gpu_tex;
                    rec->source            = src;
                    rec->mip_skip          = init_skip;
                    rec->target_mip_skip   = target_skip;
                    rec->cur_w             = rw;
                    rec->cur_h             = rh;
                    rec->cur_mips          = rmips;
                    rec->vram_bytes        = rbytes;
                    rec->target_vram_bytes = hd_dds_chain_bytes(&src.info, target_skip, src.info.mips - target_skip);
                    rec->entry_id          = entry_id;
                    rec->sample_hash       = sample_hash;
                    rec->tex_idx           = (uint16_t)tex_idx;
                    rec->uploaded          = 0u;
                    rec->lod_bias_synced   = 0u;
                    rec->hd_lod_bias       = p_slot->f_lod_bias;
                    rec->stock_lod_bias    = 0.0f;
                    rec->prefetch_ticket   = ticket;
                    ticket = NULL;
                    g_reg_vram_bytes        += rbytes;
                    g_reg_target_vram_bytes += rec->target_vram_bytes;
                    if (has_nrm && nrm_tex) {
                        rec->nrm_tex             = nrm_tex;
                        rec->nrm_source          = nrm_src;
                        rec->has_nrm             = 1u;
                        rec->nrm_uploaded        = 0u;
                        rec->nrm_mip_skip        = nrm_skip;
                        rec->nrm_vram_bytes      = nrm_bytes;
                        rec->nrm_prefetch_ticket = nrm_ticket;
                        nrm_tex    = NULL;
                        nrm_ticket = NULL;
                        g_reg_comp_active++;
                        g_reg_comp_vram_bytes += nrm_bytes;
                    }
                    sync_stats_locked();
                }
                LeaveCriticalSection(&g_reg_cs);

                if (old_alb && old_nrm)
                    gfx_pbr_unregister_normal_map(old_alb);
                if (old_nrm)
                    IDirect3DTexture9_Release(old_nrm);
                if (old_gpu)
                    IDirect3DTexture9_Release(old_gpu);
                if (old_stock)
                    IDirect3DTexture9_Release(old_stock);
                if (ticket)
                    hd_io_release_ticket(ticket);
                if (nrm_ticket)
                    hd_io_release_ticket(nrm_ticket);
                if (nrm_tex)
                    IDirect3DTexture9_Release(nrm_tex);

                if (src.kind == HD_SRC_PAK_ENTRY)
                    InterlockedIncrement(&g_hd_stats.pak_hits);
                else
                    InterlockedIncrement(&g_hd_stats.dds_hits);

                if (frame) {
                    frame->overridden_in_frame++;
                    frame->vram_in_frame += rbytes;
                }

                SM5_LOGD("hd_tex",
                         "CREATE entry=%d[%u] slot=%p -> %ux%u mips=%u (skip=%u->%u) fmt=0x%08X (%.2f MB) [%s]",
                         entry_id, tex_idx, (void *)p_slot, rw, rh, rmips, init_skip, target_skip,
                         (unsigned)src.info.d3d_fmt, (double)rbytes / (1024.0 * 1024.0),
                         (src.kind == HD_SRC_PAK_ENTRY) ? hd_sm5pak_get_name(src.pak_idx) : src.dds_path);
                return 1u;
            }
            if (ticket)
                hd_io_release_ticket(ticket);
        }
        InterlockedIncrement(&g_hd_stats.overrides_fail);
        SM5_LOGW("hd_tex", "Override create failed for entry=%d[%u], falling back to stock", entry_id, tex_idx);
    }

    {
        int use_mip_skip = g_hd_cfg.bypass_mip_skip ? 0 : mip_skip;
        uint8_t ok = hd_call_orig_create_tex2d(mip_lim, p_slot, p_ksg_dev, format_bits, sampler_word, use_mip_skip);
        if (ok && sm5_is_valid_ptr(p_slot)) {
            uint32_t mips = (p_slot->n_format_mips_1E >> 11) & 0x1Fu;
            uint8_t  minf = (p_slot->n_min_mag_filter >> 4) & 0xFu;
            if (minf == 1u && should_upgrade_aniso(entry_id, mips, p_slot->n_addr_uvw_word & 0xFFu)) {
                p_slot->n_min_mag_filter = (uint8_t)((p_slot->n_min_mag_filter & 0x0Fu) | (2u << 4));
                InterlockedIncrement(&g_hd_stats.aniso_upgraded);
            }
        }
        return ok;
    }
}

uint8_t __attribute__((used, cdecl, force_align_arg_pointer)) hd_upload_tex2d_c(
    uint32_t *p_format_bits, hd_byte_stream_t *p_stream, hd_tex_slot_t *p_slot)
{
    hd_tex_record_t local_rec;
    hd_io_ticket_t *ticket = NULL;
    hd_io_ticket_t *nrm_ticket = NULL;
    int is_hd = 0;
    void *ksg_dev;
    IDirect3DDevice9 *d3d;
    uint32_t orig_bytes;
    IDirect3DTexture9 *stock_tex = NULL;
    IDirect3DTexture9 *old_stock = NULL;
    uint32_t sw = 0u, sh = 0u, smips = 0u;
    uint8_t sfmt_idx = 0u;
    int uploaded_ok = 0;
    int nrm_uploaded_ok = 0;
    void *notify_alb = NULL;
    void *notify_nrm = NULL;
    hd_tex_record_t *rec;
    hd_tls_state_t *tls;

    if (!sm5_is_valid_ptr(p_slot))
        return hd_call_orig_upload_tex2d(p_format_bits, p_stream, p_slot);

    EnterCriticalSection(&g_reg_cs);
    rec = reg_find_locked(p_slot);
    if (rec && rec->gpu_tex) {
        local_rec              = *rec;
        ticket                 = rec->prefetch_ticket;
        rec->prefetch_ticket   = NULL;
        nrm_ticket             = rec->nrm_prefetch_ticket;
        rec->nrm_prefetch_ticket = NULL;
        is_hd                  = 1;
    }
    LeaveCriticalSection(&g_reg_cs);

    if (!is_hd)
        return hd_call_orig_upload_tex2d(p_format_bits, p_stream, p_slot);

    ksg_dev = (g_va.d3d.dat_dx9dev_ptr) ? *(void * const *)g_va.d3d.dat_dx9dev_ptr : NULL;
    d3d     = hd_ksg_get_d3d9(ksg_dev);
    orig_bytes = sm5_is_valid_ptr(p_format_bits) ? calc_orig_gt1g_2d_bytes(*p_format_bits) : 0u;

    /* 1) Capture optional stock twin BEFORE skipping stream bytes */
    if (g_hd_cfg.instant_toggle && d3d && orig_bytes > 0u && sm5_is_valid_ptr(p_stream) &&
        (uintptr_t)p_stream->vftable == g_va.hd.dat_stream_vftable &&
        sm5_is_valid_ptr(p_stream->p_data) && p_stream->n_position <= p_stream->n_size &&
        orig_bytes <= p_stream->n_size - p_stream->n_position) {
        hd_dds_info_t sinfo;
        if (build_stock_dds_info(*p_format_bits, &sinfo)) {
            if (hd_dds_create_and_upload_managed(d3d, p_stream->p_data + p_stream->n_position,
                                                 orig_bytes, &sinfo, &stock_tex, &sw, &sh, &smips))
                sfmt_idx = sinfo.ksg_fmt_idx;
        }
    }

    if (orig_bytes > 0u && sm5_is_valid_ptr(p_stream) && sm5_is_valid_ptr(p_stream->vftable))
        hd_stream_skip_thiscall(p_stream, orig_bytes);
    p_slot->n_applied_mip_skip = 0u;

    /* 2) Upload HD diffuse texture: prefer prefetched worker buffer, else sync fallback */
    if (ticket) {
        uint8_t *buf = NULL;
        uint32_t bytes = 0u;
        if (hd_io_take_prefetch(ticket, &buf, &bytes)) {
            uploaded_ok = hd_dds_upload_mem(d3d, buf, bytes, &local_rec.source.info,
                                            local_rec.mip_skip, local_rec.gpu_tex);
            hd_io_free_buf(buf, bytes);
        }
        hd_io_release_ticket(ticket);
    }
    if (!uploaded_ok)
        uploaded_ok = upload_source_sync(d3d, &local_rec.source, local_rec.mip_skip, local_rec.gpu_tex);

    if (!uploaded_ok) {
        if (nrm_ticket)
            hd_io_release_ticket(nrm_ticket);
        if (stock_tex)
            IDirect3DTexture9_Release(stock_tex);
        InterlockedIncrement(&g_hd_stats.overrides_fail);
        SM5_LOGW("hd_tex", "HD upload failed for entry=%d[%u]", local_rec.entry_id, local_rec.tex_idx);
        return 0u;
    }

    /* 2b) Upload companion BC5 normal map if created for this slot */
    if (local_rec.has_nrm && local_rec.nrm_tex) {
        if (nrm_ticket) {
            uint8_t *nbuf = NULL;
            uint32_t nbytes = 0u;
            if (hd_io_take_prefetch(nrm_ticket, &nbuf, &nbytes)) {
                nrm_uploaded_ok = hd_dds_upload_mem(d3d, nbuf, nbytes, &local_rec.nrm_source.info,
                                                    local_rec.nrm_mip_skip, local_rec.nrm_tex);
                hd_io_free_buf(nbuf, nbytes);
            }
            hd_io_release_ticket(nrm_ticket);
            nrm_ticket = NULL;
        }
        if (!nrm_uploaded_ok)
            nrm_uploaded_ok = upload_source_sync(d3d, &local_rec.nrm_source, local_rec.nrm_mip_skip, local_rec.nrm_tex);
        if (nrm_uploaded_ok)
            InterlockedIncrement(&g_hd_stats.companion_ok);
        else
            InterlockedIncrement(&g_hd_stats.companion_fail);
    } else if (nrm_ticket) {
        hd_io_release_ticket(nrm_ticket);
        nrm_ticket = NULL;
    }

    EnterCriticalSection(&g_reg_cs);
    rec = reg_find_locked(p_slot);
    if (rec && rec->gen == local_rec.gen) {
        rec->uploaded = 1u;
        if (nrm_uploaded_ok && rec->nrm_tex)
            rec->nrm_uploaded = 1u;
        if (stock_tex) {
            if (rec->stock_tex && rec->stock_tex != p_slot->p_texture)
                old_stock = rec->stock_tex;
            rec->stock_tex     = stock_tex;
            rec->stock_w       = sw;
            rec->stock_h       = sh;
            rec->stock_mips    = smips;
            rec->stock_fmt_idx = sfmt_idx;
            stock_tex = NULL;

            if (InterlockedCompareExchange(&g_hd_bypass, 0, 0) != 0) {
                p_slot->p_texture  = rec->stock_tex;
                p_slot->f_lod_bias = rec->stock_lod_bias;
                update_slot_dims(p_slot, rec->stock_w, rec->stock_h, rec->stock_mips, rec->stock_fmt_idx);
                rec->showing_stock = 1u;
            }
        }
        if (rec->nrm_uploaded && rec->nrm_tex && rec->gpu_tex && !rec->showing_stock) {
            notify_alb = (void *)rec->gpu_tex;
            notify_nrm = (void *)rec->nrm_tex;
        }
    }
    LeaveCriticalSection(&g_reg_cs);

    if (notify_alb && notify_nrm)
        gfx_pbr_register_normal_map(notify_alb, notify_nrm);
    if (old_stock)
        IDirect3DTexture9_Release(old_stock);
    if (stock_tex)
        IDirect3DTexture9_Release(stock_tex);

    InterlockedIncrement(&g_hd_stats.overrides_ok);

    tls = get_tls();
    if (tls && tls->depth > 0 && tls->depth <= HD_TLS_STACK_MAX) {
        hd_gt1g_frame_t *frame = &tls->frames[tls->depth - 1];
        frame->uploaded_in_frame++;
        if (frame->flags == 2u)
            frame->vram_in_frame += local_rec.vram_bytes;
    }

    /* 3) Progressive Mip Streaming: enqueue async promotion if loaded at MipTail */
    if (local_rec.target_mip_skip < local_rec.mip_skip) {
        hd_stream_enqueue_promote(p_slot, local_rec.gen, &local_rec.source,
                                  local_rec.target_mip_skip, local_rec.entry_id, local_rec.tex_idx);
    }

    return 1u;
}

/* ---- Render-Thread Promotion, Hot-Reload & Instant Toggle ---- */

int hd_tex_apply_promoted(void *p_ksg_dev, hd_tex_slot_t *p_slot, uint32_t gen,
                          const hd_dds_info_t *info, uint32_t new_mip_skip,
                          const uint8_t *raw_mips, uint32_t raw_bytes)
{
    IDirect3DDevice9 *d3d = hd_ksg_get_d3d9(p_ksg_dev);
    hd_tex_record_t *rec;
    int still_valid;
    IDirect3DTexture9 *new_tex = NULL;
    IDirect3DTexture9 *old_tex = NULL;
    IDirect3DTexture9 *comp_nrm = NULL;
    uint32_t rw = 0u, rh = 0u, rmips = 0u;
    uint64_t rbytes = 0u;
    int entry_id = -1;
    uint16_t tex_idx = 0u;
    int swapped = 0;

    if (!d3d || !sm5_is_valid_ptr(p_slot) || !info || !raw_mips)
        return 0;

    EnterCriticalSection(&g_reg_cs);
    rec         = reg_find_locked(p_slot);
    still_valid = (rec && rec->gen == gen && rec->gpu_tex && new_mip_skip < rec->mip_skip);
    LeaveCriticalSection(&g_reg_cs);
    if (!still_valid)
        return 0;

    if (!hd_dds_create_default_tex(d3d, info, new_mip_skip, &new_tex, &rw, &rh, &rmips, &rbytes))
        return 0;
    if (!hd_dds_upload_mem(d3d, raw_mips, raw_bytes, info, new_mip_skip, new_tex)) {
        IDirect3DTexture9_Release(new_tex);
        return 0;
    }

    EnterCriticalSection(&g_reg_cs);
    rec = reg_find_locked(p_slot);
    if (rec && rec->gen == gen && rec->p_slot == p_slot && rec->gpu_tex && new_mip_skip < rec->mip_skip) {
        old_tex = rec->gpu_tex;
        if (!rec->showing_stock) {
            p_slot->p_texture = new_tex;
            update_slot_dims(p_slot, rw, rh, rmips, info->ksg_fmt_idx);
            if (rec->nrm_tex && rec->nrm_uploaded)
                comp_nrm = rec->nrm_tex;
        }
        if (g_reg_vram_bytes >= rec->vram_bytes)
            g_reg_vram_bytes -= rec->vram_bytes;
        rec->gpu_tex    = new_tex;
        rec->mip_skip   = new_mip_skip;
        rec->cur_w      = rw;
        rec->cur_h      = rh;
        rec->cur_mips   = rmips;
        rec->vram_bytes = rbytes;
        g_reg_vram_bytes += rbytes;
        sync_stats_locked();
        entry_id = rec->entry_id;
        tex_idx  = rec->tex_idx;
        swapped  = 1;
    }
    LeaveCriticalSection(&g_reg_cs);

    if (swapped) {
        if (old_tex)
            unbind_tex_from_stages(p_ksg_dev, old_tex);
        if (comp_nrm) {
            if (old_tex)
                gfx_pbr_unregister_normal_map((void *)old_tex);
            gfx_pbr_register_normal_map((void *)new_tex, (void *)comp_nrm);
        }
        if (old_tex)
            IDirect3DTexture9_Release(old_tex);
        SM5_LOGD("hd_tex", "PROMOTED entry=%d[%u] slot=%p -> %ux%u mips=%u (%.2f MB)",
                 entry_id, tex_idx, (void *)p_slot, rw, rh, rmips, (double)rbytes / (1024.0 * 1024.0));
        return 1;
    }

    IDirect3DTexture9_Release(new_tex);
    return 0;
}

uint32_t hd_tex_run_hot_reload(void *p_ksg_dev)
{
    typedef struct {
        hd_tex_slot_t  *p_slot;
        uint32_t        gen;
        int             entry_id;
        uint64_t        sample_hash;
        uint16_t        tex_idx;
        hd_vfs_source_t cur_src;
    } active_snap_t;

    typedef struct {
        hd_tex_slot_t  *p_slot;
        uint32_t        gen;
        int             entry_id;
        uint16_t        tex_idx;
        hd_vfs_source_t new_src;
    } reload_cand_t;

    IDirect3DDevice9 *d3d = hd_ksg_get_d3d9(p_ksg_dev);
    LARGE_INTEGER t0, t1, freq;
    active_snap_t *snaps = NULL;
    reload_cand_t *cands = NULL;
    uint32_t snap_cnt = 0u, cand_cnt = 0u, reloaded = 0u, i;
    double ms;

    if (!d3d || InterlockedCompareExchange(&g_reg_cs_ready, 0, 0) == 0)
        return 0u;

    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    hd_vfs_rescan_overrides();

    EnterCriticalSection(&g_reg_cs);
    if (g_reg_active_count > 0u) {
        snaps = (active_snap_t *)malloc(g_reg_active_count * sizeof(active_snap_t));
        if (snaps) {
            for (i = 0u; i < HD_REG_CAP && snap_cnt < g_reg_active_count; i++) {
                hd_tex_record_t *r = &g_reg[i];
                if (r->used == 1u && r->p_slot && r->gpu_tex) {
                    snaps[snap_cnt].p_slot      = r->p_slot;
                    snaps[snap_cnt].gen         = r->gen;
                    snaps[snap_cnt].entry_id    = r->entry_id;
                    snaps[snap_cnt].sample_hash = r->sample_hash;
                    snaps[snap_cnt].tex_idx     = r->tex_idx;
                    snaps[snap_cnt].cur_src     = r->source;
                    snap_cnt++;
                }
            }
        }
    }
    LeaveCriticalSection(&g_reg_cs);

    if (snap_cnt > 0u && snaps) {
        cands = (reload_cand_t *)malloc(snap_cnt * sizeof(reload_cand_t));
        if (cands) {
            for (i = 0u; i < snap_cnt; i++) {
                hd_vfs_source_t latest;
                int changed = 0;
                if (!hd_vfs_resolve_latest(snaps[i].entry_id, snaps[i].sample_hash, snaps[i].tex_idx, &latest))
                    continue;
                if (latest.kind != snaps[i].cur_src.kind)
                    changed = 1;
                else if (latest.kind == HD_SRC_DDS_FILE) {
                    if (latest.mtime != snaps[i].cur_src.mtime ||
                        _stricmp(latest.dds_path, snaps[i].cur_src.dds_path) != 0)
                        changed = 1;
                } else if (latest.kind == HD_SRC_PAK_ENTRY) {
                    if (latest.pak_idx != snaps[i].cur_src.pak_idx ||
                        latest.pak_ent_idx != snaps[i].cur_src.pak_ent_idx)
                        changed = 1;
                }
                if (changed && latest.info_valid) {
                    cands[cand_cnt].p_slot   = snaps[i].p_slot;
                    cands[cand_cnt].gen      = snaps[i].gen;
                    cands[cand_cnt].entry_id = snaps[i].entry_id;
                    cands[cand_cnt].tex_idx  = snaps[i].tex_idx;
                    cands[cand_cnt].new_src  = latest;
                    cand_cnt++;
                }
            }
        }
    }
    free(snaps);

    for (i = 0u; i < cand_cnt; i++) {
        reload_cand_t *c = &cands[i];
        uint32_t use_skip = hd_dds_choose_mip_skip(&c->new_src.info, hd_tex_get_vram_bytes());
        IDirect3DTexture9 *new_tex = NULL;
        IDirect3DTexture9 *old_tex = NULL;
        IDirect3DTexture9 *comp_nrm = NULL;
        uint32_t rw = 0u, rh = 0u, rmips = 0u;
        uint64_t rbytes = 0u;
        int swapped = 0;
        hd_tex_record_t *rec;

        if (!hd_dds_create_default_tex(d3d, &c->new_src.info, use_skip, &new_tex, &rw, &rh, &rmips, &rbytes))
            continue;
        if (!upload_source_sync(d3d, &c->new_src, use_skip, new_tex)) {
            IDirect3DTexture9_Release(new_tex);
            continue;
        }

        EnterCriticalSection(&g_reg_cs);
        rec = reg_find_locked(c->p_slot);
        if (rec && rec->gen == c->gen && rec->p_slot == c->p_slot) {
            old_tex = rec->gpu_tex;
            if (!rec->showing_stock) {
                c->p_slot->p_texture = new_tex;
                update_slot_dims(c->p_slot, rw, rh, rmips, c->new_src.info.ksg_fmt_idx);
                if (rec->nrm_tex && rec->nrm_uploaded)
                    comp_nrm = rec->nrm_tex;
            }
            if (g_reg_vram_bytes >= rec->vram_bytes)
                g_reg_vram_bytes -= rec->vram_bytes;
            if (g_reg_target_vram_bytes >= rec->target_vram_bytes)
                g_reg_target_vram_bytes -= rec->target_vram_bytes;
            rec->gpu_tex           = new_tex;
            rec->source            = c->new_src;
            rec->mip_skip          = use_skip;
            rec->target_mip_skip   = use_skip;
            rec->cur_w             = rw;
            rec->cur_h             = rh;
            rec->cur_mips          = rmips;
            rec->vram_bytes        = rbytes;
            rec->target_vram_bytes = rbytes;
            rec->uploaded          = 1u;
            g_reg_vram_bytes        += rbytes;
            g_reg_target_vram_bytes += rbytes;
            sync_stats_locked();
            swapped = 1;
        }
        LeaveCriticalSection(&g_reg_cs);

        if (swapped) {
            if (old_tex)
                unbind_tex_from_stages(p_ksg_dev, old_tex);
            if (comp_nrm) {
                if (old_tex)
                    gfx_pbr_unregister_normal_map((void *)old_tex);
                gfx_pbr_register_normal_map((void *)new_tex, (void *)comp_nrm);
            }
            if (old_tex)
                IDirect3DTexture9_Release(old_tex);
            reloaded++;
            InterlockedIncrement(&g_hd_stats.hot_reloads_ok);
            SM5_LOGI("hd_tex", "Hot-reloaded entry=%d[%u] -> %ux%u mips=%u (%.2f MB) [%s]",
                     c->entry_id, c->tex_idx, rw, rh, rmips, (double)rbytes / (1024.0 * 1024.0),
                     (c->new_src.kind == HD_SRC_PAK_ENTRY) ? hd_sm5pak_get_name(c->new_src.pak_idx) : c->new_src.dds_path);
        } else {
            IDirect3DTexture9_Release(new_tex);
        }
    }

    free(cands);
    QueryPerformanceCounter(&t1);
    ms = freq.QuadPart ? (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart : 0.0;
    SM5_LOGI("hd_tex", "Hot-reload scan done: checked=%u changed=%u reloaded=%u in %.1f ms",
             snap_cnt, cand_cnt, reloaded, ms);
    return reloaded;
}

uint32_t hd_tex_run_toggle_hd(void *p_ksg_dev)
{
    typedef struct { void *alb; void *nrm; } tog_notify_t;
    LONG new_bypass;
    tog_notify_t *tlist = NULL;
    uint32_t tcnt = 0u, swapped = 0u, skipped = 0u, i;

    if (InterlockedCompareExchange(&g_reg_cs_ready, 0, 0) == 0)
        return 0u;

    new_bypass = (InterlockedCompareExchange(&g_hd_bypass, 0, 0) == 0) ? 1 : 0;
    InterlockedExchange(&g_hd_bypass, new_bypass);
    g_hd_stats.hd_bypass_active = new_bypass;

    EnterCriticalSection(&g_reg_cs);
    if (g_reg_comp_active > 0u)
        tlist = (tog_notify_t *)malloc(g_reg_comp_active * sizeof(tog_notify_t));

    for (i = 0u; i < HD_REG_CAP; i++) {
        hd_tex_record_t *r = &g_reg[i];
        if (r->used != 1u || !r->p_slot)
            continue;

        if (!r->lod_bias_synced) {
            float cur_lod = r->p_slot->f_lod_bias;
            if (!r->showing_stock) {
                if (cur_lod != r->hd_lod_bias) {
                    r->stock_lod_bias = cur_lod;
                    if (cur_lod < r->hd_lod_bias)
                        r->hd_lod_bias = cur_lod;
                }
            } else {
                if (cur_lod != r->stock_lod_bias) {
                    r->stock_lod_bias = cur_lod;
                    if (cur_lod < r->hd_lod_bias)
                        r->hd_lod_bias = cur_lod;
                }
            }
            r->lod_bias_synced = 1u;
        }

        if (new_bypass) {
            if (!r->showing_stock && r->stock_tex) {
                r->p_slot->p_texture  = r->stock_tex;
                r->p_slot->f_lod_bias = r->stock_lod_bias;
                update_slot_dims(r->p_slot, r->stock_w, r->stock_h, r->stock_mips, r->stock_fmt_idx);
                r->showing_stock = 1u;
                if (tlist && tcnt < g_reg_comp_active && r->gpu_tex && r->nrm_tex && r->nrm_uploaded) {
                    tlist[tcnt].alb = (void *)r->gpu_tex;
                    tlist[tcnt].nrm = NULL;
                    tcnt++;
                }
                swapped++;
            } else if (!r->stock_tex) {
                skipped++;
            }
        } else {
            if (r->showing_stock && r->gpu_tex) {
                r->p_slot->p_texture  = r->gpu_tex;
                r->p_slot->f_lod_bias = r->hd_lod_bias;
                update_slot_dims(r->p_slot, r->cur_w, r->cur_h, r->cur_mips, r->source.info.ksg_fmt_idx);
                r->showing_stock = 0u;
                if (tlist && tcnt < g_reg_comp_active && r->nrm_tex && r->nrm_uploaded) {
                    tlist[tcnt].alb = (void *)r->gpu_tex;
                    tlist[tcnt].nrm = (void *)r->nrm_tex;
                    tcnt++;
                }
                swapped++;
            }
        }
    }
    LeaveCriticalSection(&g_reg_cs);

    if (swapped > 0u) {
        IDirect3DDevice9 *d3d = hd_ksg_get_d3d9(p_ksg_dev);
        hd_stage_cache_row_t *stages = hd_ksg_get_stage_cache(p_ksg_dev);
        if (d3d && stages) {
            uint32_t s;
            for (s = 0u; s < 8u; s++) {
                if (stages[s].p_texture) {
                    IDirect3DDevice9_SetTexture(d3d, s, NULL);
                    stages[s].p_texture       = NULL;
                    stages[s].p_sampler_state = NULL;
                }
            }
        }
    }

    for (i = 0u; i < tcnt; i++) {
        if (tlist[i].nrm)
            gfx_pbr_register_normal_map(tlist[i].alb, tlist[i].nrm);
        else
            gfx_pbr_unregister_normal_map(tlist[i].alb);
    }
    free(tlist);

    SM5_LOGI("hd_tex", "Toggle HD -> %s | swapped=%u skipped_no_stock=%u",
             new_bypass ? "OFF (Stock Original)" : "ON (Full HD)", swapped, skipped);
    return swapped;
}

/* ---- Context List Release Hook ---- */

void __attribute__((used, cdecl, force_align_arg_pointer)) hd_on_ctx_list_release_c(hd_tex_ctx_list_t *p_list, void *p_ksg_dev)
{
    typedef struct { void *alb; IDirect3DTexture9 *nrm; } rel_comp_t;
    rel_comp_t comp_batch[64];
    IDirect3DTexture9 *tex_batch[64];
    uint32_t comp_cnt = 0u, tex_cnt = 0u, removed = 0u, i;
    int32_t s = 0, slot_count;
    (void)p_ksg_dev;

    if (!sm5_is_valid_ptr(p_list) || p_list->n_slot_count <= 0 || !sm5_is_valid_ptr(p_list->p_slots))
        return;

    slot_count = p_list->n_slot_count;
    while (s < slot_count) {
        comp_cnt = 0u;
        tex_cnt  = 0u;

        EnterCriticalSection(&g_reg_cs);
        if (g_reg_active_count == 0u) {
            LeaveCriticalSection(&g_reg_cs);
            break;
        }
        for (; s < slot_count; s++) {
            hd_tex_slot_t *slot  = &p_list->p_slots[s];
            hd_tex_record_t *rec = reg_find_locked(slot);
            if (!rec)
                continue;
            if (g_reg_vram_bytes >= rec->vram_bytes)
                g_reg_vram_bytes -= rec->vram_bytes;
            if (g_reg_target_vram_bytes >= rec->target_vram_bytes)
                g_reg_target_vram_bytes -= rec->target_vram_bytes;
            if (rec->prefetch_ticket) {
                hd_io_release_ticket(rec->prefetch_ticket);
                rec->prefetch_ticket = NULL;
            }
            if (rec->nrm_prefetch_ticket) {
                hd_io_release_ticket(rec->nrm_prefetch_ticket);
                rec->nrm_prefetch_ticket = NULL;
            }
            if (rec->nrm_tex) {
                if (g_reg_comp_vram_bytes >= rec->nrm_vram_bytes)
                    g_reg_comp_vram_bytes -= rec->nrm_vram_bytes;
                if (g_reg_comp_active > 0u)
                    g_reg_comp_active--;
                comp_batch[comp_cnt].alb = (void *)rec->gpu_tex;
                comp_batch[comp_cnt].nrm = rec->nrm_tex;
                comp_cnt++;
                rec->nrm_tex        = NULL;
                rec->has_nrm        = 0u;
                rec->nrm_uploaded   = 0u;
                rec->nrm_vram_bytes = 0u;
            }
            if (rec->gpu_tex && rec->gpu_tex != slot->p_texture)
                tex_batch[tex_cnt++] = rec->gpu_tex;
            if (rec->stock_tex && rec->stock_tex != slot->p_texture)
                tex_batch[tex_cnt++] = rec->stock_tex;
            rec->used          = 2u; /* tombstone */
            rec->gen           = ++g_reg_next_gen;
            rec->p_slot        = NULL;
            rec->gpu_tex       = NULL;
            rec->stock_tex     = NULL;
            rec->showing_stock = 0u;
            if (g_reg_active_count > 0u)
                g_reg_active_count--;
            removed++;
            if (comp_cnt >= 64u || tex_cnt >= 62u) {
                s++;
                break;
            }
        }
        sync_stats_locked();
        LeaveCriticalSection(&g_reg_cs);

        for (i = 0u; i < comp_cnt; i++) {
            if (comp_batch[i].alb)
                gfx_pbr_unregister_normal_map(comp_batch[i].alb);
            if (comp_batch[i].nrm)
                IDirect3DTexture9_Release(comp_batch[i].nrm);
        }
        for (i = 0u; i < tex_cnt; i++)
            IDirect3DTexture9_Release(tex_batch[i]);
    }

    if (removed > 0u) {
        SM5_LOGD("hd_tex", "UNREG ctx_list=%p removed=%u (active=%u vram=%.2fMB comp=%u/%.2fMB)",
                 (void *)p_list, removed, g_reg_active_count,
                 (double)g_reg_vram_bytes / (1024.0 * 1024.0),
                 g_reg_comp_active, (double)g_reg_comp_vram_bytes / (1024.0 * 1024.0));
    }
}

/* ---- D3D Hub Lifecycle Callbacks (Pre-Reset, Post-Reset, Device Shutdown) ---- */

static int is_d3d9ex_device(IDirect3DDevice9 *d3d)
{
    void *p_ex = NULL;
    HRESULT hr;
    int is_ex;

    if (!d3d)
        return 0;
    if (d3d == g_ex_probe_dev)
        return g_ex_probe_is_ex;
    hr    = IDirect3DDevice9_QueryInterface(d3d, &k_hd_iid_d3ddev9ex, &p_ex);
    is_ex = (SUCCEEDED(hr) && p_ex != NULL) ? 1 : 0;
    if (p_ex)
        ((IUnknown *)p_ex)->lpVtbl->Release((IUnknown *)p_ex);
    g_ex_probe_dev   = d3d;
    g_ex_probe_is_ex = is_ex;
    return is_ex;
}

static void release_all_gpu_textures(void *p_ksg_dev, int is_device_shutdown, int b_full)
{
    IDirect3DDevice9 *d3d = hd_ksg_get_d3d9(p_ksg_dev);
    hd_stage_cache_row_t *stages = hd_ksg_get_stage_cache(p_ksg_dev);
    uint32_t released = 0u, released_nrm = 0u, i;

    g_d3d9ex_preserved = NULL;

    hd_stream_cancel_all();
    gfx_pbr_clear_normal_maps();

    if (d3d && stages) {
        uint32_t s;
        for (s = 0u; s < 8u; s++) {
            if (stages[s].p_texture) {
                IDirect3DDevice9_SetTexture(d3d, s, NULL);
                stages[s].p_texture       = NULL;
                stages[s].p_sampler_state = NULL;
            }
        }
    }

    {
        IDirect3DTexture9 *rel_batch[64];
        uint32_t batch_cnt, k;
        int drop_managed = (is_device_shutdown || b_full) ? 1 : 0;

        i = 0u;
        while (i < HD_REG_CAP) {
            batch_cnt = 0u;
            EnterCriticalSection(&g_reg_cs);
            for (; i < HD_REG_CAP; i++) {
                hd_tex_record_t *r = &g_reg[i];
                if (r->used != 1u)
                    continue;
                if (r->prefetch_ticket) {
                    hd_io_release_ticket(r->prefetch_ticket);
                    r->prefetch_ticket = NULL;
                }
                if (r->nrm_prefetch_ticket) {
                    hd_io_release_ticket(r->nrm_prefetch_ticket);
                    r->nrm_prefetch_ticket = NULL;
                }
                if (!r->lod_bias_synced && r->p_slot) {
                    float cur_lod = r->p_slot->f_lod_bias;
                    if (!r->showing_stock && cur_lod != r->hd_lod_bias) {
                        r->stock_lod_bias = cur_lod;
                        if (cur_lod < r->hd_lod_bias)
                            r->hd_lod_bias = cur_lod;
                    }
                    r->lod_bias_synced = 1u;
                }
                if (r->gpu_tex) {
                    if (g_reg_vram_bytes >= r->vram_bytes)
                        g_reg_vram_bytes -= r->vram_bytes;
                    r->vram_bytes          = 0u;
                    rel_batch[batch_cnt++] = r->gpu_tex;
                    r->gpu_tex             = NULL;
                    released++;
                }
                if (r->nrm_tex) {
                    if (g_reg_comp_vram_bytes >= r->nrm_vram_bytes)
                        g_reg_comp_vram_bytes -= r->nrm_vram_bytes;
                    if (g_reg_comp_active > 0u)
                        g_reg_comp_active--;
                    r->nrm_vram_bytes      = 0u;
                    rel_batch[batch_cnt++] = r->nrm_tex;
                    r->nrm_tex             = NULL;
                    r->nrm_uploaded        = 0u;
                    released_nrm++;
                }
                if (drop_managed && r->stock_tex) {
                    rel_batch[batch_cnt++] = r->stock_tex;
                    r->stock_tex           = NULL;
                }
                if (r->p_slot)
                    r->p_slot->p_texture = NULL;
                if (drop_managed)
                    r->showing_stock = 0u;
                r->uploaded = 0u;
                if (is_device_shutdown) {
                    if (g_reg_target_vram_bytes >= r->target_vram_bytes)
                        g_reg_target_vram_bytes -= r->target_vram_bytes;
                    r->target_vram_bytes = 0u;
                    r->p_slot            = NULL;
                    r->used              = 0u;
                    if (g_reg_active_count > 0u)
                        g_reg_active_count--;
                }
                if (batch_cnt >= 61u) {
                    i++;
                    break;
                }
            }
            sync_stats_locked();
            LeaveCriticalSection(&g_reg_cs);

            for (k = 0u; k < batch_cnt; k++)
                IDirect3DTexture9_Release(rel_batch[k]);
        }
    }

    hd_dds_release_staging_cache();
    if (released > 0u || released_nrm > 0u || b_full || is_device_shutdown) {
        InterlockedIncrement(&g_hd_stats.resets_handled);
        SM5_LOGI("hd_tex", "%s released %u HD + %u companion normal textures",
                 is_device_shutdown ? "Device shutdown:" : "Pre-Reset:", released, released_nrm);
    }
}

static void hd_on_pre_reset(void *p_ksg_dev, int b_full)
{
    IDirect3DDevice9 *d3d;
    hd_stage_cache_row_t *stages;

    if (InterlockedCompareExchange(&g_reg_cs_ready, 0, 0) == 0)
        return;

    d3d    = hd_ksg_get_d3d9(p_ksg_dev);
    stages = hd_ksg_get_stage_cache(p_ksg_dev);

    /* Under Direct3D 9Ex, ResetEx() preserves non-RT/DS D3DPOOL_DEFAULT textures in VRAM.
     * Unbind stages 0..7 and keep HD + companion normals intact to eliminate 1.5-2.1s stall. */
    if (d3d && is_d3d9ex_device(d3d)) {
        uint32_t kept = 0u, kept_nrm = 0u, i;
        if (stages) {
            uint32_t s;
            for (s = 0u; s < 8u; s++) {
                if (stages[s].p_texture) {
                    IDirect3DDevice9_SetTexture(d3d, s, NULL);
                    stages[s].p_texture       = NULL;
                    stages[s].p_sampler_state = NULL;
                }
            }
        }
        EnterCriticalSection(&g_reg_cs);
        for (i = 0u; i < HD_REG_CAP; i++) {
            hd_tex_record_t *r = &g_reg[i];
            if (r->used == 1u) {
                if (r->gpu_tex) kept++;
                if (r->nrm_tex) kept_nrm++;
            }
        }
        LeaveCriticalSection(&g_reg_cs);

        g_d3d9ex_preserved = d3d;
        if (kept > 0u || kept_nrm > 0u || b_full) {
            InterlockedIncrement(&g_hd_stats.resets_handled);
            SM5_LOGI("hd_tex", "Pre-Reset D3D9Ex preserve (b_full=%d): kept %u HD + %u companion normals in VRAM",
                     b_full, kept, kept_nrm);
        }
        return;
    }

    release_all_gpu_textures(p_ksg_dev, 0, b_full);
}

static void hd_on_device_shutdown(void *p_ksg_dev)
{
    if (InterlockedCompareExchange(&g_reg_cs_ready, 0, 0) == 0)
        return;
    g_ex_probe_dev   = NULL;
    g_ex_probe_is_ex = 0;
    release_all_gpu_textures(p_ksg_dev, 1, 1);
}

static void hd_on_post_reset(void *p_ksg_dev)
{
    typedef struct {
        uint32_t        reg_idx;
        uint32_t        gen;
        uint32_t        rebuild_skip;
        uint32_t        target_skip;
        hd_vfs_source_t src;
        hd_io_ticket_t *ticket;
        uint8_t         has_nrm;
        uint32_t        nrm_skip;
        hd_vfs_source_t nrm_src;
        hd_io_ticket_t *nrm_ticket;
    } rebuild_job_t;

    IDirect3DDevice9 *d3d = hd_ksg_get_d3d9(p_ksg_dev);
    LARGE_INTEGER t0, t1, freq;
    rebuild_job_t *jobs = NULL;
    uint32_t job_cnt = 0u, rebuilt = 0u, rebuilt_nrm = 0u, failed = 0u, i, j;
    double ms;

    if (!d3d || InterlockedCompareExchange(&g_reg_cs_ready, 0, 0) == 0)
        return;

    if (g_d3d9ex_preserved != NULL && d3d == g_d3d9ex_preserved) {
        uint32_t kept = 0u, kept_nrm = 0u, missing = 0u;
        EnterCriticalSection(&g_reg_cs);
        for (i = 0u; i < HD_REG_CAP; i++) {
            hd_tex_record_t *r = &g_reg[i];
            if (r->used == 1u && r->p_slot) {
                if (r->gpu_tex) {
                    kept++;
                    if (r->nrm_tex)
                        kept_nrm++;
                } else {
                    missing++;
                }
            }
        }
        LeaveCriticalSection(&g_reg_cs);

        g_d3d9ex_preserved = NULL;
        if (missing == 0u) {
            g_hd_stats.hd_bypass_active = InterlockedCompareExchange(&g_hd_bypass, 0, 0);
            SM5_LOGI("hd_tex", "Post-Reset D3D9Ex preserved %u HD (+%u companion normals) in 0.0 ms",
                     kept, kept_nrm);
            return;
        }
    }
    g_d3d9ex_preserved = NULL;

    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    EnterCriticalSection(&g_reg_cs);
    if (g_reg_active_count > 0u) {
        jobs = (rebuild_job_t *)calloc(g_reg_active_count, sizeof(rebuild_job_t));
        if (jobs) {
            for (i = 0u; i < HD_REG_CAP && job_cnt < g_reg_active_count; i++) {
                hd_tex_record_t *r = &g_reg[i];
                if (r->used == 1u && r->p_slot && !r->gpu_tex) {
                    jobs[job_cnt].reg_idx      = i;
                    jobs[job_cnt].gen          = r->gen;
                    jobs[job_cnt].target_skip  = r->target_mip_skip;
                    jobs[job_cnt].rebuild_skip = compute_init_skip(&r->source, r->target_mip_skip);
                    jobs[job_cnt].src          = r->source;
                    if (r->has_nrm && r->nrm_source.info_valid) {
                        jobs[job_cnt].has_nrm  = 1u;
                        jobs[job_cnt].nrm_skip = r->nrm_mip_skip;
                        jobs[job_cnt].nrm_src  = r->nrm_source;
                    }
                    job_cnt++;
                }
            }
        }
    }
    LeaveCriticalSection(&g_reg_cs);

    for (j = 0u; j < job_cnt; j++) {
        jobs[j].ticket = hd_io_submit_prefetch(&jobs[j].src, jobs[j].rebuild_skip);
        if (jobs[j].has_nrm)
            jobs[j].nrm_ticket = hd_io_submit_prefetch(&jobs[j].nrm_src, jobs[j].nrm_skip);
    }

    for (j = 0u; j < job_cnt; j++) {
        rebuild_job_t *jb = &jobs[j];
        IDirect3DTexture9 *new_tex = NULL;
        IDirect3DTexture9 *new_nrm = NULL;
        uint32_t rw = 0u, rh = 0u, rmips = 0u;
        uint64_t rbytes = 0u, nbytes_vram = 0u;
        int ok = 0, nrm_ok = 0;
        hd_tex_slot_t *promote_slot = NULL;
        int promote_eid = -1;
        uint16_t promote_idx = 0u;
        void *notify_alb = NULL, *notify_nrm = NULL;
        hd_tex_record_t *r;

        if (hd_dds_create_default_tex(d3d, &jb->src.info, jb->rebuild_skip, &new_tex, &rw, &rh, &rmips, &rbytes)) {
            if (jb->ticket) {
                uint8_t *buf = NULL;
                uint32_t bytes = 0u;
                if (hd_io_take_prefetch(jb->ticket, &buf, &bytes)) {
                    ok = hd_dds_upload_mem(d3d, buf, bytes, &jb->src.info, jb->rebuild_skip, new_tex);
                    hd_io_free_buf(buf, bytes);
                }
            }
            if (!ok)
                ok = upload_source_sync(d3d, &jb->src, jb->rebuild_skip, new_tex);
        }
        if (jb->ticket) {
            hd_io_release_ticket(jb->ticket);
            jb->ticket = NULL;
        }

        if (ok && jb->has_nrm) {
            if (hd_dds_create_default_tex(d3d, &jb->nrm_src.info, jb->nrm_skip, &new_nrm,
                                          NULL, NULL, NULL, &nbytes_vram)) {
                if (jb->nrm_ticket) {
                    uint8_t *nbuf = NULL;
                    uint32_t nbytes = 0u;
                    if (hd_io_take_prefetch(jb->nrm_ticket, &nbuf, &nbytes)) {
                        nrm_ok = hd_dds_upload_mem(d3d, nbuf, nbytes, &jb->nrm_src.info, jb->nrm_skip, new_nrm);
                        hd_io_free_buf(nbuf, nbytes);
                    }
                }
                if (!nrm_ok)
                    nrm_ok = upload_source_sync(d3d, &jb->nrm_src, jb->nrm_skip, new_nrm);
                if (!nrm_ok) {
                    IDirect3DTexture9_Release(new_nrm);
                    new_nrm = NULL;
                }
            }
        }
        if (jb->nrm_ticket) {
            hd_io_release_ticket(jb->nrm_ticket);
            jb->nrm_ticket = NULL;
        }

        EnterCriticalSection(&g_reg_cs);
        r = &g_reg[jb->reg_idx];
        if (r->used == 1u && r->gen == jb->gen && r->p_slot) {
            if (ok && new_tex) {
                LONG cur_bypass = InterlockedCompareExchange(&g_hd_bypass, 0, 0);
                if (g_reg_vram_bytes >= r->vram_bytes)
                    g_reg_vram_bytes -= r->vram_bytes;
                r->gpu_tex = new_tex;
                if (cur_bypass && r->stock_tex) {
                    r->p_slot->p_texture  = r->stock_tex;
                    r->p_slot->f_lod_bias = r->stock_lod_bias;
                    update_slot_dims(r->p_slot, r->stock_w, r->stock_h, r->stock_mips, r->stock_fmt_idx);
                    r->showing_stock = 1u;
                } else {
                    r->p_slot->p_texture  = new_tex;
                    r->p_slot->f_lod_bias = r->hd_lod_bias;
                    update_slot_dims(r->p_slot, rw, rh, rmips, jb->src.info.ksg_fmt_idx);
                    r->showing_stock = 0u;
                }
                if (nrm_ok && new_nrm) {
                    r->nrm_tex        = new_nrm;
                    r->nrm_uploaded   = 1u;
                    r->nrm_vram_bytes = nbytes_vram;
                    g_reg_comp_active++;
                    g_reg_comp_vram_bytes += nbytes_vram;
                    new_nrm           = NULL;
                    rebuilt_nrm++;
                    if (!r->showing_stock) {
                        notify_alb = (void *)r->gpu_tex;
                        notify_nrm = (void *)r->nrm_tex;
                    }
                }
                r->mip_skip   = jb->rebuild_skip;
                r->cur_w      = rw;
                r->cur_h      = rh;
                r->cur_mips   = rmips;
                r->vram_bytes = rbytes;
                r->uploaded   = 1u;
                g_reg_vram_bytes += rbytes;
                sync_stats_locked();
                new_tex = NULL;
                rebuilt++;
                InterlockedIncrement(&g_hd_stats.rebuilds_ok);

                if (jb->target_skip < jb->rebuild_skip) {
                    promote_slot = r->p_slot;
                    promote_eid  = r->entry_id;
                    promote_idx  = r->tex_idx;
                }
            } else {
                r->p_slot->p_texture = (r->stock_tex) ? r->stock_tex : NULL;
                failed++;
            }
        }
        LeaveCriticalSection(&g_reg_cs);

        if (notify_alb && notify_nrm)
            gfx_pbr_register_normal_map(notify_alb, notify_nrm);
        if (new_tex)
            IDirect3DTexture9_Release(new_tex);
        if (new_nrm)
            IDirect3DTexture9_Release(new_nrm);
        if (promote_slot)
            hd_stream_enqueue_promote(promote_slot, jb->gen, &jb->src, jb->target_skip, promote_eid, promote_idx);
    }

    free(jobs);
    g_hd_stats.hd_bypass_active = InterlockedCompareExchange(&g_hd_bypass, 0, 0);

    QueryPerformanceCounter(&t1);
    ms = freq.QuadPart ? (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart : 0.0;
    SM5_LOGI("hd_tex", "Post-Reset rebuilt=%u (+%u companion normals) failed=%u in %.1f ms",
             rebuilt, rebuilt_nrm, failed, ms);
}

/* ---- Inline Intel-Syntax x86 Stubs (all 7 sites preserve XMM0..XMM7) ---- */
__asm__(
".text\n"

/* Helper: call original CreateTextureFromPackedDesc_R191 (__userpurge eax=mip_lim, ecx=p_slot, ret 16) */
".globl _hd_call_orig_create_tex2d\n"
"_hd_call_orig_create_tex2d:\n"
"    push dword ptr [esp+24]\n"
"    push dword ptr [esp+24]\n"
"    push dword ptr [esp+24]\n"
"    push dword ptr [esp+24]\n"
"    mov  ecx, dword ptr [esp+24]\n"
"    mov  eax, dword ptr [esp+20]\n"
"    call dword ptr [_g_hd_orig_create_tex2d]\n"
"    movzx eax, al\n"
"    ret\n"

/* Helper: call original UploadTexture2D_R194 (__userpurge eax=p_fmt_bits, [esp+4]=p_stream, [esp+8]=p_slot, ret 8) */
".globl _hd_call_orig_upload_tex2d\n"
"_hd_call_orig_upload_tex2d:\n"
"    push dword ptr [esp+12]\n"
"    push dword ptr [esp+12]\n"
"    mov  eax, dword ptr [esp+12]\n"
"    call dword ptr [_g_hd_orig_upload_tex2d]\n"
"    movzx eax, al\n"
"    ret\n"

/* Helper: __thiscall p_stream->vftable[2](p_stream, bytes) */
".globl _hd_stream_skip_thiscall\n"
"_hd_stream_skip_thiscall:\n"
"    mov  ecx, dword ptr [esp+4]\n"
"    mov  eax, dword ptr [esp+8]\n"
"    mov  edx, dword ptr [ecx]\n"
"    push eax\n"
"    call dword ptr [edx+8]\n"
"    ret\n"

/* 1) fn_load_ui_tex_pack (TW: 0x573C90, __cdecl(int ui_entry_id), ret) */
".globl _hd_detour_load_ui_pack\n"
"_hd_detour_load_ui_pack:\n"
"    mov  eax, dword ptr [esp+4]\n"
SM5_ASM_SAVE_XMM
"    push eax\n"
"    call _hd_on_ui_pack_enter_c\n"
"    add  esp, 4\n"
SM5_ASM_RESTORE_XMM
"    push dword ptr [esp+4]\n"
"    call dword ptr [_g_hd_tramp_load_ui_pack]\n"
"    add  esp, 4\n"
"    push eax\n"
SM5_ASM_SAVE_XMM
"    call _hd_on_ui_pack_leave_c\n"
SM5_ASM_RESTORE_XMM
"    pop  eax\n"
"    ret\n"

/* 2) fn_create_upload_gt1g (TW: 0x6270E0, __usercall eax=p_stream, [esp+4]=p_dev, [esp+8]=mip_skip, ret 8) */
".globl _hd_detour_create_up_g1t\n"
"_hd_detour_create_up_g1t:\n"
"    push eax\n"
SM5_ASM_SAVE_XMM
"    push 3\n"
"    push eax\n"
"    call _hd_on_gt1g_enter_c\n"
"    add  esp, 8\n"
SM5_ASM_RESTORE_XMM
"    pop  eax\n"
"    push dword ptr [esp+8]\n"
"    push dword ptr [esp+8]\n"
"    call dword ptr [_g_hd_tramp_create_up_g1t]\n"
"    push eax\n"
SM5_ASM_SAVE_XMM
"    call _hd_on_gt1g_leave_c\n"
SM5_ASM_RESTORE_XMM
"    pop  eax\n"
"    ret  8\n"

/* 3) fn_create_gt1g_surf (TW: 0x627170, __stdcall(p_dev, pp_ctx, p_stream, mip_skip), ret 16) */
".globl _hd_detour_create_g1t\n"
"_hd_detour_create_g1t:\n"
"    mov  eax, dword ptr [esp+12]\n"
SM5_ASM_SAVE_XMM
"    push 1\n"
"    push eax\n"
"    call _hd_on_gt1g_enter_c\n"
"    add  esp, 8\n"
SM5_ASM_RESTORE_XMM
"    push dword ptr [esp+16]\n"
"    push dword ptr [esp+16]\n"
"    push dword ptr [esp+16]\n"
"    push dword ptr [esp+16]\n"
"    call dword ptr [_g_hd_tramp_create_g1t]\n"
"    push eax\n"
SM5_ASM_SAVE_XMM
"    call _hd_on_gt1g_leave_c\n"
SM5_ASM_RESTORE_XMM
"    pop  eax\n"
"    ret  16\n"

/* 4) fn_upload_gt1g_surf (TW: 0x627260, __usercall eax=p_stream, [esp+4]=p_dev, [esp+8]=p_ctx, ret 8) */
".globl _hd_detour_upload_g1t\n"
"_hd_detour_upload_g1t:\n"
"    push eax\n"
SM5_ASM_SAVE_XMM
"    push 2\n"
"    push eax\n"
"    call _hd_on_gt1g_enter_c\n"
"    add  esp, 8\n"
SM5_ASM_RESTORE_XMM
"    pop  eax\n"
"    push dword ptr [esp+8]\n"
"    push dword ptr [esp+8]\n"
"    call dword ptr [_g_hd_tramp_upload_g1t]\n"
"    push eax\n"
SM5_ASM_SAVE_XMM
"    call _hd_on_gt1g_leave_c\n"
SM5_ASM_RESTORE_XMM
"    pop  eax\n"
"    ret  8\n"

/* 5) va_call_create_tex2d (TW: 0x6274EA -> 0x62A160, eax=mip_lim, ecx=p_slot, ebx=tex_idx, ret 16) */
".globl _hd_call_create_tex2d_stub\n"
"_hd_call_create_tex2d_stub:\n"
SM5_ASM_SAVE_XMM
"    push eax\n"
"    push dword ptr [esp+0x94]\n"
"    push dword ptr [esp+0x94]\n"
"    push dword ptr [esp+0x94]\n"
"    push ebx\n"
"    push ecx\n"
"    push dword ptr [esp+0x9C]\n"
"    call _hd_create_tex2d_c\n"
"    add  esp, 28\n"
SM5_ASM_RESTORE_XMM
"    ret  16\n"

/* 6) va_call_upload_tex2d (TW: 0x627504 -> 0x62A2C0, eax=p_fmt_bits, [esp+4]=p_stream, [esp+8]=p_slot, ret 8) */
".globl _hd_call_upload_tex2d_stub\n"
"_hd_call_upload_tex2d_stub:\n"
SM5_ASM_SAVE_XMM
"    push dword ptr [esp+0x88]\n"
"    push dword ptr [esp+0x88]\n"
"    push eax\n"
"    call _hd_upload_tex2d_c\n"
"    add  esp, 12\n"
SM5_ASM_RESTORE_XMM
"    ret  8\n"

/* 7) fn_tex_ctx_list_release (TW: 0x6276B0, __usercall esi=p_list, [esp+4]=p_dev) */
".globl _hd_detour_ctx_release\n"
"_hd_detour_ctx_release:\n"
"    pushfd\n"
"    pushad\n"
"    mov  eax, dword ptr [esp+40]\n"
SM5_ASM_SAVE_XMM
"    push eax\n"
"    push esi\n"
"    call _hd_on_ctx_list_release_c\n"
"    add  esp, 8\n"
SM5_ASM_RESTORE_XMM
"    popad\n"
"    popfd\n"
"    jmp  dword ptr [_g_hd_tramp_ctx_release]\n"
);

/* ---- Install, Shutdown & Telemetry ---- */

int hd_tex_va_ready(void)
{
    return (g_va.hd.fn_load_ui_tex_pack     && g_va.hd.fn_create_upload_gt1g   &&
            g_va.hd.fn_create_gt1g_surf     && g_va.hd.fn_upload_gt1g_surf     &&
            g_va.hd.va_call_create_tex2d    && g_va.hd.fn_create_tex2d         &&
            g_va.hd.va_call_upload_tex2d    && g_va.hd.fn_upload_tex2d         &&
            g_va.hd.fn_tex_ctx_list_release && g_va.hd.dat_stream_vftable      &&
            g_va.hd.dat_tex_ctx_list_vft    && g_va.hd.dat_fmt_bpp_lut         &&
            g_va.d3d.dat_dx9dev_ptr) ? 1 : 0;
}

int hd_tex_install(void)
{
    int cs_created_here = 0;
    int tls_created_here = 0;

    if (g_hd_tex_active)
        return 1;
    if (!g_hd_cfg.enable)
        return 0;

    if (!hd_tex_va_ready()) {
        SM5_LOGW("hd_tex", "Incomplete VA profile for hd_tex -> 0 hooks installed");
        return 0;
    }

    /* Atomic pre-check of all 7 sites before writing a single byte */
    if (!sm5_hook_verify_masked(g_va.hd.fn_load_ui_tex_pack,     k_exp_load_ui_pack, k_msk_load_ui_pack, 6u) ||
        !sm5_hook_verify_masked(g_va.hd.fn_create_upload_gt1g,   k_exp_create_up,    NULL, 8u) ||
        !sm5_hook_verify_masked(g_va.hd.fn_create_gt1g_surf,     k_exp_create_g1t,   NULL, 8u) ||
        !sm5_hook_verify_masked(g_va.hd.fn_upload_gt1g_surf,     k_exp_upload_g1t,   NULL, 8u) ||
        !sm5_hook_verify_rel32_target(g_va.hd.va_call_create_tex2d, 0xE8u, g_va.hd.fn_create_tex2d) ||
        !sm5_hook_verify_rel32_target(g_va.hd.va_call_upload_tex2d, 0xE8u, g_va.hd.fn_upload_tex2d) ||
        !sm5_hook_verify_masked(g_va.hd.fn_tex_ctx_list_release, k_exp_ctx_release,  NULL, 6u)) {
        SM5_LOGE("hd_tex", "Pre-check failed -> 0 HD texture hooks installed");
        return 0;
    }

    if (InterlockedCompareExchange(&g_reg_cs_ready, 0, 0) == 0) {
        InitializeCriticalSection(&g_reg_cs);
        InterlockedExchange(&g_reg_cs_ready, 1);
        cs_created_here = 1;
    }

    memset(g_reg, 0, sizeof(g_reg));
    g_reg_active_count      = 0u;
    g_reg_vram_bytes        = 0u;
    g_reg_target_vram_bytes = 0u;
    g_reg_comp_active       = 0u;
    g_reg_comp_vram_bytes   = 0u;
    g_reg_next_gen          = 1u;
    g_ex_probe_dev          = NULL;
    g_ex_probe_is_ex        = 0;
    g_d3d9ex_preserved      = NULL;

    if (g_tls_idx == TLS_OUT_OF_INDEXES) {
        g_tls_idx = TlsAlloc();
        if (g_tls_idx == TLS_OUT_OF_INDEXES) {
            SM5_LOGE("hd_tex", "TlsAlloc failed");
            if (cs_created_here) {
                InterlockedExchange(&g_reg_cs_ready, 0);
                DeleteCriticalSection(&g_reg_cs);
            }
            return 0;
        }
        tls_created_here = 1;
    }

    g_hd_orig_create_tex2d = g_va.hd.fn_create_tex2d;
    g_hd_orig_upload_tex2d = g_va.hd.fn_upload_tex2d;

    if (!sm5_hook_install_detour(g_va.hd.fn_load_ui_tex_pack,
                                 k_exp_load_ui_pack, k_msk_load_ui_pack, 6u,
                                 (void *)hd_detour_load_ui_pack,
                                 &g_hd_tramp_load_ui_pack, "hd_tex.load_ui_pack") ||
        !sm5_hook_install_detour(g_va.hd.fn_create_upload_gt1g,
                                 k_exp_create_up, NULL, 8u,
                                 (void *)hd_detour_create_up_g1t,
                                 &g_hd_tramp_create_up_g1t, "hd_tex.create_upload_g1t") ||
        !sm5_hook_install_detour(g_va.hd.fn_create_gt1g_surf,
                                 k_exp_create_g1t, NULL, 8u,
                                 (void *)hd_detour_create_g1t,
                                 &g_hd_tramp_create_g1t, "hd_tex.create_g1t") ||
        !sm5_hook_install_detour(g_va.hd.fn_upload_gt1g_surf,
                                 k_exp_upload_g1t, NULL, 8u,
                                 (void *)hd_detour_upload_g1t,
                                 &g_hd_tramp_upload_g1t, "hd_tex.upload_g1t") ||
        !sm5_hook_patch_rel_call(g_va.hd.va_call_create_tex2d,
                                 (void *)hd_call_create_tex2d_stub,
                                 g_va.hd.fn_create_tex2d,
                                 &g_hd_orig_create_tex2d, "hd_tex.create_tex2d") ||
        !sm5_hook_patch_rel_call(g_va.hd.va_call_upload_tex2d,
                                 (void *)hd_call_upload_tex2d_stub,
                                 g_va.hd.fn_upload_tex2d,
                                 &g_hd_orig_upload_tex2d, "hd_tex.upload_tex2d") ||
        !sm5_hook_install_detour(g_va.hd.fn_tex_ctx_list_release,
                                 k_exp_ctx_release, NULL, 6u,
                                 (void *)hd_detour_ctx_release,
                                 &g_hd_tramp_ctx_release, "hd_tex.ctx_release")) {
        SM5_LOGE("hd_tex", "One or more HD texture hooks failed to install");
        if (tls_created_here && g_tls_idx != TLS_OUT_OF_INDEXES) {
            TlsFree(g_tls_idx);
            g_tls_idx = TLS_OUT_OF_INDEXES;
        }
        if (cs_created_here) {
            InterlockedExchange(&g_reg_cs_ready, 0);
            DeleteCriticalSection(&g_reg_cs);
        }
        return 0;
    }

    if (!g_lc_registered) {
        d3d_hub_lifecycle_t lc;
        memset(&lc, 0, sizeof(lc));
        lc.name               = "hd_tex";
        lc.on_pre_reset       = hd_on_pre_reset;
        lc.on_post_reset      = hd_on_post_reset;
        lc.on_device_shutdown = hd_on_device_shutdown;
        if (d3d_hub_reg_lifecycle(&lc))
            g_lc_registered = 1;
        else
            SM5_LOGW("hd_tex", "Failed to register lifecycle callbacks with d3d_hub");
    }

    if (!vfs_dispatch_add_post_load(hd_vfs_record_block))
        SM5_LOGW("hd_tex", "Failed to register hd_vfs_record_block with vfs_dispatch");

    g_hd_tex_active = 1;
    SM5_LOGI("hd_tex", "ACTIVE (7 pure G1T/UI hooks + d3d_hub lifecycle + vfs_dispatch observer + native PBR normal maps)");
    return 1;
}

void hd_tex_log_stats(void)
{
    SM5_LOGI("hd_tex",
             "stats: containers=%ld ov_ok=%ld ov_fail=%ld active=%u vram=%.2fMB aniso_up=%ld resets=%ld rebuilds=%ld",
             (long)g_hd_stats.containers_seen, (long)g_hd_stats.overrides_ok,
             (long)g_hd_stats.overrides_fail, g_hd_stats.active_count,
             (double)g_hd_stats.vram_bytes / (1024.0 * 1024.0),
             (long)g_hd_stats.aniso_upgraded, (long)g_hd_stats.resets_handled,
             (long)g_hd_stats.rebuilds_ok);
    SM5_LOGI("hd_tex",
             "stats2: packs=%u(%u ents) pak_hits=%ld dds_hits=%ld prefetch_hits=%ld io_jobs=%ld io_read=%.1fMB io_dec=%.1fMB stream=%ld/%ld hot_reloads=%ld",
             g_hd_stats.packs_mounted, g_hd_stats.pak_entries,
             (long)g_hd_stats.pak_hits, (long)g_hd_stats.dds_hits,
             (long)g_hd_stats.io_prefetch_hits, (long)g_hd_stats.io_jobs_done,
             (double)g_hd_stats.io_bytes_read / (1024.0 * 1024.0),
             (double)g_hd_stats.io_bytes_decoded / (1024.0 * 1024.0),
             (long)g_hd_stats.stream_promoted, (long)g_hd_stats.stream_queued,
             (long)g_hd_stats.hot_reloads_ok);
    SM5_LOGI("hd_tex",
             "stats3: companion_nrm active=%u vram=%.2fMB ok=%ld fail=%ld",
             g_hd_stats.companion_active,
             (double)g_hd_stats.companion_vram_bytes / (1024.0 * 1024.0),
             (long)g_hd_stats.companion_ok, (long)g_hd_stats.companion_fail);
}

void hd_tex_shutdown(int proc_term)
{
    if (!g_hd_tex_active)
        return;

    hd_tex_log_stats();

    if (proc_term) {
        /* DLL_PROCESS_DETACH: skip COM Release, CS teardown, TlsFree, and heap writes. */
        g_hd_tex_active = 0;
        return;
    }

    vfs_dispatch_remove_post_load(hd_vfs_record_block);
    gfx_pbr_clear_normal_maps();

    if (InterlockedCompareExchange(&g_reg_cs_ready, 0, 0) != 0) {
        IDirect3DTexture9 *rel_batch[64];
        uint32_t i = 0u, batch_cnt, k;

        while (i < HD_REG_CAP) {
            batch_cnt = 0u;
            EnterCriticalSection(&g_reg_cs);
            for (; i < HD_REG_CAP; i++) {
                hd_tex_record_t *r = &g_reg[i];
                if (r->used != 1u)
                    continue;
                if (r->prefetch_ticket) {
                    hd_io_release_ticket(r->prefetch_ticket);
                    r->prefetch_ticket = NULL;
                }
                if (r->nrm_prefetch_ticket) {
                    hd_io_release_ticket(r->nrm_prefetch_ticket);
                    r->nrm_prefetch_ticket = NULL;
                }
                if (r->nrm_tex) {
                    rel_batch[batch_cnt++] = r->nrm_tex;
                    r->nrm_tex             = NULL;
                }
                if (r->gpu_tex && (!r->p_slot || r->gpu_tex != r->p_slot->p_texture)) {
                    rel_batch[batch_cnt++] = r->gpu_tex;
                    r->gpu_tex             = NULL;
                }
                if (r->stock_tex && (!r->p_slot || r->stock_tex != r->p_slot->p_texture)) {
                    rel_batch[batch_cnt++] = r->stock_tex;
                    r->stock_tex           = NULL;
                }
                r->used = 0u;
                if (batch_cnt >= 61u) {
                    i++;
                    break;
                }
            }
            if (i >= HD_REG_CAP) {
                g_reg_active_count      = 0u;
                g_reg_vram_bytes        = 0u;
                g_reg_target_vram_bytes = 0u;
                g_reg_comp_active       = 0u;
                g_reg_comp_vram_bytes   = 0u;
                sync_stats_locked();
            }
            LeaveCriticalSection(&g_reg_cs);

            for (k = 0u; k < batch_cnt; k++)
                IDirect3DTexture9_Release(rel_batch[k]);
        }

        InterlockedExchange(&g_reg_cs_ready, 0);
        DeleteCriticalSection(&g_reg_cs);
    }

    if (g_tls_idx != TLS_OUT_OF_INDEXES) {
        TlsFree(g_tls_idx);
        g_tls_idx = TLS_OUT_OF_INDEXES;
    }

    g_hd_tex_active = 0;
}

int hd_tex_is_active(void)
{
    return g_hd_tex_active;
}
