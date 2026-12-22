/* ============================================================================
 * main.c - _sm5mod Single Entry Point & Deterministic Staged Boot Orchestrator
 *
 * Static IAT strictly limited to kernel32 / msvcrt / user32 / gdi32.
 * All heavier system DLLs (d3d9, winmm, shell32, imm32, msctf, ole32,
 * mmdevapi, avrt, dbghelp, sm5codecs) are resolved lazily outside DllMain.
 * ============================================================================ */
#include "sm5_core.h"
#include "sm5_log.h"
#include "sm5_diag.h"
#include "sm5_hook.h"
#include "sm5_param.h"
#include "sm5_config.h"
#include "sm5_io.h"
#include "sm5_codecs.h"
#include "sm5_exe_detect.h"
#include "sm5_va.h"
#include "vfs/vfs_dispatch.h"
#include "vfs/vfs_fastload.h"
#include "vfs/vfs_portpak.h"
#include "fixes/fix_engine.h"
#include "fixes/frame_loop.h"
#include "fixes/perf_engine.h"
#include "fps/fps_pacer.h"
#include "platform/win_window.h"
#include "platform/win_ime.h"
#include "platform/win_input.h"
#include "d3d/d3d_ex.h"
#include "d3d/d3d_hub.h"
#include "d3d/d3d_scene_pipe.h"
#include "d3d/d3d_rt_scale.h"
#include "d3d/d3d_screenshot.h"
#include "gfx/stage_profile.h"
#include "gfx/scene/draw_dist.h"
#include "gfx/scene/near_grass.h"
#include "gfx/scene/slot_pools.h"
#include "gfx/scene/terrain_tex.h"
#include "gfx/scene/tree_billboard.h"
#include "gfx/unit/unit_cap.h"
#include "gfx/unit/unit_lod_perf.h"
#include "gfx/unit/unit_visibility.h"
#include "gfx/render/atmo_fog.h"
#include "gfx/render/depth_intz.h"
#include "gfx/render/aa_msaa.h"
#include "gfx/render/postfx_hdr.h"
#include "gfx/render/lighting_gtao.h"
#include "gfx/render/pbr_material.h"
#include "gfx/render/water_phys.h"
#include "gfx/shadow/shadow_unit_pool.h"
#include "gfx/shadow/shadow_coverage.h"
#include "gfx/shadow/shadow_edge.h"
#include "gfx/shadow/shadow_item.h"
#include "gfx/shadow/shadow_cascade.h"
#include "gfx/upscale/dlss_client.h"
#include "hd/hd_dds.h"
#include "hd/hd_sm5pak.h"
#include "hd/hd_vfs.h"
#include "hd/hd_io.h"
#include "hd/hd_stream.h"
#include "hd/hd_tex.h"
#include "ui/ui_resolution.h"
#include "ui/ui_game_gfx_lock.h"
#include "ui/ui_hud_layout.h"
#include "ui/ui_overlay.h"
#include "audio/audio_out.h"
#include "audio/audio_bgm.h"
#include "audio/audio_voice.h"
#include "audio/audio_sfx_hal.h"
#include "audio/audio_combat_mix.h"
#include "video/video_movie.h"
#include "content/content_moveset.h"
#include "content/content_map.h"
#include "content/content_musou.h"
#include "content/content_gallery.h"
#include "content/content_ui_save.h"
#include "content/content_scenario.h"
#include "content/content_menghuo.h"
#include <stdio.h>
#include <string.h>

HINSTANCE g_sm5_hinst = NULL;
char      g_sm5_mod_dir[MAX_PATH];
char      g_sm5_game_dir[MAX_PATH];

/* ---- General / Master Runtime Parameters ---- */
typedef struct sm5_general_cfg_s {
    int  enable;
    int  log_level;
    int  early_dpi_aware;
    /* Master domain enable switches (0 = zero patches & zero memory for that domain) */
    int  en_platform;
    int  en_vfs;
    int  en_d3d;
    int  en_ui;
    int  en_fixes;
    int  en_gfx;
    int  en_fps;
    int  en_hd;
    int  en_video;
    int  en_audio;
    int  en_content;
    int  en_overlay;
} sm5_general_cfg_t;

