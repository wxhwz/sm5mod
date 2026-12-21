/* ============================================================================
 * ui_game_gfx_lock.c - Lock Vanilla In-Game Graphics & Texture Filter Options
 *
 * Why vanilla fails on modern GPUs:
 *   RG_App_DetectGpuTier_S266() only recognizes legacy 2007-2008 GPUs; modern
 *   cards fall into tier >= 2, where even the "High" preset forces LOD=Med,
 *   Texture=Low, Dynamic Shadows=OFF, and Bloom=OFF. Additionally, enabling
 *   vanilla AA (TableSet[56]=0) forces Bloom OFF (TableSet[64]=1) and attempts
 *   4x backbuffer MSAA in fullscreen, conflicting with _sm5mod MSAA/HDR/DLSS.
 *
 * Hook architecture (0.00 ms gameplay overhead; verified identical TW & EN):
 *   1. RG_App_InitDeviceConfig  (early) : post-hook applies locked [56..65]
 *      after vanilla detects PixelShader caps (RVG_GraphicsQualityLevel_R98).
 *   2. RG_Save_Read_R220        (early) : post-hook snapshots real saved
 *      [56..65] for live-toggle restore, then patches SaveSingleton before
 *      boot/manual memcpy into KsgTableSet.
 *   3. RG_Options_ApplyMultiSampleState_R266 : forces AA=OFF (1) when locked.
 *   4. RG_Options_ApplyTextureFilter57_R189  : forces Filter=High (0) when locked.
 *   5. RG_Options_UpdateRowVisibility_maybe  : greys out rows 0..8 in Graphics
 *      Options while locked (updates live on next frame when toggled).
 *   6. RG_Options_RestoreAllStates_maybe     : no-op guard on Reset while locked.
 *
 * Static IAT impact: ZERO.
 * ============================================================================ */
#include "ui/ui_game_gfx_lock.h"
#include "sm5_core.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"

#include <string.h>

#define GFX_LOCK_FIELD_COUNT 10u /* KsgTableSet[56..65]: +0x00E0 .. +0x0104 */

/* Target locked values for GSG_KsgTableSet[56..65]:
 *   [0] +0xE0 table[56] Vanilla AA       = 1 (OFF; preserves Bloom & mod AA)
 *   [1] +0xE4 table[57] Texture Filter   = 0 (High / Anisotropic)
 *   [2] +0xE8 table[58] Quality Preset   = 3 (Custom)
 *   [3] +0xEC table[59] Character Count  = 0 (Max)
 *   [4] +0xF0 table[60] View Distance    = 0 (Farthest)
 *   [5] +0xF4 table[61] LOD              = 0 (High)
 *   [6] +0xF8 table[62] Texture          = 0 (High)
 *   [7] +0xFC table[63] Dynamic Shadows  = 0 (ON)
 *   [8] +0x100 table[64] Bloom           = 0 (ON)
 *   [9] +0x104 table[65] Shader          = 0 (High) */
static const uint32_t k_locked_vals[GFX_LOCK_FIELD_COUNT] = {
    1u, 0u, 3u, 0u, 0u, 0u, 0u, 0u, 0u, 0u
};