static sm5_general_cfg_t g_cfg;
static sm5_exe_info_t    g_boot_exe_info;
static int               g_profile_committed = 0;
static int               g_legacy_res_off    = 0;

static void on_log_level_changed(const sm5_param_t *p)
{
    (void)p;
    sm5_log_set_level(g_cfg.log_level);
}

static const char *const k_log_level_names[] = {
    "error", "warn", "info", "debug", "trace"
};

static const sm5_param_t k_general_params[] = {
    { "General", "Enable",         "SM5MOD_ENABLE",   "Master Enable",       "0 disables all patches cleanly",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.enable,          0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "General", "LogLevel",       "SM5MOD_LOG",      "Log Verbosity",       "0=error, 1=warn, 2=info, 3=debug, 4=trace",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE,    SM5_PF_NONE, &g_cfg.log_level,       0, 2, 0, 4, 1, NULL, k_log_level_names, 5, NULL, NULL, on_log_level_changed },
    { "General", "EarlyDpiAware",  "SM5RES_DPI",      "Early PMv2 DPI Aware","Enable Per-Monitor v2 DPI awareness before CreateWindow",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.early_dpi_aware, 0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },

    { "Modules", "Platform",       "SM5MOD_PLATFORM", "Platform (Window/IME/Input)", "DPI, Unicode, Borderless, IME, DirectInput",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.en_platform,     0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Modules", "VFS",            "SM5MOD_VFS",      "VFS & FastLoad",              "Unified LINKDATA dispatch, .portpak, ~8.6x FastLoad",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.en_vfs,          0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Modules", "D3D",            "SM5MOD_D3D",      "D3D9Ex & Hub",                "D3D9Ex FLIPEX, D3D Hub, Scene Pipe, Screenshot",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.en_d3d,          0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Modules", "UI",             "SM5MOD_UI",       "Resolution & Ultrawide HUD",  "Unbound resolutions & 4K/UW HUD layout",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.en_ui,           0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Modules", "Fixes",          "SM5MOD_FIXES",    "Engine Fixes & CPU Perf",     "Vanilla bugfixes + general CPU/D3D optimizations",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.en_fixes,        0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Modules", "Graphics",       "SM5MOD_GFX",      "Graphics Engine",             "Draw distance, unitcap, shadows, MSAA/PBR/Water/HDR",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.en_gfx,          0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Modules", "FPS",            "SM5MOD_FPS",      "High-FPS Interp",             "Decoupled >60fps pacing & camera/unit/cloth/fx interp",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.en_fps,          0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Modules", "HDAssets",       "SM5MOD_HD",       "HD Texture & Normal Engine",  ".sm5pak / loose DDS & BC5 normal map streaming",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.en_hd,           0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Modules", "Video",          "SM5MOD_VIDEO",    "H.265 Video Player",          "Pure SW H.265/MP4 decoder & exact-FPS PLL pacer",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.en_video,        0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Modules", "Audio",          "SM5MOD_AUDIO",    "Unified Audio & Combat Mix",  "WASAPI Float32 mixer, BGM/Voice/HRTF SE & combat mix",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.en_audio,        0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Modules", "ContentPort",    "SM5MOD_CONTENT",  "Special Content Port",        "35 maps, SP scenarios, 6 movesets, Musou, Meng Huo",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.en_content,      0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "Modules", "Overlay",        "SM5MOD_OVERLAY",  "In-Game Mod Menu",            "Reserved D3D9 overlay menu hook",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg.en_overlay,      0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
};

static void extract_dir(const char *full_path, char *out_dir, size_t out_cap)
{
    char *slash;
    lstrcpynA(out_dir, full_path, (int)out_cap);
    slash = strrchr(out_dir, '\\');
    if (slash) *slash = '\0';
}

static void register_all_params_and_load_config(void)
{
    char ini_path[MAX_PATH];
    char local_ini[MAX_PATH];
    char env_buf[16];

    sm5_param_init();
    sm5_param_register_list(k_general_params, SM5_ARRAY_LEN(k_general_params));
    sm5_diag_register_params();

    /* Phase 1 domain parameters */
    win_window_register_params();
    win_ime_register_params();
    win_input_register_params();
    d3d_ex_register_params();
    d3d_screenshot_register_params();
    ui_res_register_params();
    ui_game_gfx_lock_register_params();
    ui_hud_register_params();
    vfs_fastload_register_params();

    /* Phase 2 domain parameters (Video & Audio) */
    vid_movie_register_params();
    aud_out_register_params();
    aud_bgm_register_params();
    aud_voice_register_params();
    aud_sfx_register_params();

    /* Phase 3A domain parameters (VFS Portpak, Engine Fixes, Audio Combat Mix) */
    vfs_portpak_register_params();
    fix_engine_register_params();
    aud_combat_mix_register_params();

    /* Phase 3B/3C domain parameters (Special Content Port) */
    content_moveset_register_params();
    content_map_register_params();
    content_musou_register_params();
    content_gallery_register_params();
    content_ui_save_register_params();
    content_scenario_register_params();
    content_menghuo_register_params();

    /* Phase 4 domain parameters (Perf Engine & High-FPS Pacer/Interp) */
    perf_engine_register_params();
    fps_pacer_register_params();

    /* Phase 5A domain parameters (D3D RT Scale & Per-Stage Render Profile) */
    d3d_rt_scale_register_params();
    gfx_stage_prof_register_params();

    /* Phase 5B domain parameters (Scene DrawDist, NearGrass, SlotPools, TerrainTex, TreeBB) */
    gfx_draw_dist_register_params();
    gfx_near_grass_register_params();
    gfx_slot_pools_register_params();
    gfx_terrain_tex_register_params();
    gfx_tree_bb_register_params();

    /* Phase 5C domain parameters (Unit Capacity, LOD/Anim Perf, Visibility/Camp) */
    gfx_unitcap_register_params();
    gfx_unit_lod_register_params();
    gfx_unit_vis_register_params();

    /* Phase 5D/5E domain parameters (Atmospheric Fog, Shadow Foundation & Dual-Cascade/PCSS) */
    gfx_fog_register_params();
    gfx_shadow_unit_register_params();
    gfx_shadow_cov_register_params();
    gfx_shadow_edge_register_params();
    gfx_shadow_item_register_params();
    gfx_shadow_cascade_register_params();

    /* Phase 5F-5I domain parameters (INTZ Depth/DOF, MSAA, HDR, Lighting, PBR, Water & DLSS/DLAA) */
    gfx_depth_register_params();
    gfx_msaa_register_params();
    gfx_hdr_register_params();
    gfx_lighting_register_params();
    gfx_pbr_register_params();
    gfx_water_register_params();
    gfx_dlss_register_params();

    /* Phase 6 domain parameters (HD Texture & Companion Normal Map Engine) */
    hd_tex_register_params();

    /* Phase 7 domain parameters (In-Game Overlay Menu) */
    ui_overlay_register_params();

    _snprintf(ini_path, sizeof(ini_path), "%s\\config\\sm5mod.ini", g_sm5_mod_dir);
    ini_path[sizeof(ini_path) - 1] = '\0';

    {
        char env_local[MAX_PATH];
        const char *lang = (g_boot_exe_info.profile && g_boot_exe_info.profile->lang_tag)
                               ? g_boot_exe_info.profile->lang_tag : NULL;
        int force_local_save = 0;
        int local_rc = -1;

        DWORD env_len = GetEnvironmentVariableA("SM5MOD_LOCAL_INI", env_local, (DWORD)sizeof(env_local));
        if (env_len > 0u && env_len < (DWORD)sizeof(env_local) && env_local[0]) {
            if ((env_local[0] && env_local[1] == ':') ||
                env_local[0] == '\\' || env_local[0] == '/') {
                lstrcpynA(local_ini, env_local, (int)sizeof(local_ini));
            } else {
                _snprintf(local_ini, sizeof(local_ini), "%s\\%s", g_sm5_mod_dir, env_local);
                local_ini[sizeof(local_ini) - 1] = '\0';
            }
            force_local_save = 1;
        } else if (lang && _stricmp(lang, "tw") != 0) {
            /* Non-TW EXEs (e.g. EN/JP/SC) always isolate overrides to sm5mod.<lang>.local.ini
             * so saving in-game never mutates shared sm5mod.ini or TW sm5mod.local.ini. */
            _snprintf(local_ini, sizeof(local_ini), "%s\\config\\sm5mod.%s.local.ini",
                      g_sm5_mod_dir, lang);
            local_ini[sizeof(local_ini) - 1] = '\0';
            force_local_save = 1;
        } else {
            /* TW (or unknown EXE): prefer sm5mod.tw.local.ini if present, else legacy sm5mod.local.ini. */
            char lang_local[MAX_PATH];
            _snprintf(lang_local, sizeof(lang_local), "%s\\config\\sm5mod.tw.local.ini", g_sm5_mod_dir);
            lang_local[sizeof(lang_local) - 1] = '\0';
            if (GetFileAttributesA(lang_local) != INVALID_FILE_ATTRIBUTES) {
                lstrcpynA(local_ini, lang_local, (int)sizeof(local_ini));
            } else {
                _snprintf(local_ini, sizeof(local_ini), "%s\\config\\sm5mod.local.ini", g_sm5_mod_dir);
                local_ini[sizeof(local_ini) - 1] = '\0';
            }
        }

        if (sm5_config_load_ini(ini_path) < 0)
            SM5_LOGW("boot", "Config not found (%s); using built-in defaults", ini_path);
        sm5_config_capture_base_snapshot();
        local_rc = sm5_config_load_ini(local_ini);
        sm5_config_set_paths(ini_path, local_ini, (local_rc >= 0 || force_local_save) ? 1 : 0);
        sm5_config_apply_env_overrides();
        sm5_log_set_level(g_cfg.log_level);
    }

    if (GetEnvironmentVariableA("SM5RES_OFF", env_buf, sizeof(env_buf)) > 0 && env_buf[0] != '0')
        g_legacy_res_off = 1;
}

static DWORD WINAPI sm5_boot_thread(LPVOID arg)
{
    int ready = 0;
    (void)arg;

    SM5_LOGI("boot", "=== _sm5mod %s boot_thread (mod_dir=%s, game_dir=%s) ===",
             SM5_MOD_VERSION_STR, g_sm5_mod_dir, g_sm5_game_dir);

    if (!g_cfg.enable || g_legacy_res_off) {
        SM5_LOGI("boot", "Disabled (Enable=%d SM5RES_OFF=%d) -> 0 patches installed",
                 g_cfg.enable, g_legacy_res_off);
        return 0;
    }

    if (!sm5_hook_init()) {
        SM5_LOGE("boot", "sm5_hook_init failed -> aborting with 0 patches");
        return 0;
    }

    /* If .text/.data were not yet unpacked during DllMain (e.g. SafeDisc shell),
     * poll aggressively (2 ms for the first 4 s, then 25 ms up to 60 s) BEFORE
     * any LoadLibrary/disk I/O so pre-WinMain hooks land immediately after shell
     * decryption before CreateWindowExA / Direct3DCreate9 / InitDirectInput run. */
    if (!g_profile_committed) {
        DWORD wait_t0, elapsed_ms = 0u;
        int early_n = 0;

        if (!sm5_exe_inspect_header(&g_boot_exe_info)) {
            SM5_LOGE("boot", "Unsupported host EXE (ts=0x%08X ep=0x%06X size=0x%08X) -> 0 patches",
                     g_boot_exe_info.pe_timestamp, g_boot_exe_info.entry_rva,
                     g_boot_exe_info.size_of_image);
            return 0;
        }
        wait_t0 = GetTickCount();
        for (;;) {
            if (sm5_exe_anchors_ready(&g_boot_exe_info)) {
                ready = 1;
                break;
            }
            elapsed_ms = GetTickCount() - wait_t0;
            if (elapsed_ms >= 60000u)
                break;
            Sleep((elapsed_ms < 4000u) ? 2u : 25u);
        }
        if (!ready) {
            sm5_diag_disarm_second_chance();
            SM5_LOGE("boot", "Timed out waiting for .text/.data anchors -> aborting with 0 patches");
            return 0;
        }
        elapsed_ms = GetTickCount() - wait_t0;
        if (elapsed_ms > 0u)
            SM5_LOGI("boot", ".text/.data ready after %lu ms", (unsigned long)elapsed_ms);

        sm5_exe_commit_profile(&g_boot_exe_info);
        g_profile_committed = 1;

        /* Install lightweight pre-WinMain hooks immediately before any LoadLibrary
         * or heavy subsystem setup to minimize startup race on packed EXEs. */
        early_n += sm5_diag_early_init();
        sm5_diag_rearm_uef();
        if (g_cfg.en_platform) {
            early_n += win_window_early_init();
            early_n += win_ime_early_init();
            early_n += win_input_early_init();
        }
        if (g_cfg.en_d3d) {
            early_n += d3d_ex_early_init();
        }
        if (g_cfg.en_ui) {
            early_n += ui_game_gfx_lock_early_init();
        }
        SM5_LOGI("boot", "Post-unpack early init complete (%d pre-WinMain hooks)", early_n);
    }

    /* Run dbghelp lazy load, module snapshot, SafeDisc debugger probe & dump
     * rotation AFTER unpack polling so packed EXEs never stall behind LoadLibrary. */
    sm5_diag_init_runtime();

    if (!g_boot_exe_info.is_laa && (g_cfg.en_hd || g_cfg.en_gfx)) {
        SM5_LOGW("boot", "Host EXE is NOT Large-Address-Aware (2GB VA limit); "
                         "run tools/patch_laa.py to generate an LAA copy and avoid OOM with HD/GFX");
    }

    /* ---- Phase 1 Domain Subsystems (replaces legacy sm5resmod.dll) ---- */
    if (g_cfg.en_platform) {
        win_window_install();
        win_ime_install();
        win_input_install(win_get_alt_enter_enabled());
    }
    if (g_cfg.en_d3d) {
        /* Always install lightweight PresentFrame entry hook so Screenshot.Enable
         * and Platform.AltEnter (both SM5_APPLY_LIVE) work if toggled live from 0->1. */
        d3d_ex_install(1);
    }

    /* ---- Phase 5 Graphics, Scene, Unit, Fog, Shadow, Depth, MSAA, HDR, Lighting, PBR, Water & DLSS ---- */
    if (g_cfg.en_d3d) {
        d3d_hub_install();
        d3d_scene_pipe_install();
        d3d_rt_scale_install();
    }
    if (g_cfg.en_fixes) {
        fix_engine_install_slotb_fix();
        perf_engine_install_filter_dedup();
    }
    if (g_cfg.en_gfx) {
        gfx_stage_prof_install();
        /* Install slot_pools BEFORE draw_dist so B29 checks B80 matrix-arena ownership */
        gfx_slot_pools_install();
        gfx_draw_dist_install();
        gfx_near_grass_install();
        gfx_terrain_tex_install();
        gfx_tree_bb_install();
        /* UnitCap BEFORE LOD/Visibility so smart LOD & B84 see active cap */
        gfx_unitcap_install();
        gfx_unit_lod_install();
        gfx_unit_vis_install();
        /* Atmospheric Fog, Shadow Foundation & Dual-Cascade/PCSS
         * (shadow_coverage BEFORE shadow_edge & shadow_cascade) */
        gfx_fog_install();
        if (gfx_shadow_unit_install())
            gfx_unit_lod_set_dist_fallback(gfx_shadow_unit_get_last_dist_for_act);
        gfx_shadow_cov_install();
        gfx_shadow_edge_install();
        gfx_shadow_item_install();
        gfx_shadow_cascade_install();
        /* Hardware INTZ Depth/DOF, MSAA, DLSS/DLAA, HDR, GTAO/CS/Vol, PBR & Water
         * (dlss/lighting/water request INTZ & DLSS disables MSAA BEFORE depth_intz/aa_msaa;
         *  depth_intz BEFORE aa_msaa/dlss; aa_msaa/dlss BEFORE hdr/lighting; lighting BEFORE water_phys) */
        gfx_dlss_request_deps();
        gfx_lighting_request_deps();
        gfx_water_request_deps();
        gfx_depth_install();
        gfx_msaa_install();
        gfx_dlss_install();
        gfx_hdr_install();
        gfx_lighting_install();
        gfx_pbr_install();
        gfx_water_install();
    }
    if (g_cfg.en_ui) {
        ui_res_install();
        ui_game_gfx_lock_install();
        ui_hud_install();
    }
    if (g_cfg.en_vfs) {
        if (sm5_exe_has_cap(SM5_CAP_CONTENT_PORT)) {
            /* Pre-register BulletData zero-collision transform BEFORE arming PortVfs
             * (eliminates boot-order race with CGame::Init #1564/#1565 load and keeps
             * stock bullet slots intact even when ContentPort / MovesetExt is off). */
            content_moveset_register_vfs_transforms();
            vfs_portpak_install();
        }
        vfs_fastload_install();
    }
    /* ---- Phase 6 HD Texture & Companion BC5 Normal Map Engine ---- */
    if (g_cfg.en_hd && g_hd_cfg.enable) {
        if (!d3d_hub_is_active()) {
            SM5_LOGW("hd_tex", "Skipped (requires active d3d_hub for Reset/Present lifecycle) -> 0 hooks installed");
        } else if (!hd_tex_va_ready()) {
            SM5_LOGW("hd_tex", "Incomplete VA profile for hd_tex -> 0 hooks installed");
        } else {
            hd_dds_init();
            hd_sm5pak_init();
            hd_vfs_init();
            hd_io_init();
            if (hd_tex_install()) {
                hd_stream_init();
            } else {
                hd_io_shutdown(0);
                hd_vfs_shutdown(0);
                hd_sm5pak_shutdown(0);
                hd_dds_shutdown(0);
            }
        }
    }
    if (g_cfg.en_fixes || g_cfg.en_fps) {
        frame_loop_install();
    }
    if (g_cfg.en_fixes) {
        fix_engine_install();
    }
    /* Install fps_pacer BEFORE perf_engine so before_draw runs interp+async FX
     * first, then perf_engine unlocks D3D9 MT right around native DrawByMode
     * (after_draw runs in reverse LIFO order to restore D3D9 MT immediately). */
    if (g_cfg.en_fps) {
        fps_pacer_install();
    }
    if (g_cfg.en_fixes) {
        perf_engine_install();
    }
    if (g_cfg.en_platform) {
        win_fixup_existing_window(1);
    }

    /* ---- Phase 2 + 3A Audio/Video Subsystems ---- */
    if (g_cfg.en_video || g_cfg.en_audio) {
        int need_codecs = (g_cfg.en_video && vid_movie_is_enabled()) ||
                          (g_cfg.en_audio && (aud_bgm_is_enabled() ||
                                              aud_voice_is_enabled() ||
                                              aud_sfx_is_enabled()));
        if (need_codecs) {
            sm5_codecs_acquire();
        }
        aud_out_init();
    }
    if (g_cfg.en_video) {
        vid_movie_install();
    }
    if (g_cfg.en_audio) {
        if (g_cfg.en_content) {
            if (sm5_exe_has_cap(SM5_CAP_CONTENT_PORT))
                content_moveset_register_audio();
            if (sm5_exe_has_cap(SM5_CAP_CONTENT_PORT | SM5_CAP_CONTENT_B3))
                content_menghuo_register_audio();
        }
        aud_combat_mix_install();
        aud_bgm_install();
        aud_voice_install();
        aud_sfx_install();
    }

    /* ---- Phase 3B/3C Special Content Port Subsystems (3-tier batch capability gates) ---- */
    if (g_cfg.en_content) {
        const char *lang = (g_boot_exe_info.profile && g_boot_exe_info.profile->lang_tag)
                               ? g_boot_exe_info.profile->lang_tag : "unknown";
        if (sm5_exe_has_cap(SM5_CAP_CONTENT_PORT)) {
            if (sm5_exe_has_cap(SM5_CAP_CONTENT_B3))
                content_menghuo_register_extensions();
            content_moveset_install();
            content_map_install();
            content_ui_save_install();
            content_scenario_install();

            if (sm5_exe_has_cap(SM5_CAP_CONTENT_B2)) {
                content_musou_install();
                content_gallery_install();
            } else {
                SM5_LOGI("boot", "ContentPort Batch 2 (musou/gallery) skipped cleanly (SM5_CAP_CONTENT_B2 not set on '%s')", lang);
            }

            if (sm5_exe_has_cap(SM5_CAP_CONTENT_B3)) {
                content_menghuo_install();
            } else {
                SM5_LOGI("boot", "ContentPort Batch 3 (menghuo) skipped cleanly (SM5_CAP_CONTENT_B3 not set on '%s')", lang);
            }
        } else {
            SM5_LOGI("boot", "ContentPort & PortVfs skipped cleanly (not enabled on '%s' profile)", lang);
        }
    }

    /* ---- Phase 7 In-Game Overlay Menu (strict §1.6 prerequisite gate) ---- */
    if (g_cfg.en_overlay) {
        if (g_cfg.en_platform && g_cfg.en_d3d &&
            d3d_ex_is_present_hooked() && d3d_hub_is_active()) {
            ui_overlay_install();
        } else {
            SM5_LOGW("boot", "Overlay skipped: requires Platform=1, D3D=1, PresentHook & D3DHub");
        }
    }

    sm5_diag_rearm_uef();
    sm5_diag_snapshot_modules();
    sm5_hook_log_summary();
    SM5_LOGI("boot", "Phase 7E boot complete (registered params=%u, hooks=%u)",
             sm5_param_count(), sm5_hook_count());
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        char path[MAX_PATH];
        int dpi = 0;
        g_sm5_hinst = inst;
        DisableThreadLibraryCalls(inst);

        if (GetModuleFileNameA(inst, path, MAX_PATH) > 0)
            extract_dir(path, g_sm5_mod_dir, sizeof(g_sm5_mod_dir));
        if (GetModuleFileNameA(NULL, path, MAX_PATH) > 0)
            extract_dir(path, g_sm5_game_dir, sizeof(g_sm5_game_dir));

        sm5_log_init(g_sm5_mod_dir);
        sm5_diag_install_early(g_sm5_mod_dir);

        /* Inspect host PE header before loading config so per-language local INI
         * (sm5mod.<lang>.local.ini) is selected cleanly (loader-lock safe). */
        (void)sm5_exe_inspect_header(&g_boot_exe_info);

        /* Pure Win32 config load (loader-lock safe) so early hooks honor sm5mod.ini. */
        register_all_params_and_load_config();
        sm5_diag_apply_early_config((g_cfg.enable && !g_legacy_res_off) ? 1 : 0);
        win_set_dpi_aware_enabled(g_cfg.early_dpi_aware);

        if (g_cfg.enable && !g_legacy_res_off && g_cfg.early_dpi_aware)
            dpi = win_enable_dpi_aware();

        SM5_LOGI("main", "Attached sm5mod.dll (%s) base=%p host=%p dpi_mode=%d",
                 SM5_MOD_VERSION_STR, (void *)inst, (void *)GetModuleHandleA(NULL), dpi);

        /* Under Early-Bird APC injection on unpacked EXEs, install critical pre-WinMain
         * hooks synchronously (CRT crash/UEF guard, W1-W8 Unicode, I4 conditional gate,
         * K1/D1, D3D9Ex E1-E4) so R_start / WinMain cannot race ahead before boot_thread. */
        if (g_cfg.enable && !g_legacy_res_off &&
            sm5_exe_inspect_header(&g_boot_exe_info) &&
            sm5_exe_anchors_ready(&g_boot_exe_info) &&
            sm5_hook_init()) {
            int early_n = 0;
            sm5_exe_commit_profile(&g_boot_exe_info);
            g_profile_committed = 1;

            early_n += sm5_diag_early_init();
            if (g_cfg.en_platform) {
                early_n += win_window_early_init();
                early_n += win_ime_early_init();
                early_n += win_input_early_init();
            }
            if (g_cfg.en_d3d) {
                early_n += d3d_ex_early_init();
            }
            if (g_cfg.en_ui) {
                early_n += ui_game_gfx_lock_early_init();
            }
            SM5_LOGI("main", "Synchronous early init complete (%d pre-WinMain hooks)", early_n);
        }

        {
            HANDLE h = CreateThread(NULL, 0, sm5_boot_thread, NULL, 0, NULL);
            if (h) CloseHandle(h);
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        int proc_term = (reserved != NULL);
        if (proc_term)
            sm5_log_set_terminating();
        content_moveset_log_stats();
        content_map_log_stats();
        content_musou_log_stats();
        content_gallery_log_stats();
        content_scenario_log_stats();
        content_menghuo_log_stats();
        content_ui_save_log_stats();
        content_ui_save_shutdown(proc_term);
        vid_movie_shutdown(proc_term);
        aud_sfx_shutdown(proc_term);
        aud_voice_shutdown(proc_term);
        aud_bgm_shutdown(proc_term);
        aud_combat_mix_shutdown();
        aud_out_shutdown(proc_term);
        sm5_codecs_release(proc_term);
        fps_pacer_shutdown(proc_term);
        perf_engine_shutdown(proc_term);
        frame_loop_shutdown();
        fix_engine_shutdown();
        hd_io_shutdown(proc_term);
        hd_stream_shutdown(proc_term);
        hd_tex_shutdown(proc_term);
        hd_vfs_shutdown(proc_term);
        hd_sm5pak_shutdown(proc_term);
        hd_dds_shutdown(proc_term);
        gfx_water_shutdown(proc_term);
        gfx_pbr_shutdown(proc_term);
        gfx_lighting_shutdown(proc_term);
        gfx_hdr_shutdown(proc_term);
        gfx_dlss_shutdown(proc_term);
        gfx_msaa_shutdown(proc_term);
        gfx_depth_shutdown();
        gfx_shadow_cascade_shutdown(proc_term);
        gfx_shadow_item_shutdown();
        gfx_shadow_edge_shutdown();
        gfx_shadow_cov_shutdown();
        gfx_shadow_unit_shutdown();
        gfx_fog_shutdown();
        gfx_unitcap_shutdown(proc_term);
        gfx_tree_bb_shutdown();
        gfx_terrain_tex_shutdown();
        gfx_draw_dist_shutdown();
        gfx_slot_pools_shutdown(proc_term);
        gfx_stage_prof_shutdown();
        d3d_rt_scale_shutdown();
        d3d_scene_pipe_shutdown(proc_term);
        ui_overlay_shutdown(proc_term);
        d3d_hub_shutdown(proc_term);
        vfs_fastload_shutdown(proc_term);
        vfs_portpak_shutdown(proc_term);
        vfs_dispatch_shutdown(proc_term);
        sm5_config_shutdown(proc_term);
        sm5_io_shutdown(proc_term);
        sm5_diag_shutdown(proc_term);
        SM5_LOGI("main", "Detached sm5mod.dll");
        sm5_log_close();
    }
    return TRUE;
}