/* ---- Verified Cross-Language Prologues (TW SM5_clean_fix7 & EN DW6_WIN) ---- */
static const uint8_t k_pro_ebp_align8[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8 };
static const uint8_t k_pro_save_read[8]  = { 0x51, 0x56, 0x57, 0xE8, 0x00, 0x00, 0x00, 0x00 };
static const uint8_t k_msk_save_read[8]  = { 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
static const uint8_t k_pro_update_vis[11] = {
    0x8B, 0x4E, 0x04, 0xB0, 0x01, 0x88, 0x81, 0x84, 0x19, 0x00, 0x00
};

/* ---- Runtime Configuration ---- */
static struct {
    int lock_game_graphics;
} g_gfx_lock_cfg = { 1 };

static inline int is_lock_enabled(void)
{
    return (*(volatile const int *)&g_gfx_lock_cfg.lock_game_graphics) != 0;
}

static inline int is_user_range(uintptr_t base, size_t size)
{
    return size > 0u &&
           sm5_is_user_ptr(base) &&
           (base <= (UINTPTR_MAX - (size - 1u))) &&
           sm5_is_user_ptr(base + (size - 1u));
}

/* ---- State & Trampolines ---- */
typedef void *(__cdecl   *fn_get_ptr_t)(void);
typedef void  (__cdecl   *fn_init_dev_cfg_t)(void);
typedef int   (__cdecl   *fn_save_read_t)(void);
typedef int   (__stdcall *fn_apply_tex_filter_t)(int *p_options, int n_filter_mode);
typedef void *(__stdcall *fn_restore_all_t)(void *p_options);

static fn_init_dev_cfg_t     g_orig_init_dev_cfg     = NULL;
static fn_save_read_t        g_orig_save_read        = NULL;
static void                 *g_orig_apply_msaa       = NULL; /* __userpurge (eax, [esp+4]), ret 4 */
static fn_apply_tex_filter_t g_orig_apply_tex_filter = NULL;
static void                 *g_orig_gfx_update_vis   = NULL; /* __usercall (esi) */
static fn_restore_all_t      g_orig_gfx_restore_all  = NULL;

static SRWLOCK       g_lock_srw         = SRWLOCK_INIT;
static uint32_t      g_backup_vals[GFX_LOCK_FIELD_COUNT];
static int           g_backup_valid     = 0;
static int           g_is_applied       = 0;
static volatile LONG g_init_cfg_hits    = 0;
static volatile LONG g_early_installed  = 0;
static volatile LONG g_early_hook_count = 0;
static volatile LONG g_menu_installed   = 0;

/* ---- Helpers ---- */
static uint32_t *get_tableset_gfx_base(void)
{
    uintptr_t ts;
    if (!g_va.ui.fn_tableset_get)
        return NULL;
    ts = (uintptr_t)((fn_get_ptr_t)g_va.ui.fn_tableset_get)();
    if (!is_user_range(ts, SM5_OFF_TS_MSAA + sizeof(k_locked_vals)))
        return NULL;
    return (uint32_t *)(ts + SM5_OFF_TS_MSAA);
}

static uint32_t *get_save_buf_gfx_base(void)
{
    uintptr_t buf;
    if (!g_va.ui.fn_save_singleton_get)
        return NULL;
    buf = (uintptr_t)((fn_get_ptr_t)g_va.ui.fn_save_singleton_get)();
    if (!is_user_range(buf, SM5_OFF_TS_MSAA + sizeof(k_locked_vals)))
        return NULL;
    return (uint32_t *)(buf + SM5_OFF_TS_MSAA);
}

static void write_locked_block(uint32_t *dst)
{
    uint32_t i;
    for (i = 0u; i < GFX_LOCK_FIELD_COUNT; ++i)
        dst[i] = k_locked_vals[i];
}

static void apply_lock_to_tableset(int capture_if_unapplied)
{
    uint32_t *dst = get_tableset_gfx_base();
    if (!dst)
        return;

    AcquireSRWLockExclusive(&g_lock_srw);
    if (!g_backup_valid || (capture_if_unapplied && !g_is_applied)) {
        memcpy(g_backup_vals, dst, sizeof(g_backup_vals));
        g_backup_valid = 1;
    }
    write_locked_block(dst);
    g_is_applied = 1;
    ReleaseSRWLockExclusive(&g_lock_srw);
}

static void restore_backup_to_tableset(void)
{
    uint32_t *dst = get_tableset_gfx_base();
    if (!dst)
        return;

    AcquireSRWLockExclusive(&g_lock_srw);
    if (g_backup_valid) {
        memcpy(dst, g_backup_vals, sizeof(g_backup_vals));
    }
    g_is_applied = 0;
    ReleaseSRWLockExclusive(&g_lock_srw);
}

/* ---- Parameter Change Callback ---- */
static void on_lock_game_gfx_changed(const sm5_param_t *p)
{
    (void)p;
    if (is_lock_enabled()) {
        apply_lock_to_tableset(1);
        SM5_LOGI("gfx_lock", "Live enabled: locked KsgTableSet[56..65] to Custom/Max/Farthest/High/ON");
    } else {
        restore_backup_to_tableset();
        SM5_LOGI("gfx_lock", "Live disabled: restored previous KsgTableSet[56..65]");
    }
}

static const sm5_param_t k_gfx_lock_params[] = {
    { "Display", "LockGameGraphics", "SM5MOD_LOCK_GAME_GFX",
      "Lock Vanilla Graphics Settings",
      "Lock built-in graphics & texture filtering to optimal custom high "
      "(Custom/Max/Farthest/High/High/Shadow ON/Bloom ON/Shader High/Filter High, Vanilla AA OFF)",
      SM5_PARAM_BOOL, SM5_APPLY_STAGE_RELOAD, SM5_PF_NONE,
      &g_gfx_lock_cfg.lock_game_graphics, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0,
      "Modules.UI", NULL, on_lock_game_gfx_changed },
};

void ui_game_gfx_lock_register_params(void)
{
    sm5_param_register_list(k_gfx_lock_params, SM5_ARRAY_LEN(k_gfx_lock_params));
}

/* ---- Hook 1: RG_App_InitDeviceConfig (__cdecl, 0 args) ---- */
static void __cdecl hk_init_device_config(void)
{
    InterlockedIncrement(&g_init_cfg_hits);
    /* Run vanilla first so PixelShader caps (RVG_GraphicsQualityLevel_R98) are populated. */
    g_orig_init_dev_cfg();

    if (is_lock_enabled()) {
        apply_lock_to_tableset(0);
    }
}

/* ---- Hook 2: RG_Save_Read_R220 (__cdecl, 0 args, returns 0 on success) ---- */
static int __cdecl hk_save_read(void)
{
    int rc = g_orig_save_read();
    if (rc == 0) {
        uint32_t *buf = get_save_buf_gfx_base();
        if (buf) {
            AcquireSRWLockExclusive(&g_lock_srw);
            /* Always snapshot the player's real save.dat settings for live-toggle restore. */
            memcpy(g_backup_vals, buf, sizeof(g_backup_vals));
            g_backup_valid = 1;
            if (is_lock_enabled()) {
                write_locked_block(buf);
                g_is_applied = 1;
            }
            ReleaseSRWLockExclusive(&g_lock_srw);
        }
    }
    return rc;
}

/* ---- Hook 3: RG_Options_ApplyMultiSampleState_R266 (__userpurge eax, [esp+4], ret 4) ---- */
static __attribute__((naked)) void hk_opt_apply_msaa(void)
{
    __asm__ volatile (
        "cmp dword ptr [%c0], 0\n\t"
        "je 1f\n\t"
        "mov eax, 1\n\t" /* 1 = Vanilla AA OFF (keeps Bloom ON & avoids MSAA conflict) */
        "1:\n\t"
        "jmp dword ptr [%c1]\n\t"
        :
        : "i" (&g_gfx_lock_cfg.lock_game_graphics),
          "i" (&g_orig_apply_msaa)
    );
}

/* ---- Hook 4: RG_Options_ApplyTextureFilter57_R189 (__stdcall) ---- */
static int __stdcall hk_opt_apply_tex_filter(int *p_options, int n_filter_mode)
{
    if (is_lock_enabled())
        n_filter_mode = 0; /* 0 = High (Anisotropic) */
    return g_orig_apply_tex_filter(p_options, n_filter_mode);
}

/* ---- Hook 5: RG_Options_UpdateRowVisibility_maybe (__usercall esi) ---- */
/* Pure integer helper: zero floating-point/XMM instructions generated. */
static __attribute__((noinline)) void __cdecl apply_gfx_rows_locked(const int *p_options)
{
    uintptr_t ui_obj;
    uint32_t row;

    if (!is_user_range((uintptr_t)p_options, 2u * sizeof(int)))
        return;
    ui_obj = (uintptr_t)(uint32_t)p_options[1];
    if (!is_user_range(ui_obj,
                       SM5_OFF_OPT_UI_ROW_ENABLE +
                       (SM5_GFX_OPT_ROW_COUNT - 1u) * SM5_OFF_OPT_UI_ROW_STRIDE + 1u))
        return;

    for (row = 0u; row < SM5_GFX_OPT_ROW_COUNT; ++row) {
        *(volatile uint8_t *)(ui_obj + SM5_OFF_OPT_UI_ROW_ENABLE +
                              row * SM5_OFF_OPT_UI_ROW_STRIDE) = 0u;
    }
}

static __attribute__((naked)) void hk_opt_gfx_update_vis(void)
{
    __asm__ volatile (
        "call dword ptr [%c0]\n\t"
        "cmp dword ptr [%c1], 0\n\t"
        "je 1f\n\t"
        "push eax\n\t"
        "push ecx\n\t"
        "push edx\n\t"
        "push esi\n\t"
        "call %c2\n\t"
        "add esp, 4\n\t"
        "pop edx\n\t"
        "pop ecx\n\t"
        "pop eax\n\t"
        "1:\n\t"
        "ret\n\t"
        :
        : "i" (&g_orig_gfx_update_vis),
          "i" (&g_gfx_lock_cfg.lock_game_graphics),
          "i" (apply_gfx_rows_locked)
    );
}

/* ---- Hook 6: RG_Options_RestoreAllStates_maybe (__stdcall) ---- */
static void * __stdcall hk_opt_gfx_restore_all(void *p_options)
{
    if (is_lock_enabled())
        return p_options;
    return g_orig_gfx_restore_all(p_options);
}

/* ---- Installation ---- */
int ui_game_gfx_lock_early_init(void)
{
    int n = 0;

    if (InterlockedCompareExchange(&g_early_installed, 1, 0) != 0)
        return 0;
    if (!g_va.ui.fn_tableset_get) {
        SM5_LOGW("gfx_lock", "Early init skipped: fn_tableset_get missing in EXE profile");
        return 0;
    }

    if (g_va.ui.fn_init_device_config) {
        if (sm5_hook_install_detour(g_va.ui.fn_init_device_config,
                                    k_pro_ebp_align8, NULL, sizeof(k_pro_ebp_align8),
                                    (void *)hk_init_device_config,
                                    (void **)&g_orig_init_dev_cfg,
                                    "gfx_lock.init_dev_cfg")) {
            ++n;
        }
    }

    if (g_va.ui.fn_save_read && g_va.ui.fn_save_singleton_get) {
        if (sm5_hook_install_detour(g_va.ui.fn_save_read,
                                    k_pro_save_read, k_msk_save_read, sizeof(k_pro_save_read),
                                    (void *)hk_save_read,
                                    (void **)&g_orig_save_read,
                                    "gfx_lock.save_read")) {
            ++n;
        }
    }

    InterlockedExchange(&g_early_hook_count, (LONG)n);
    SM5_LOGI("gfx_lock", "Early init installed %d/2 hooks (LockGameGraphics=%d)",
             n, is_lock_enabled());
    return n;
}

int ui_game_gfx_lock_install(void)
{
    int n = 0;

    if (InterlockedCompareExchange(&g_menu_installed, 1, 0) != 0)
        return 1;

    /* Ensure early hooks are installed if early_init was bypassed. */
    if (InterlockedCompareExchange(&g_early_installed, 0, 0) == 0)
        ui_game_gfx_lock_early_init();

    if (!g_va.ui.fn_tableset_get) {
        SM5_LOGW("gfx_lock", "Install skipped: fn_tableset_get missing in EXE profile");
        return 0;
    }

    if (g_va.ui.fn_opt_apply_msaa) {
        if (sm5_hook_install_detour(g_va.ui.fn_opt_apply_msaa,
                                    k_pro_ebp_align8, NULL, sizeof(k_pro_ebp_align8),
                                    (void *)hk_opt_apply_msaa,
                                    &g_orig_apply_msaa,
                                    "gfx_lock.opt_apply_msaa")) {
            ++n;
        }
    }

    if (g_va.ui.fn_opt_apply_tex_filter) {
        if (sm5_hook_install_detour(g_va.ui.fn_opt_apply_tex_filter,
                                    k_pro_ebp_align8, NULL, sizeof(k_pro_ebp_align8),
                                    (void *)hk_opt_apply_tex_filter,
                                    (void **)&g_orig_apply_tex_filter,
                                    "gfx_lock.opt_apply_filter")) {
            ++n;
        }
    }

    if (g_va.ui.fn_opt_gfx_update_vis) {
        if (sm5_hook_install_detour(g_va.ui.fn_opt_gfx_update_vis,
                                    k_pro_update_vis, NULL, sizeof(k_pro_update_vis),
                                    (void *)hk_opt_gfx_update_vis,
                                    &g_orig_gfx_update_vis,
                                    "gfx_lock.opt_update_vis")) {
            ++n;
        }
    }

    if (g_va.ui.fn_opt_gfx_restore_all) {
        if (sm5_hook_install_detour(g_va.ui.fn_opt_gfx_restore_all,
                                    k_pro_ebp_align8, NULL, sizeof(k_pro_ebp_align8),
                                    (void *)hk_opt_gfx_restore_all,
                                    (void **)&g_orig_gfx_restore_all,
                                    "gfx_lock.opt_restore_all")) {
            ++n;
        }
    }

    /* Late-attach fallback: if InitDeviceConfig already ran before injection, apply now. */
    if (is_lock_enabled() && InterlockedCompareExchange(&g_init_cfg_hits, 0, 0) == 0) {
        apply_lock_to_tableset(0);
    }

    SM5_LOGI("gfx_lock", "Menu hooks installed %d/4 (early=%ld, LockGameGraphics=%d)",
             n, (long)InterlockedCompareExchange(&g_early_hook_count, 0, 0), is_lock_enabled());
    return (n > 0 || InterlockedCompareExchange(&g_early_hook_count, 0, 0) > 0) ? 1 : 0;
}
