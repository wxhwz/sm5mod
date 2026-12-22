/* ============================================================================
 * sm5_va.h - Single Centralized Multi-EXE Virtual Address Table
 *
 * RULE: Feature modules under src/ MUST NEVER hardcode 0x4xxxxx..0x7xxxxx VAs.
 * All code, .rdata, .data, vtable, and IAT addresses are resolved at startup
 * from the detected sm5_exe_profile_t into `g_va` (rebased if base != 0x400000).
 *
 * NOTE: Keep all uintptr_t VA sub-structs BEFORE `uc_sites` so
 * sm5_exe_commit_profile() can automatically rebase every VA slot in one loop.
 * ============================================================================ */
#ifndef SM5_VA_H
#define SM5_VA_H

#include "sm5_core.h"

/* UnitCap site descriptor (Phase 5C: flat profile table in uc_sites_<lang>.h) */
enum sm5_uc_site_kind {
    UC_K_DISP_P1_STATES = 0,
    UC_K_SPAN_U32_N = 1,
    UC_K_DISP_P2_MAIN = 2,
    UC_K_DISP_P3_TABLEB = 3,
    UC_K_P4_GRID_BASE = 4,
    UC_K_P4_BUCKET_OFF = 5,
    UC_K_P4_CAP = 6,
    UC_K_DISP_P5_WPN300 = 7,
    UC_K_CNT_WPN_2N = 8,
    UC_K_P6_MEMSET = 9,
    UC_K_P6_READ_9B = 10,
    UC_K_P6_CAP_4N = 11,
    UC_K_P6_PSENT_PACKED = 12,
    UC_K_P6_PSENT_U16 = 13,
    UC_K_P7_CAMP_BASE = 14,
    UC_K_P7_CAMP_CAP = 15,
    UC_K_P7_CAMP_STRIDE = 16,
    UC_K_DISP_P8_BASE = 17,
    UC_K_DISP_P8_TAIL_ABS = 18,
    UC_K_DISP_P8_TAIL_REL = 19,
    UC_K_P8_CNT = 20,
    UC_K_P8_CNT_M1 = 21,
    UC_K_IMM_HUMAN_N = 22,
    UC_K_IMM_HUMAN_NM1 = 23,
    UC_K_SPAN_STATES_2C = 24,
    UC_K_SPAN_MAIN_2D8 = 25,
    UC_K_SPAN_U16_N = 26,
    UC_K_IMM_HORSE_BASE = 27,
    UC_K_DISP_PAIR_FOLDED = 28,
    UC_K_LEA_NEG_P50_BASE = 29,
    UC_K_LEA_POS_P50_BASE = 30,
    UC_K_IMM_P50_LO = 31,
    UC_K_IMM_P50_HI = 32,
    UC_K_DISP_P50_FOLDED = 33,
    UC_K_GUARD_MINIMAP = 34,
    UC_K_GUARD_2P_SUB75 = 35
};

struct uc_site {
    uint32_t va;
    uint8_t  len;
    uint8_t  op_off;
    uint8_t  op_sz;
    uint8_t  kind;
    uint32_t stock_val;
    uint8_t  orig[16];
};

/* Bulk patch descriptors for Meng Huo (cid=41) profile tables */
typedef struct sm5_mh_u8_site_s {
    uintptr_t va;
    uint8_t   sig[10];
    uint8_t   sig_len;
    uint8_t   imm_off;
    uint8_t   new_val;
} sm5_mh_u8_site_t;

typedef struct sm5_mh_save_disp32_site_s {
    uintptr_t va;
    uint8_t   sig[8];
    uint8_t   sig_len;
    uint8_t   disp_off;
    uint8_t   field_off;
} sm5_mh_save_disp32_site_t;

typedef struct sm5_va_s {
    /* ---- Domain: vfs (R_LinkData_LoadEntry_S191, .portpak Shadow Archive & FastLoad) ---- */
    struct {
        uintptr_t fn_load_idx;            /* TW: 0x00401C80 R_File_LoadLinkDataIndex_R100 */
        uintptr_t va_call_load_idx;       /* TW: 0x0040214D call 0x401C80 in InitLinkDataCtx */
        uintptr_t fn_load_entry;          /* TW: 0x004021D0 R_LinkData_LoadEntry_S191 (sole vfs_dispatch hook) */
        uintptr_t fn_get_entry_size;      /* TW: 0x00402660 R_LinkData_GetEntrySize_R191 */
        uintptr_t fn_get_exit_flag;       /* TW: 0x00402AD0 R_StaticObj_GetInitFlag_maybe */
        uintptr_t fn_blockheap_alloc;     /* TW: 0x00402EB0 GG_BlockHeap_AllocAligned_R166 */
        uintptr_t fn_blockheap_get;       /* TW: 0x00403080 GG_BlockHeap_Get_R12 */
        uintptr_t fn_blockheap_free;      /* TW: 0x00509B40 GG_BlockHeap_FreeViaGlobal_R173 */
        uintptr_t fn_gamedata_get;        /* TW: 0x004040D0 RG_GameData_Get_R166 */
        uintptr_t dat_linkdata_arch_ptr;  /* TW: 0x0075D444 RVG_LinkDataArchivePtr_R166 */
        uintptr_t dat_linkdata_arch_stat; /* TW: 0x00778878 RVG_LinkDataArchive_R166 */
        uintptr_t va_sleep_load_1;        /* TW: 0x00402450 Sleep(1) in LoadEntry */
        uintptr_t va_sleep_load_50;       /* TW: 0x0040245D Sleep(50) in LoadEntry */
        uintptr_t va_sleep_pump_1;        /* TW: 0x004010A3 Sleep(1) in PumpWhileLoading */
        uintptr_t va_frametick_sleep;     /* TW: 0x00613C87 call ds:Sleep in FrameTick */
        uintptr_t iat_sleep;              /* TW: 0x006E4014 __imp_Sleep */
        uintptr_t fn_indexed_cache_get;   /* TW: 0x00403510 R_IndexedCacheConfig_GetOrInit_R282 */
        uintptr_t fn_asyncio_handshake;   /* TW: 0x004028D0 RG_AsyncIO_MainThreadHandshake_R282 */
        uintptr_t dat_asyncio_ptr;        /* TW: 0x0075D448 RVG_AsyncIOStaticObjPtr_R134 */
        uintptr_t dat_linkdata_paths;     /* TW: 0x00751C40 LINKDATA official path pointer table */
    } vfs;

    /* ---- Domain: platform (Window / Unicode / Borderless / IME / Input) ---- */
    struct {
        uintptr_t fn_wndproc;             /* TW: 0x00407C50 RG_App_WndProc_R169 */
        uintptr_t fn_global_state_get;    /* TW: 0x004077E0 GG_KsgGlobalState_Get_R168 */
        uintptr_t fn_center_window;       /* TW: 0x00408060 GG_KsgGlobalState_CenterWindow_R169 */
        uintptr_t fn_reset_video_mode;    /* TW: 0x00408340 GG_KsgGlobalState_ResetVideoModeState_R117 */
        uintptr_t fn_toggle_fullscreen;   /* TW: 0x004085B0 GG_KsgGlobalState_ToggleFullscreen_R169 */
        uintptr_t dat_global_state;       /* TW: 0x007816B8 GVG_KsgGlobalStateStorage_R118 */
        uintptr_t dat_app_title;          /* TW: 0x00719AD4 RVG_szAppWindowTitle_R169 */

        /* Win32 Unicode callsites (W1-W8) */
        uintptr_t va_call_regclass;       /* TW: 0x00405F97 call ds:RegisterClassExA */
        uintptr_t va_call_createwnd;      /* TW: 0x00405FCC call ds:CreateWindowExA */
        uintptr_t va_call_msgbox_snd;     /* TW: 0x00406478 call ds:MessageBoxA (audio) */
        uintptr_t va_call_msgbox_ext;     /* TW: 0x00407D06 call ds:MessageBoxA (exit) */
        uintptr_t va_call_defwnd_1;       /* TW: 0x00407C93 call ds:DefWindowProcA #1 */
        uintptr_t va_call_defwnd_2;       /* TW: 0x00407CE2 call ds:DefWindowProcA #2 */
        uintptr_t va_call_defwnd_3;       /* TW: 0x00407D25 call ds:DefWindowProcA #3 */
        uintptr_t va_call_defwnd_4;       /* TW: 0x00407DD6 call ds:DefWindowProcA #4 */

        /* Borderless fullscreen (B1-B3) */
        uintptr_t va_b1_present_win;      /* TW: 0x004085EA mov [edi+8Ch], ecx */
        uintptr_t va_b1_resume;           /* TW: 0x004085F0 */
        uintptr_t va_b2_setwndlong_fs;    /* TW: 0x00408000 call ds:SetWindowLongA (FS) */
        uintptr_t va_b3_setwndlong_win;   /* TW: 0x00407F93 call ds:SetWindowLongA (Win) */

        /* Conditional IME TranslateMessage sites (I4) */
        uintptr_t va_i4_transmsg_1;       /* TW: 0x00407BFA RG_MessagePump_Step_R126 #1 */
        uintptr_t va_i4_transmsg_2;       /* TW: 0x00407C27 RG_MessagePump_Step_R126 #2 */

        /* DirectInput8 K1 / D1 / A2 */
        uintptr_t va_k1_di_kbd_coop;      /* TW: 0x006145C9 push 5 in InitKeyboard */
        uintptr_t va_d1_call_init_di;     /* TW: 0x0040629C call 0x614480 */
        uintptr_t fn_init_dinput;         /* TW: 0x00614480 RG_Input_InitDirectInput_S196 */
        uintptr_t va_d1_poll_guard;       /* TW: 0x006181A5 jz+10; call; call */
        uintptr_t va_a2_di_event_loop;    /* TW: 0x00615831 mov edx, offset DidEventBuf */
        uintptr_t va_a2_di_event_resume;  /* TW: 0x00615836 mov eax, [edx] */
        uintptr_t dat_di8_init_ok;        /* TW: 0x0075D65D RVG_InputDinputInitOk_R283 */
        uintptr_t dat_di8_ptr;            /* TW: 0x0075D678 RVG_DirectInput8Ptr */
        uintptr_t dat_di_kbd_ptr;         /* TW: 0x0075D67C RVG_DInputKeyboardDevicePtr */
        uintptr_t dat_di_mouse_ptr;       /* TW: 0x0075D680 RVG_DInputMouseDevicePtr */
        uintptr_t dat_input_key_state;    /* TW: 0x0075BF18 RVG_InputKeyState_R283 */
        uintptr_t dat_input_up_edge;      /* TW: 0x0075C050 RVG_InputKeyUpEdgeFlags_R283 */
        uintptr_t dat_input_repeat;       /* TW: 0x0075C158 RVG_InputKeyRepeatFlags_R283 */
        uintptr_t dat_input_hold_tmr;     /* TW: 0x0075C258 RVG_InputKeyHoldTimers_R283 */
        uintptr_t dat_input_prev_state;   /* TW: 0x0075CA58 RVG_InputPrevKeyState_R283 */
        uintptr_t dat_input_down_edge;    /* TW: 0x0075CD30 RVG_InputKeyDownEdgeFlags_R283 */
        uintptr_t dat_di_event_buf;       /* TW: 0x0075CC68 RVG_InputDidEventBuffer_R283 */

        /* DirectInput8 gamepad polling & device vector (Phase 7A) */
        uintptr_t fn_poll_all_gamepads;   /* TW: 0x00615960 RG_Input_PollAllGamepads_S283 */
        uintptr_t dat_input_vec_begin;    /* TW: 0x00767FF0 RVG_InputVectorBegin */
        uintptr_t dat_input_vec_end;      /* TW: 0x00767FF4 RVG_InputVectorEnd */

        /* Win32 IAT slots */
        uintptr_t iat_regclass_a;         /* TW: 0x006E426C */
        uintptr_t iat_createwnd_a;        /* TW: 0x006E4234 */
        uintptr_t iat_msgbox_a;           /* TW: 0x006E4240 */
        uintptr_t iat_defwnd_a;           /* TW: 0x006E420C */
        uintptr_t iat_setwndlong_a;       /* TW: 0x006E4214 */
    } platform;

    /* ---- Domain: d3d (D3D9Ex / Hub / Scene Pipe / RT Scale / Present / Screenshot) ---- */
    struct {
        uintptr_t fn_recreate_dev_res;      /* TW: 0x00625740 GG_KsgDX9Device_RecreateDeviceAndResources_R78 */
        uintptr_t fn_present_frame;         /* TW: 0x00628460 GG_KsgDX9Device_PresentFrame_R70 */
        uintptr_t va_call_present_frame;    /* TW: 0x00687CB5 call 0x628460 in UpdateAudioAndPresent_S199 */
        uintptr_t va_e1_create9_thunk;      /* TW: 0x0062B472 jmp ds:__imp_Direct3DCreate9 */
        uintptr_t iat_direct3d_create9;     /* TW: 0x006E4298 */
        uintptr_t va_e2b_create_dev;        /* TW: 0x00625B0D */
        uintptr_t va_e2b_resume;            /* TW: 0x00625B16 */
        uintptr_t va_e2c_reset_dev;         /* TW: 0x00625B25 */
        uintptr_t va_e2c_resume;            /* TW: 0x00625B32 */
        uintptr_t va_e4a_present_call;      /* TW: 0x00628495 */
        uintptr_t va_e4a_resume;            /* TW: 0x0062849E */
        uintptr_t va_e4b_post_present;      /* TW: 0x0062850F */
        uintptr_t va_e4b_tail;              /* TW: 0x006285C6 */
        uintptr_t dat_dx9dev_ptr;           /* TW: 0x0075D6B0 GVG_KsgDX9DevicePtr_R70 */

        /* D3D9 Vtable/Shader/Lifecycle Hub (Phase 5A: d3d_hub.c) */
        uintptr_t va_hub_dev_created_call;  /* TW: 0x00625B1E call 0x629830 post-CreateDevice */
        uintptr_t fn_init_cached_states;    /* TW: 0x00629830 GG_KsgDX9Device_InitCachedStatesAfterCreate_R196 */
        uintptr_t va_hub_pre_reset_call;    /* TW: 0x006257F4 call 0x625500 pre-Reset */
        uintptr_t va_hub_dev_shutdown_call; /* TW: 0x00625465 call 0x625500 device shutdown */
        uintptr_t fn_release_dev_objs;      /* TW: 0x00625500 GG_KsgDX9Device_ReleaseDeviceObjects_R277 */
        uintptr_t va_hub_post_reset_epi;    /* TW: 0x0062630B 6B epilogue of RecreateDeviceAndResources */
        uintptr_t fn_rt_chain_release;      /* TW: 0x00423480 RG_RenderTargetChain_ReleaseSurfaces_R117 */

        /* 3-Mode Scene Pipeline Orchestrator (Phase 5A: d3d_scene_pipe.c) */
        uintptr_t va_pipe_draw_view_2p;     /* TW: 0x0040BCAC call 0x40B3C0 (2P) */
        uintptr_t va_pipe_draw_view_1p;     /* TW: 0x0040BF67 call 0x40B3C0 (1P) */
        uintptr_t fn_draw_player_view;      /* TW: 0x0040B3C0 RG_BattleFrame_DrawPlayerView_R112 */
        uintptr_t fn_stretch_rect;          /* TW: 0x006297D0 GG_KsgDX9Device_StretchRect_R70 */
        uintptr_t va_pipe_opaque_split;     /* TW: 0x0040B45B call 0x492080 (opaque/transparent split) */
        uintptr_t fn_draw_post_opaque;      /* TW: 0x00492080 RG_Scene_DrawPostOpaqueWaterAndFadePasses_S265 */
        uintptr_t va_pipe_pre_postfx_2p;    /* TW: 0x0040BC94 call 0x58FC30 (2P) */
        uintptr_t va_pipe_pre_postfx_1p;    /* TW: 0x0040BF4E call 0x58FC30 (1P) */
        uintptr_t fn_postfx_build_cam;      /* TW: 0x0058FC30 RG_PostFx_BuildPlayerCameraAttachment_R118 */

        /* Render-Target Scaling (Phase 5A: d3d_rt_scale.c) */
        uintptr_t va_rt_water_call;         /* TW: 0x004984A3 call 0x626F00 in CreateWaterReflectionRT_R203 */
        uintptr_t va_rt_weather_tex_call;   /* TW: 0x0058905E call 0x626F00 in EffectRT_Init320x180_R203 */
        uintptr_t va_rt_weather_ds_call;    /* TW: 0x00589091 call 0x626550 in EffectRT_Init320x180_R203 */
        uintptr_t fn_create_wrapped_tex;    /* TW: 0x00626F00 GG_KsgDX9Device_CreateWrappedTextureWithSurfaces_R191 */
        uintptr_t fn_create_raw_surf;       /* TW: 0x00626550 GG_KsgDX9Device_CreateRawSurface_R90 */
    } d3d;

    /* ---- Domain: ui (Resolution / 4K Overlay Fixes / Ultrawide HUD) ---- */
    struct {
        uintptr_t fn_tableset_get;        /* TW: 0x0060FC40 GG_KsgTableSet_Get_R17 */
        uintptr_t fn_get_width;           /* TW: 0x0060EF20 GG_KsgVideoMode_GetWidth_R117 */
        uintptr_t fn_get_height;          /* TW: 0x0060EF90 GG_KsgVideoMode_GetHeight_R117 */
        uintptr_t fn_get_match_height;    /* TW: 0x0060F000 GG_KsgVideoMode_GetMatchHeight_R117 */
        uintptr_t fn_build_mode_list;     /* TW: 0x00408190 GG_KsgGlobalState_BuildModeList_R169 */
        uintptr_t va_p1_scissor_w;        /* TW: 0x004087F4 */
        uintptr_t va_p1_scissor_w_after;  /* TW: 0x0040882E */
        uintptr_t va_p2_scissor_h;        /* TW: 0x00408837 */
        uintptr_t va_p2_scissor_h_after;  /* TW: 0x00408871 */
        uintptr_t fn_opt_cycle_mode;      /* TW: 0x005C5FD0 RG_Options_CycleVideoMode_R266 */
        uintptr_t fn_opt_toggle_win;      /* TW: 0x005C6470 RG_Options_ToggleWindowedFlag_S266 */
        uintptr_t va_opt_commit_cmp;      /* TW: 0x005D14FD RG_COptionRoutine_vf4_Tick_S250 */
        uintptr_t va_opt_commit_upd;      /* TW: 0x005D150C */
        uintptr_t va_opt_commit_no;       /* TW: 0x005D1519 */
        uintptr_t dat_mode_name_table;    /* TW: 0x00751944 off_751944[11] */

        /* Vanilla graphics settings lock (ui_game_gfx_lock.c) */
        uintptr_t fn_save_singleton_get;  /* TW: 0x00403300 RG_SaveSingleton_Get_R168 */
        uintptr_t fn_init_device_config;  /* TW: 0x0060EA40 RG_App_InitDeviceConfig */
        uintptr_t fn_save_read;           /* TW: 0x00611F20 RG_Save_Read_R220 */
        uintptr_t fn_opt_apply_msaa;      /* TW: 0x005C61E0 RG_Options_ApplyMultiSampleState_R266 */
        uintptr_t fn_opt_apply_tex_filter;/* TW: 0x005C6310 RG_Options_ApplyTextureFilter57_R189 */
        uintptr_t fn_opt_gfx_update_vis;  /* TW: 0x005C6870 RG_Options_UpdateRowVisibility_maybe */
        uintptr_t fn_opt_gfx_restore_all; /* TW: 0x005C7C00 RG_Options_RestoreAllStates_maybe */

        /* 4K 3D-projected 2D overlay fixes (F1-F6) */
        uintptr_t va_f1_notice_flag;      /* TW: 0x0055AEC8 */
        uintptr_t va_f2_edge_flag;        /* TW: 0x0056415C */
        uintptr_t fn_build_quad_anchor;   /* TW: 0x00566DE0 RG_CPrimSprt_BuildQuadAnchorScale_R183 */
        uintptr_t fn_emit_tex_quad;       /* TW: 0x006289F0 GG_KsgDX9Device_EmitTexturedQuad_R181 */
        uintptr_t fn_emit_screen_quad;    /* TW: 0x00628880 RG_CPrimQuad_EmitScreenQuad_R182 */
        uintptr_t fn_build_health_bar;    /* TW: 0x00563C40 RG_HudPanelD5E0_BuildHealthBar_R181 */
        uintptr_t fn_build_name_glyphs;   /* TW: 0x00563E60 RG_HudPanelD5E0_BuildNameGlyphs_R181 (0 on EN) */
        uintptr_t fn_build_name_en;       /* EN: 0x00563320 single-sprite left-aligned name (0 on TW) */
        uintptr_t fn_build_name_sprite;   /* EN: 0x005581A0 name_e.lzp sprite UV/rect builder (0 on TW) */
        uintptr_t dat_bar_colors;         /* TW: 0x00754FA0 RVG_HudHealthBarColorTable_R181 */
        uintptr_t dat_name_colors;        /* TW: 0x00754FAC RVG_HudUnitNameColorTable_R181 */
        uintptr_t dat_uitex_ctx_ptr;      /* TW: 0x0075D59C RVG_UiTextContextPtr_R193 */
        uintptr_t va_f6_pbox_rect;        /* TW: 0x00564613 RG_ProjectPlayerToScreenBox_R129 */
        uintptr_t va_f6_pbox_done;        /* TW: 0x00564686 */

        /* Ultrawide HUD / briefing / frontend (U1-U6) */
        uintptr_t va_u1_subobj_loop;      /* TW: 0x00553F50 RG_SubObjList_DrawAndFlush_R182 */
        uintptr_t va_u1_subobj_cont;      /* TW: 0x00553F55 */
        uintptr_t va_u1_subobj_skip;      /* TW: 0x00553F65 */
        uintptr_t fn_build_quad_full;     /* TW: 0x00566F10 RG_CPrimSprt_BuildQuadFullScale_R183 */
        uintptr_t fn_build_quad_corners;  /* TW: 0x00567040 RG_CPrimQuad_EmitCornersScaled_R183 */
        uintptr_t fn_emit_quad_scaled;    /* TW: 0x005498F0 RG_CPrim_EmitScreenQuadScaled_R183 */
        uintptr_t fn_scissor_draw;        /* TW: 0x005683F0 RG_CPrimScissor_Draw_S184 */
        uintptr_t fn_set_scissor_en;      /* TW: 0x00503240 GG_KsgDX9Device_SetScissorEnable_R76 */
        uintptr_t fn_set_scissor_rc;      /* TW: 0x004053F0 GG_KsgDX9Device_SetScissorRect_R182 */
        uintptr_t fn_project_camp_pt;     /* TW: 0x005F4C10 RG_BriefingMap_ProjectPoint_S184 */
        uintptr_t dat_cam_aspect;         /* TW: 0x007268C4 RVG_fCamAspect_R184 */
        uintptr_t dat_fe_scene_coord;     /* TW: 0x0075D4B0 RVG_FrontEndSceneCoordinatorPtr_R184 */
        uintptr_t dat_active_routine;     /* TW: 0x007816E8 GlobalState+0x30 */
        uintptr_t dat_briefing_mgr;       /* TW: 0x0075D64C RVG_BriefingManagerPtr_R184 */
        uintptr_t dat_stage_menu;         /* TW: 0x0075D628 RVG_StageMenuPtr_R185 */
        uintptr_t dat_loading_screen;     /* TW: 0x0075D614 RVG_LoadingScreenPtr_R185 */
        uintptr_t dat_movie_overlay;      /* TW: 0x0075D5EC RVG_MovieOverlayPtr_R185 */
        uintptr_t dat_modal_dialog;       /* TW: 0x0075D5A0 RVG_ModalDialogPtr_R184 */
        uintptr_t dat_key_guide;          /* TW: 0x0075D5A4 RVG_KeyGuideBarPtr_R184 */

        /* Battle HUD panel pointers */
        uintptr_t dat_hud_panel7a0;       /* TW: 0x0075D554 */
        uintptr_t dat_hud_center_banner;  /* TW: 0x0075D55C */
        uintptr_t dat_hud_panel200a;      /* TW: 0x0075D564 */
        uintptr_t dat_hud_morale;         /* TW: 0x0075D56C */
        uintptr_t dat_hud_timer_disp;     /* TW: 0x0075D578 */
        uintptr_t dat_hud_title_hint;     /* TW: 0x0075D588 */
        uintptr_t dat_hud_panel5e0;       /* TW: 0x0075D590 */
        uintptr_t dat_hud_panel244;       /* TW: 0x0075D594 */
        uintptr_t dat_hud_ko_count;       /* TW: 0x0075D5AC */
        uintptr_t dat_hud_minimap;        /* TW: 0x0075D5B8 */
        uintptr_t dat_hud_status;         /* TW: 0x0075D5D4 */
        uintptr_t dat_hud_combo;          /* TW: 0x0075D5DC */
        uintptr_t dat_hud_banner;         /* TW: 0x0075D5E4 */

        /* Frontend IRoutine vtables */
        uintptr_t vft_title;              /* TW: 0x00722668 */
        uintptr_t vft_camsel;             /* TW: 0x00722420 */
        uintptr_t vft_charasel;           /* TW: 0x00722460 */
        uintptr_t vft_snsel;              /* TW: 0x007225C8 */
        uintptr_t vft_narration;          /* TW: 0x0072253C */
        uintptr_t vft_gameover;           /* TW: 0x007224C0 */
        uintptr_t vft_camend;             /* TW: 0x00722400 */
        uintptr_t vft_saveload;           /* TW: 0x0072251C */
        uintptr_t vft_option;             /* TW: 0x00722830 */
        uintptr_t vft_result;             /* TW: 0x007229C4 */
        uintptr_t vft_coursesel;          /* TW: 0x00722480 */
        uintptr_t vft_camp;               /* TW: 0x00722920 */
        uintptr_t vft_dict;               /* TW: 0x007228D8 */
        uintptr_t vft_chalres;            /* TW: 0x00722440 */
        uintptr_t vft_staff;              /* TW: 0x00722628 */
        uintptr_t vft_displaybg;          /* TW: 0x007224A0 */
    } ui;

    /* ---- Domain: fixes (Engine bugfixes, BattleHeap 24MB, frame_loop, perf_engine) ---- */
    struct {
        uintptr_t va_main_tick_call;        /* TW: 0x0040CED0 */
        uintptr_t fn_apply_filter_mode;     /* TW: 0x00408B60 */

        /* Vanilla OOB / crash bugfixes (Phase 3A: fix_engine) */
        uintptr_t va_stage_init_oob;        /* TW: 0x004909FB RG_Stage_InitMain_R26 */
        uintptr_t fn_init_weather_flags;    /* TW: 0x00590C30 RG_BattleHeap_InitWeatherFlags_R98 */
        uintptr_t fn_grid_world_to_cell_xz; /* TW: 0x0043AD00 RG_StageGrid_WorldPosToCellXZ_R168 */
        uintptr_t fn_grid_div1000_to_cell;  /* TW: 0x0046A5E0 RG_StageGrid_Div1000ToCellXZ_R212 */
        uintptr_t fn_grid_from_world1000;   /* TW: 0x0042EE90 RG_StageGrid_FromWorld1000ToCellXZ_R212 */
        uintptr_t fn_grid_div250_to_cell;   /* TW: 0x0043AD70 RG_StageGrid_Div250ToCellXZ_S212 */
        uintptr_t fn_grid_div4000_to_cell;  /* TW: 0x005319F0 RG_StageGrid_Div4000ToCellXZ_S212 */
        uintptr_t fn_grid_from_world4000;   /* TW: 0x005367D0 RG_StageGrid_FromWorld4000ToCellXZ_R212 */
        uintptr_t va_init_base_slots20;     /* TW: 0x00429495 RG_StageCtx_InitBaseTable20_S212 */
        uintptr_t va_spawn_stage_row_cnt;   /* TW: 0x00522ED1 RG_Commander_SpawnStageRow_S240 */
        uintptr_t va_spawn_stage_row_epil;  /* TW: 0x0052312D RG_Commander_SpawnStageRow_S240 epilogue */
        uintptr_t fn_assign_unit_variants;  /* TW: 0x00428B40 RG_StageCtx_AssignOfficerWeaponVariants_R226 */
        uintptr_t fn_lookup_unit_variant;   /* TW: 0x0042AA30 RG_StageCtx_LookupUnitVariant_R145 */
        uintptr_t fn_collect_unique_ids;    /* TW: 0x0042AA60 */
        uintptr_t va_charlist27_var_lookup; /* TW: 0x0042AFC3 RG_LoadingScreen_BuildCharList27_R219 */
        uintptr_t va_area_seg4_limit;       /* TW: 0x00429E8D RG_StageCtx_LoadBattleScriptAndMapData_S311 */
        uintptr_t dat_lcg_rand_state;       /* TW: 0x0075BBE0 RVG_LcgRandState_R153 */

        /* M-T25: Water reflection pass fixes (RG_Scene_DrawWaterReflectionPass_S201) */
        uintptr_t dat_shmgr_ptr;            /* TW: 0x0075AE54 RVG_KsgCShaderStateManagerPtr_R22 */
        uintptr_t va_wtr_refl_clear1;       /* TW: 0x00497EBF call 0x626A30 */
        uintptr_t fn_wtr_push_rt_clear;     /* TW: 0x00626A30 GG_KsgDX9Device_PushRenderTargetAndClear_S203 */
        uintptr_t va_wtr_refl_water_y;      /* TW: 0x00497EEB movss xmm0, [esi+edi*4+27FC8h] */
        uintptr_t va_wtr_refl_clip_early;   /* TW: 0x004981CE early SetClipPlaneEnable */
        uintptr_t fn_wtr_set_clip_en;       /* TW: 0x0048F590 SetClipPlaneEnable_R203 */
        uintptr_t va_wtr_refl_draw_land;    /* TW: 0x00498344 call 0x498D10 */
        uintptr_t fn_wtr_draw_land;         /* TW: 0x00498D10 RG_Scene_SetLandscapeAltFlagF5AndDraw_R112 */
        uintptr_t va_wtr_refl_clear2;       /* TW: 0x0049842F call 0x4055C0 */
        uintptr_t fn_wtr_dx9_clear;         /* TW: 0x004055C0 GG_KsgDX9Device_Clear_R74 */

        /* BattleHeap 11.96 MB -> 24.00 MB pool expansion (RG_BattleHeap_AllocPool_R311) */
        uintptr_t va_bheap_pool_alloc;      /* TW: 0x00583ACB mov esi, 0BF6870h */
        uintptr_t va_bheap_pool_init;       /* TW: 0x00583B14 push 0BF6850h */

        /* B88: RG_SceneObj_BuildShadowCasterSlots_R101 null-renderable skip (Phase 5B) */
        uintptr_t va_slotb_skipnull_jz;     /* TW: 0x004963AE jz 0x4964A5 -> jz 0x49645F */
        uintptr_t va_slotb_skipnull_orig;   /* TW: 0x004964A5 abort epilogue */
        uintptr_t va_slotb_skipnull_next;   /* TW: 0x0049645F next-ref loop continuation */

        /* Guard Captain watchtower-spawn fix (RG_Cell_FindSpawnPosition_R317 + RG_Cmd_UnitSetupFromStageRow_S270) */
        uintptr_t fn_cell_find_spawn_pos;    /* TW: 0x00529050 RG_Cell_FindSpawnPosition_R317 */
        uintptr_t va_cmd_unit_setup_flag20;  /* TW: 0x00457CDC lea eax, [esi+ecx*8+0E0h] (7B) */
        uintptr_t va_cmd_unit_setup_skip20;  /* TW: 0x00457D58 post-flag20 resume */
        uintptr_t fn_attack_pos_check_b;     /* TW: 0x004638F0 RG_Attack_PosCheck_B_S317 */
        uintptr_t fn_attack_calc_gnd_height; /* TW: 0x00463870 RG_Attack_CalcGroundHeight */
        uintptr_t dat_stage_ctx_ptr;         /* TW: 0x0075D490 RVG_StageCtxPtrDirect_R130 */
        uintptr_t dat_global_grid_ptr;       /* TW: 0x0075D4A0 RVG_GlobalGridPtr_R153 */
        uintptr_t dat_scene_ptr;             /* TW: 0x0075D4C8 RVG_ScenePtr_R94 */

        /* Main Frame-Loop Dispatcher (Phase 4: frame_loop.c) */
        uintptr_t va_main_draw_call;        /* TW: 0x0040D220 RunFrameLoop+0x3C0 (7B DrawByMode) */
        uintptr_t va_main_present_call;     /* TW: 0x0040CF40 RunFrameLoop+0xE0  (5B call 0x687CA0) */
        uintptr_t fn_present_audio;         /* TW: 0x00687CA0 GG_KsgDX9Device_UpdateAudioAndPresent_S199 */
        uintptr_t va_main_set_submode_call; /* TW: 0x0040D229 RunFrameLoop+0x3C9 (5B call 0x40AC50) */
        uintptr_t fn_set_submode;           /* TW: 0x0040AC50 RG_CMainRoutine_SetSubMode_R126 */
        uintptr_t dat_video_rebuilt_flag;   /* TW: 0x0075D46D RVG_VideoModeRebuiltFlag_R196 (byte) */

        /* General Vanilla CPU/D3D9 Perf Engine (Phase 4: perf_engine.c) */
        uintptr_t va_affinity_patch;        /* TW: 0x0061397B RG_FrameTick_Update_R14+0xB (15B) */
        uintptr_t fn_lock_batch_buffers;    /* TW: 0x00625050 GG_KsgDX9Device_LockBatchBuffers_R134 */
        uintptr_t va_effect_vb_lock;        /* TW: 0x00630A77 RG_BattleHeap_SubmitEffectJob_R124+0x397 (10B) */
        uintptr_t va_vsync_patch;           /* TW: 0x00406039 GG_KsgGlobalState_ApplyVideoMode_R117+0x59 (3B) */
        uintptr_t fn_mat4_multiply;         /* TW: 0x004110D0 GG_Matrix4_Multiply_R95 */
        uintptr_t fn_mat4_transpose;        /* TW: 0x0048F130 GG_Matrix4_Transpose_R14 */
        uintptr_t fn_shadow_append_caster;  /* TW: 0x0066FDA0 RG_CLSPShadowMapper_AppendClippedCasterPoints_R85 */
        uintptr_t fn_shadow_project_bounds; /* TW: 0x0066F160 RG_CLSPShadowMapper_ProjectPointsToBounds_R23 */
        uintptr_t fn_vs_set_float_array;    /* TW: 0x00671390 GG_KsgDX9Device_SetFloatArray_R134 */
        uintptr_t fn_vs_set_vector_array;   /* TW: 0x00671420 GG_KsgDX9Device_SetVectorArray_R134 */
        uintptr_t fn_vs_set_matrix_array;   /* TW: 0x006714B0 GG_KsgDX9Device_SetMatrixArray_R134 */
        uintptr_t fn_ps_set_float_array;    /* TW: 0x006715A0 PS SetFloatArray */
        uintptr_t fn_ps_set_vector_array;   /* TW: 0x00671630 PS SetVectorArray */
        uintptr_t fn_ps_set_matrix_array;   /* TW: 0x006716F0 PS SetMatrixArray */
        uintptr_t dat_ksg_dx9_dev_ptr;      /* TW: 0x0075D6B0 GVG_KsgDX9DevicePtr_R70 */
        uintptr_t dat_async_io_ptr;         /* TW: 0x0075D448 RVG_AsyncIOStaticObjPtr_R134 */
    } fixes;

    /* ---- Domain: gfx (Stage Profile / Scene / Unit / Shadow / Render / Upscale) ---- */
    struct {
        uintptr_t fn_init_shadow_res;     /* TW: 0x0040EF00 RG_Scene_InitShadowResources_R22 */
        uintptr_t fn_stage_init_main;     /* TW: 0x004909C0 RG_Stage_InitMain_R26 */

        /* Shared Scene Globals (Phase 5A/5B) */
        uintptr_t dat_stage_map_id;       /* TW: 0x00776744 RVG_StageMapId_R147 */
        uintptr_t dat_stage_rt_state;     /* TW: 0x007680F0 RVG_StageRuntimeState_R98 (+0x10 = map_id) */
        uintptr_t dat_scene_ptr;          /* TW: 0x0075D4C8 RVG_ScenePtr_R94 */
        uintptr_t dat_copl_ptr;           /* TW: 0x0075D4A4 RVG_COplPtr_R107 */
        uintptr_t dat_landscape_ptr;      /* TW: 0x0075D524 RVG_LandscapePtr_R97 */
        uintptr_t dat_dist_zone;          /* TW: 0x0075D4B4 RVG_SceneObjDistanceZone_R2 */
        uintptr_t dat_action_mgr_ptr;     /* TW: 0x0075D51C RVG_CActionMgrPtr_R106 */
        uintptr_t dat_iface_act_mgr_ptr;  /* TW: 0x0075D530 RVG_CInterfaceActMgrPtr_R162 */

        /* Phase 5B: draw_dist.c (G2 AF16x / B20 / B22 / B24 / B29 / B61 / OQ#4 / B45 / B62) */
        uintptr_t va_g2_opt57;            /* TW: 0x005C63BE push 1 in ApplyTextureFilter57_R189 */
        uintptr_t va_g2_apply_vid;        /* TW: 0x0040622E push 1 in ApplyVideoMode_R117 */
        uintptr_t dat_g2_aniso_lut;       /* TW: 0x0070F2B0 GVG_KsgD3DAnisoLut_R78[8] */
        uintptr_t va_b20_grid_a;          /* TW: 0x0048A180 RG_Grid_ScanLargeListA_R102 */
        uintptr_t va_b20_grid_b;          /* TW: 0x0048A390 RG_Grid_ScanLargeListB_R102 */
        uintptr_t dat_f40000;             /* TW: 0x0071810C RVG_GridScanDepthCut_R11 */
        uintptr_t dat_finv40000;          /* TW: 0x007268C8 RVG_fInvFortyThousand_R167 */
        uintptr_t va_b22_obj_dist;        /* TW: 0x00490CBA RG_Stage_InitMain_R26 */
        uintptr_t va_b22_obj_inv;         /* TW: 0x00490CCA RG_Stage_InitMain_R26 */
        uintptr_t va_b24_grid_a;          /* TW: 0x00488247 RG_Grid_RebuildViewMasks_R15 */
        uintptr_t va_b24_grid_b;          /* TW: 0x00488260 RG_Grid_RebuildViewMasks_R15 */
        uintptr_t va_b24_grid_a2;         /* TW: 0x004882B9 RG_Grid_RebuildViewMasks_R15 */
        uintptr_t va_b61_ladder;          /* TW: 0x0049516B mov ebx, 6 -> 0 */
        uintptr_t va_oq4_call;            /* TW: 0x00494E23 call 0x495970 */
        uintptr_t fn_compute_dist_zone;   /* TW: 0x00495970 RG_SceneObj_ComputeDistanceZone_R2 */
        uintptr_t va_b45_zone_load;       /* TW: 0x00494E5E mov edi, [0x75D4B4] */
        uintptr_t va_b62_tree_store;      /* TW: 0x00490CFF movss [edi+2B51Ch], xmm0 */

        /* Phase 5B: near_grass.c (B73) */
        uintptr_t va_b73_near_jbe;        /* TW: 0x004952D2 jbe 0x495383 */
        uintptr_t va_b73_near_target;     /* TW: 0x00495383 target */

        /* Phase 5B: slot_pools.c (S0 PoolSwap + B80 + B81 + B82 + B83) */
        uintptr_t dat_pool_alloc_obj;     /* TW: 0x00776040 RVG_ResTableCtxPoolAllocator_R12 */
        uintptr_t vft_mem_allocator;      /* TW: 0x006E9B84 RVG_ksg2_CMemoryAllocator_vftable_6E9B84 */
        uintptr_t fn_stage_init_arrays;   /* TW: 0x004921F0 RG_StageCtx_InitArrays_R12 */
        uintptr_t va_b80_seh_handler;     /* TW: 0x006CBEEF SEH_4921F0 */
        uintptr_t va_b80_cfade;           /* TW: 0x00490CED mov [edi+2B568h], eax */
        uintptr_t va_b80_bcap;            /* TW: 0x004960E3 cmp eax, [ebp+2B54Ch] */
        uintptr_t va_b80_imm[8];          /* 5 cursor gates + 3 ctor/dtor counts */
        uintptr_t va_b80_disp[8];         /* 8 B-slot array disp32 sites */
        uintptr_t va_b80_pool[4];         /* 4 coordinator n_effect/recpool loads */
        uintptr_t va_b80_nslot[2];        /* 2 n_slot writers (split/single) */
        uintptr_t va_b80_arena[8];        /* 4 single (also B29) + 4 split matrix arena sites */
        uintptr_t va_b80_cdisp[6];        /* 6 C-slot array disp32 sites */
        uintptr_t va_b80_cimm[4];         /* 4 C-slot gate/count sites */
        uintptr_t va_b80_cshift[3];       /* 3 C-slot bank shift sites */
        uintptr_t va_b80_cstat[2];        /* 2 C-slot static cap writers */

        uintptr_t va_b81_l3_cap;          /* TW: 0x00670AAF mov [ecx+5BCh], edx */
        uintptr_t va_b81_l3_ptr;          /* TW: 0x00670AEA mov [ecx+5B4h], esi */
        uintptr_t va_b81_l2[13];          /* 13 object-ref table sites (last = 0x496230 entry) */
        uintptr_t va_b81_cap554;          /* TW: 0x00490CF3 mov [edi+2B554h], eax */
        uintptr_t va_b81_cap550;          /* TW: 0x00490CF9 mov [edi+2B550h], eax */
        uintptr_t va_b81_cap558[2];       /* TW: 0x00490B9E / 0x00490C82 */
        uintptr_t va_b81_mdl[4];          /* TW: 0x0048E62C / 65A / 68E / 6C6 */
        uintptr_t va_b81_rowclamp;        /* TW: 0x0048D70F BindIndexStep11_R96 */

        uintptr_t fn_vec_ctor;            /* TW: 0x006AD0F8 R__6ad0f8 */
        uintptr_t fn_vec_dtor;            /* TW: 0x006AD095 R__6ad095 */
        uintptr_t fn_cloth_ctor;          /* TW: 0x00503F00 RG_KsgClothModelObject_ctor_R172 */
        uintptr_t fn_cloth_dtor;          /* TW: 0x00503F60 RG_ksg2_CClothModelObject_dtor_R32 */
        uintptr_t fn_model_ctor;          /* TW: 0x005016C0 RG_KsgModelObject_ctor_R172 */
        uintptr_t fn_model_dtor;          /* TW: 0x00501720 RG_ksg2_CModelObject_dtor_embedded_R32 */
        uintptr_t vft_cloth_model_obj;    /* TW: 0x0071FF00 RVG_ksg2_CClothModelObject_vftable_71FF00_R172 */
        uintptr_t vft_model_obj;          /* TW: 0x006F5F34 RVG_ksg2_CModelObject_vftable_6F5F34_R172 */
        uintptr_t va_b82_fix[26];         /* 16 scan + 10 reset windows */
        uintptr_t va_b82_imm[6];          /* 6 coordinator dependency immediates */
        uintptr_t va_b82_rel[8];          /* 8 vector ctor/dtor call sites */

        uintptr_t fn_actwpn_release_id;   /* TW: 0x004FECD0 RG_CActWeapon_ReleaseSlotById_R33 */
        uintptr_t fn_actwpn_ctor;         /* TW: 0x004F98C0 RG_CActWeapon_ctor_R150 */
        uintptr_t va_b83_call[10];        /* 10 call-type sites */
        uintptr_t va_b83_jmp[5];          /* 5 jmp-type sites */
        uintptr_t va_b83_fix[5];          /* 5 immediate bound sites */
        uintptr_t va_b83_mot_loop;        /* TW: 0x004FEBF3 AllocFixedSlot loop head */
        uintptr_t va_b83_get_loop;        /* TW: 0x004FECF2 ReleaseSlotById loop head */

        /* Phase 5B: terrain_tex.c (B90) */
        uintptr_t va_b90_alt_pass1;       /* TW: 0x004AF810 movzx edx, [ebx+0F5h] */
        uintptr_t va_b90_alt_pass2;       /* TW: 0x004AFCE2 movzx eax, [ebx+0F5h] */
        uintptr_t va_b90_land_base;       /* TW: 0x004987B6 mov [75D524], eax */
        uintptr_t va_b90_land_mesh;       /* TW: 0x004987FD mov [ebx+esi*4+28254h], eax */
        uintptr_t va_b90_dev_cap;         /* TW: 0x004AACC0 GG_KsgModelPartSet_Build_R8 */
        uintptr_t va_b90_stream;          /* TW: 0x004AC1AC UpdateCellChunkStreaming_R7 */
        uintptr_t va_b90_stream_done;     /* TW: 0x004AC98F epilogue */
        uintptr_t dat_cell_size_250;      /* TW: 0x00724D00 RVG_dCellSize250_R112 */
        uintptr_t fn_load_chunk_a;        /* TW: 0x004A3510 RG_PrimSet_LoadChunkA_R9 */
        uintptr_t fn_create_idx_stream;   /* TW: 0x00627E50 GG_KsgDX9Device_CreateIndexStream_R10 */
        uintptr_t va_b90_slot_tbl[6];     /* 6 stream/count slot-table derefs */
        uintptr_t va_b90_slot_cmp[6];     /* 6 cmp eax, 18h */
        uintptr_t va_b90_slot_br[7];      /* 7 ja/jl branches */

        /* Phase 5B: tree_billboard.c (B97) */
        uintptr_t fn_submit_entry_prims;  /* TW: 0x00665500 RG_PrimSet_SubmitEntryPrimSets_R80 */

        /* Phase 5D: atmo_fog.c (atmospheric fog & sky plane override) */
        uintptr_t fn_vf8_apply_impl;      /* TW: 0x00677380 GG_KsgCShader_vf8_ApplyImpl_R88 */
        uintptr_t fn_compute_scat;        /* TW: 0x00679630 GG_KsgCShaderStateManager_ComputeScattering_R96 */
        uintptr_t fn_skyplane_draw;       /* TW: 0x005491B0 RG_CSkyPlane_Draw_R119 */
        uintptr_t va_fog_vf8_cloth;       /* TW: 0x0048EC1D call fn_vf8_apply_impl in ApplyPrimSetDrawState_S190 */
        uintptr_t va_fog_vf8_apply;       /* TW: 0x0066DBA7 call fn_vf8_apply_impl in KsgCShader_vf8_Apply_R88 */
        uintptr_t va_fog_vf8_params;      /* TW: 0x00679DA8 call fn_vf8_apply_impl in KsgCDX9Shader_ApplyParams_R122 */
        uintptr_t va_fog_compute_scat;    /* TW: 0x00679E14 call fn_compute_scat in FlushDirtyConsts_R97 */
        uintptr_t vft_skyplane_draw;      /* TW: 0x0072075C vtable slot -> fn_skyplane_draw */

        /* Phase 5D: shadow_unit_pool.c (unit shadow list expansion + shared bind-element pool) */
        uintptr_t fn_crt_memset;          /* TW: 0x006AFA20 R_memset */
        uintptr_t vft_vis_list50;         /* TW: 0x0071FF5C RVG_ksg2_CVisibleList50_vftable */
        uintptr_t va_shunit_pool_alloc;   /* TW: 0x00504F02 push 0xB044 in CActionMgr_InitSceneResources_R21 */
        uintptr_t va_shunit_pool_cap;     /* TW: 0x00504F25 mov [esi+24h], 0x2C11 */
        uintptr_t va_shunit_allocrows;    /* TW: 0x00504E62 push 7Dh; push eax; add esi, ... */
        uintptr_t va_shunit_allocrows_edi;/* TW: 0x00504E6B mov edi, 0xFA */
        uintptr_t va_shunit_list_read;    /* TW: 0x00505922 mov eax, [ebp+0F9E24h] */
        uintptr_t va_shunit_list_base;    /* TW: 0x00505928 add ebp, 0F9E24h */
        uintptr_t va_shunit_clear_call;   /* TW: 0x00505539 call R_memset (List50 clear) */
        uintptr_t va_shunit_append;       /* TW: 0x00508CC0 RG_Unit_AppendVisibleList50_R12 */
        uintptr_t va_shunit_vis;          /* TW: 0x005081A0 RG_Unit_UpdateVisibilityEntry_R20 */

        /* Phase 5D: shadow_coverage.c (shadow distance, fade & cascade frustum bounds) */
        uintptr_t va_shcov_far;           /* TW: 0x0040EF1F movss xmm0, [0x7180AC] */
        uintptr_t va_shcov_expand;        /* TW: 0x0040EF2C movss xmm0, [0x717E8C] */
        uintptr_t va_shcov_fade_start;    /* TW: 0x00490220 movss xmm0, [0x724DF0] */
        uintptr_t va_shcov_fade_end;      /* TW: 0x00490230 movss xmm0, [0x7180AC] */
        uintptr_t va_shcov_ref_dist[3];   /* TW: 0x004953A4, 0x004953E7, 0x00495F34 */
        uintptr_t va_shcov_oplw_dist[2];  /* TW: 0x004970F3, 0x004971CB */
        uintptr_t va_shcov_clamp_vf4;     /* TW: 0x00670DDD fld qword [0x726378] */
        uintptr_t va_shcov_clamp_vf3;     /* TW: 0x0067020D fld qword [0x726378] */
        uintptr_t va_shcov_pre_vf4;       /* TW: 0x004103FF pre-vf4 shadow bounds hook */

        /* Phase 5D: shadow_edge.c (stage HQ shadow force, alpha floor & edge culling rescue) */
        uintptr_t dat_stage_env_ptr;      /* TW: 0x0075D4CC RVG_StageEnvPtr */
        uintptr_t dat_stage_hq_flag_23;   /* TW: 0x0074FB90 stock 23-stage HQ shadow table */
        uintptr_t va_shedge_init_mgr_call;/* TW: 0x00490D2C call fn_stage_init_managers */
        uintptr_t fn_stage_init_managers; /* TW: 0x00492700 RG_Stage_InitManagers */
        uintptr_t va_shedge_g2_grid;      /* TW: 0x0048A075 ja va_shedge_g2_grid_drop */
        uintptr_t va_shedge_g2_grid_drop; /* TW: 0x0048A14E grid gate2 drop target */
        uintptr_t va_shedge_g2_lrga;      /* TW: 0x0048A285 ja va_shedge_g2_lrga_drop */
        uintptr_t va_shedge_g2_lrga_drop; /* TW: 0x0048A35F lrga gate2 drop target */
        uintptr_t va_shedge_classify_call;/* TW: 0x00494DB8 call fn_sceneobj_classify_vis */
        uintptr_t fn_sceneobj_classify_vis;/* TW: 0x00495030 RG_SceneObj_ClassifyVisibility */
        uintptr_t fn_scene_append_obj_ref;/* TW: 0x00496230 RG_Scene_AppendObjRef */
        uintptr_t va_shedge_visall_call;  /* TW: 0x004EAEF4 call fn_cact_update_view_vis_all */
        uintptr_t fn_cact_update_view_vis_all;/* TW: 0x004EA410 RG_CAct_UpdateViewVisAll */
        uintptr_t va_shedge_unit_vis_gate;/* TW: 0x004EA320 unit visibility gate hook */
        uintptr_t va_shedge_fade_slot_call;/* TW: 0x00506299 call fn_cloth_update_coord_slot */
        uintptr_t fn_cloth_update_coord_slot;/* TW: 0x00502340 RG_Cloth_UpdateCoordSlot */
        uintptr_t fn_coord_emit_bind_elem;/* TW: 0x00502F50 RG_Coord_EmitBindElem */

        /* Phase 5D: shadow_item.c (item / pickup shadow distance & list expansion) */
        uintptr_t vft_vis_list20;         /* TW: 0x0071FF64 RVG_ksg2_CVisibleList20_vftable */
        uintptr_t va_shitem_act_entry;    /* TW: 0x005072C0 RG_ItemShadow_ActUpdate entry */
        uintptr_t va_shitem_gate1;        /* TW: 0x0050733F item gate1 check */
        uintptr_t va_shitem_gate1_eff;    /* TW: 0x00507349 item gate1 pass target */
        uintptr_t va_shitem_gate2;        /* TW: 0x005074D0 item gate2 check */
        uintptr_t va_shitem_gate2_ins;    /* TW: 0x005074DF item gate2 insert20 target */
        uintptr_t va_shitem_gate2_eff;    /* TW: 0x005074EF item gate2 effect target */
        uintptr_t va_shitem_act_skip;     /* TW: 0x005074FF item skip target */
        uintptr_t va_shitem_alloc_entry;  /* TW: 0x00507510 RG_ItemShadow_Alloc entry */
        uintptr_t va_shitem_insert20;     /* TW: 0x00508D00 RG_Item_AppendVisibleList20 */
        uintptr_t va_shitem_clear20;      /* TW: 0x00505549 call R_memset (List20 clear) */
        uintptr_t va_shitem_list_read;    /* TW: 0x00505A60 mov eax, [ecx+0F9EF4h] */
        uintptr_t va_shitem_list_base;    /* TW: 0x00505A66 add ecx, 0F9EF4h */
        uintptr_t va_shitem_sn_alloc;     /* TW: 0x00504EC0 scene-node alloc push 14h; push 28h; push 80h */

        /* Phase 5E: shadow_cascade.c (shadow map size, dual cascade, LNDB fog, P2.3 PCSS) */
        uintptr_t va_shcas_map_size[4];   /* TW: 0x0040F0A8, 0x0040F0AD, 0x0040F0D9, 0x0040F0DE */
        uintptr_t va_shcas_late_alloc_call;/* TW: 0x0040F11E call RG_AsyncIO_EnsureStaticAndReleaseSem_R282 */
        uintptr_t fn_asyncio_release_sem; /* TW: 0x00402BD0 RG_AsyncIO_EnsureStaticAndReleaseSem_R282 */
        uintptr_t fn_dx9_surface_ctor;    /* TW: 0x006265B0 GG_KsgDX9Surface_ctor_R90 */
        uintptr_t fn_shadow_mapper_vf2;   /* TW: 0x00674440 RG_ksg2_CLSPShadowMapper_vf2_R76 */
        uintptr_t vft_stage_coord;        /* TW: 0x0071E948 CAlphaRefSceneCoordinatorStage vtable */

        /* Phase 5F-1: depth_intz.c (INTZ depth infra, soft particles, lens flare occlusion, DOF) */
        uintptr_t dat_ksg_fmt_to_d3d;     /* TW: 0x0070F374 GVG_KsgFormatToD3DFormat_R78[19] */
        uintptr_t dat_rt_chain_ptr;       /* TW: 0x0075D48C RVG_RenderTargetChainPtr_R117 */
        uintptr_t fn_ps_ctor;             /* TW: 0x00626D20 GG_KsgDX9PixelShader_ctor_R96 */
        uintptr_t fn_tex_lock_rect;       /* TW: 0x0062B3A0 GG_KsgDX9Texture_LockLevelRect_R197 */
        uintptr_t fn_postfx_set_params;   /* TW: 0x00683260 GG_KsgPostFx_Shader_SetParams_maybe */
        uintptr_t fn_dof_pass_make_blur;  /* TW: 0x00681AB0 RG_ksg2_CDX9PostEffectDOF_PassMakeBlur_R113 */
        uintptr_t fn_postfx_build_cam_lut;/* TW: 0x00681CD0 RG_PostFx_BuildCameraTextureLut_R124 */
        uintptr_t va_depth_rt_create;     /* TW: 0x004233C6 RG_RenderTargetChain_CreateSurfaces_R117 */
        uintptr_t va_depth_rt_done;       /* TW: 0x00423459 RG_RenderTargetChain_CreateSurfaces_R117 epilogue */
        uintptr_t va_depth_eff_rt_ps;     /* TW: 0x00589008 call fn_ps_ctor in EffectRT_Init320x180_R203 */
        uintptr_t va_depth_sp_on;         /* TW: 0x005839C5 push 1 -> push 3 softparticle mode */
        uintptr_t va_depth_sp_off;        /* TW: 0x005839BC mov edx, [ecx+14h] -> xor edx, edx; nop */
        uintptr_t va_depth_lf_ps_ctor;    /* TW: 0x005483B1 call fn_ps_ctor in RG_LensFlare_InitResources_R76 */
        uintptr_t va_depth_lf_skip_occ;   /* TW: 0x00548863 jz +0Dh -> jmp +0Dh in RG_CLensFlare_Draw_R116 */
        uintptr_t va_dof_merge_ps_r;      /* TW: 0x0068238C setz dl -> mov dl, 1; nop */
        uintptr_t dat_dof_dot_vec0;       /* TW: 0x006E9C60 RVG_aDofDepthDotVector_R113 */
        uintptr_t dat_dof_dot_vec1;       /* TW: 0x006E9C70 RVG_aDofDepthDotVectorAlt_R113 */
        uintptr_t dat_dof_cutoff;         /* TW: 0x006E9C50 RVG_fDofCutoff_R114 */
        uintptr_t va_dof_build_lut_jmp;   /* TW: 0x0067FEB3 jmp fn_postfx_build_cam_lut */
        uintptr_t va_dof_fld_cutoff[4];   /* TW: 0x00681A08, 0x00681AC6, 0x00681C0A, 0x00681EF3 */
        uintptr_t va_dof_downscale_call;  /* TW: 0x00681A7E call fn_postfx_set_params in PassDownScale4x4 */
        uintptr_t va_dof_blur_step;       /* TW: 0x00681B35 mov ecx, [edx+13Ch] in PassMakeBlur */
        uintptr_t va_dof_rc_blur_call;    /* TW: 0x006821FF call fn_dof_pass_make_blur in RenderChain */
        uintptr_t va_dof_camcut_cmp;      /* TW: 0x0041AFA8 cmp eax, [esi+0E4h] in RG_CamCut_DispatchPrep */
        uintptr_t va_dof_pt_filt1;        /* TW: 0x00682189 and cx, 0F011h in RenderChain */
        uintptr_t va_dof_pt_filt2;        /* TW: 0x0068218E or cx, 11h in RenderChain */

        /* Phase 5F-2: aa_msaa.c (Hardware 2x/4x/8x MSAA, ATOC, Z-Replay) */
        uintptr_t dat_msaa_type_slot;     /* TW: 0x0070F318 MultiSampleTypeBySlot[2] */
        uintptr_t va_msaa_sw_jnz1;        /* TW: 0x0040609A jnz +0x129 in ApplyVideoMode_R117 */
        uintptr_t va_msaa_sw_jnz2;        /* TW: 0x004060A3 jnz +0x120 in ApplyVideoMode_R117 */
        uintptr_t va_msaa_sw_push4;       /* TW: 0x004060B6 push 4 in ApplyVideoMode_R117 */
        uintptr_t va_msaa_sw_mov4;        /* TW: 0x004060C2 mov dword ptr [ebp+64h], 4 in ApplyVideoMode */
        uintptr_t va_msaa_lensflare_call; /* TW: 0x004921CE call fn_draw_lensflare */
        uintptr_t fn_draw_lensflare;      /* TW: 0x00499810 RG_Scene_EndStateSet2_DrawLensFlare_R118 */
        uintptr_t va_msaa_effects_call;   /* TW: 0x0040B4BB call fn_draw_effect_passes */
        uintptr_t fn_draw_effect_passes;  /* TW: 0x00585150 RG_BattleFrame_DrawEffectPasses_S186 */
        uintptr_t va_msaa_setup_rt_call;  /* TW: 0x006268F7 call fn_apply_color_write in SetupRenderTargets */
        uintptr_t fn_apply_color_write;   /* TW: 0x00626770 GG_KsgDX9Device_ApplyColorWriteState_R77 */
        uintptr_t fn_flush_prim_batch;    /* TW: 0x00629430 GG_KsgDX9Device_FlushPrimitiveBatch_R77 */

        /* Phase 5I: velocity_m1.c & dlss_client.c (DLSS/DLAA + M1 Dynamic Velocity) */
        uintptr_t va_m1_coord3_call;      /* TW: 0x0040B428 call fn_m1_coord3 in DrawPlayerView_R112 */
        uintptr_t fn_m1_coord3;           /* TW: 0x00506420 RG_Scene_DrawPlayerCoordinators3_R118 */
        uintptr_t va_m1_coord1_call;      /* TW: 0x0040B48F call fn_m1_coord1 in DrawPlayerView_R112 */
        uintptr_t fn_m1_coord1;           /* TW: 0x005064B0 RG_Scene_DrawPlayerCoordinator1_R118 */
        uintptr_t fn_prim_apply_cloth;    /* TW: 0x00509A60 RG_PrimSet_ApplyEntryCloth_R80 */
        uintptr_t fn_prim_apply_norm;     /* TW: 0x0048EC90 RG_PrimSet_ApplyEntry_R80 */
        uintptr_t va_dlss_flare_quad_call;/* TW: 0x00548C5F call fn_emit_quad_from_rect in CLensFlare_Draw_R116 */
        uintptr_t fn_emit_quad_from_rect; /* TW: 0x00628740 GG_KsgDX9Device_EmitQuadFromRect_R206 */
        uintptr_t va_dlss_endscene_call;  /* TW: 0x0040C285 call fn_dx9_endscene in BattleFrame_Render_R117 */
        uintptr_t fn_dx9_endscene;        /* TW: 0x006283E0 GG_KsgDX9Device_EndScene_R77 */
    } gfx;

    /* ---- Domain: unit (Phase 5C: unit_cap, unit_lod_perf, unit_visibility) ---- */
    struct {
        /* Shared unit/battle global pointers */
        uintptr_t dat_stage_ctx_ptr;      /* TW: 0x0075D490 RVG_StageCtxPtrDirect_R130 */
        uintptr_t dat_pbr_ptr;            /* TW: 0x0075D494 RVG_PlayerBattleRecordTablePtr_R214 */
        uintptr_t dat_bs_ptr;             /* TW: 0x0075D498 RVG_BattleSingletonPtr_R125 */
        uintptr_t dat_actmgr_ptr;         /* TW: 0x0075D51C RVG_CActionMgrPtr_R106 */
        uintptr_t dat_ifacemgr_ptr;       /* TW: 0x0075D530 RVG_CInterfaceActMgrPtr_R162 */
        uintptr_t dat_stage_rt_ptr;       /* TW: 0x0075D53C RVG_StageRuntimePtr_R109 */
        uintptr_t dat_campdata_ptr;       /* TW: 0x0075D544 RVG_CampDataPtr_R163 */
        uintptr_t dat_bh_ptr;             /* TW: 0x0075D5F4 RVG_BattleHeapGlobalPtr_R116 */

        /* unit_cap.c: helpers & lifecycle/inline hooks */
        uintptr_t fn_queue_push;          /* TW: 0x004271B0 RG_Queue_ResetStateAndPushFree_R38 */
        uintptr_t fn_init_actrec;         /* TW: 0x00574B90 RG_BattleHeap_InitActionRecordSubobject_R58 */
        uintptr_t va_uc_stagectx_ctor;    /* TW: 0x00427830 RG_StageCtx_Ctor_R160 */
        uintptr_t va_uc_stagectx_dtor;    /* TW: 0x00427A40 RG_StageCtx_Dtor_R160 */
        uintptr_t va_uc_initbuf_post;     /* TW: 0x00427824 InitFreeIdBuffers epilogue */
        uintptr_t va_uc_midsave_load;     /* TW: 0x0042A678 MidSave load post-loop */
        uintptr_t va_uc_midsave_load_ret; /* TW: 0x0042A67E */
        uintptr_t va_uc_midsave_rowsave;  /* TW: 0x0042E870 MidSave row save */
        uintptr_t va_uc_midsave_pbrsave;  /* TW: 0x00430D10 MidSave PBR save */
        uintptr_t va_uc_actcont_ctor;     /* TW: 0x004E4800 CActContainer_Battle_ctor */
        uintptr_t va_uc_actcont_dtor;     /* TW: 0x004E49B0 CActContainer_dtor */
        uintptr_t va_uc_actcont_soft;     /* TW: 0x004E4B30 CActList_ResetAllSlotsSoft */
        uintptr_t va_uc_actcont_hard;     /* TW: 0x004E4C90 CActList_ResetAllSlotsHard */
        uintptr_t va_uc_bs_ctor;          /* TW: 0x0045E9C0 BattleSingleton_ctor */
        uintptr_t va_uc_bs_dtor;          /* TW: 0x0045EB60 BattleSingleton_dtor */
        uintptr_t va_uc_campdata_init;    /* TW: 0x0052FD60 CampData_InitListsAndWriteRetireBase */
        uintptr_t va_uc_bh_init;          /* TW: 0x00405B30 BattleHeap_InitGlobal */
        uintptr_t va_uc_p4_reset_all;     /* TW: 0x004749F0 P4 ResetAll prologue */
        uintptr_t va_uc_p4_reset_relnk;   /* TW: 0x00474AB0 P4 ResetAndRelink prologue */
        uintptr_t va_uc_p4_relink_hook;   /* TW: 0x00474B23 P4 RelinkUnitBucket hook */
        uintptr_t va_uc_p4_relink_ret;    /* TW: 0x00474B2E */
        uintptr_t va_uc_p6_ins[3];        /* TW: 0x004FE0C4 / 0x004FE45C / 0x004FE9D2 */
        uintptr_t va_uc_p6_rem;           /* TW: 0x004FFFE0 P6 RemoveAct600 */
        uintptr_t va_uc_minimap_guard;    /* TW: 0x0056122E MiniMap 300-dot guard */
        uintptr_t va_uc_minimap_ret_off;  /* TW: 0x00561236 officer path */
        uintptr_t va_uc_minimap_ret_mob;  /* TW: 0x00561251 soldier path */
        uintptr_t va_uc_minimap_ret_skip; /* TW: 0x00561309 drop/skip path */
        uintptr_t va_uc_guard_2p_setz;    /* TW: 0x005302B5 setz->setle 2P guard */
        uintptr_t va_uc_comp_coord0_eff;  /* TW: 0x00504DD3 */
        uintptr_t va_uc_comp_coord0_slt;  /* TW: 0x00504DDF */
        uintptr_t va_uc_comp_coord2_eff;  /* TW: 0x00504E2F */
        uintptr_t va_uc_comp_coord2_slt;  /* TW: 0x00504E3B */
        uintptr_t va_uc_comp_matbank;     /* TW: 0x00504F34 */
        uintptr_t va_uc_comp_matbank_ret; /* TW: 0x00504F92 */
        uintptr_t va_uc_comp_model_225;   /* TW: 0x00504F92 */
        uintptr_t va_uc_comp_model_675;   /* TW: 0x00504FE3 */
        uintptr_t va_uc_comp_model_450;   /* TW: 0x00505008 */
        uintptr_t va_uc_comp_release;     /* TW: 0x00505100 RG_CActionMgrComposite_ReleaseRenderBuffers_R172 */
        uintptr_t va_uc_stagectx_scratch; /* TW: 0x00409A9A StageCtx+0x6BBB8 scratch alloc */
        uintptr_t va_uc_p9_qtree_ecx;     /* TW: 0x004D9AD8 P9 QuadTree alloc (ECX) */
        uintptr_t va_uc_p9_qtree_ecx_ret; /* TW: 0x004D9AF4 */
        uintptr_t va_uc_p9_qtree_eax;     /* TW: 0x004D9DAB P9 QuadTree alloc (EAX) */
        uintptr_t va_uc_p9_qtree_eax_ret; /* TW: 0x004D9DC7 */
        uintptr_t va_uc_p10a_clear;       /* TW: 0x0052008B P10A Melee Clear */
        uintptr_t va_uc_p10a_clear_ret;   /* TW: 0x0052009E */
        uintptr_t va_uc_p10a_test;        /* TW: 0x0051C6C6 P10A Melee TestBit */
        uintptr_t va_uc_p10a_test_ret;    /* TW: 0x0051C702 */
        uintptr_t va_uc_p10a_set1;        /* TW: 0x0051D1CC P10A Melee SetBit1 */
        uintptr_t va_uc_p10a_set1_ret;    /* TW: 0x0051D1DF */
        uintptr_t va_uc_p10a_set2;        /* TW: 0x0051D1F3 P10A Melee SetBit2 */
        uintptr_t va_uc_p10a_set2_ret;    /* TW: 0x0051D215 */
        uintptr_t va_uc_p10b_init;        /* TW: 0x004FA790 P10B Bullet Init */
        uintptr_t va_uc_p10b_test;        /* TW: 0x004FBBA5 P10B Bullet TestBit */
        uintptr_t va_uc_p10b_test_ret;    /* TW: 0x004FBBB1 */
        uintptr_t va_uc_p10b_set;         /* TW: 0x004FBF0C P10B Bullet SetBit */
        uintptr_t va_uc_p10b_set_ret;     /* TW: 0x004FBF19 */
        uintptr_t va_uc_skip_p4_cap[3];   /* TW: 0x0047491F / 0x004749BA / 0x006C8D25 */
        uintptr_t va_uc_skip_p3_reloc[2]; /* TW: 0x004749FB / 0x00474ABC */
        uintptr_t va_uc_p4_unlink_p4;     /* TW: 0x00475C68 */
        uintptr_t va_uc_p4_unlink_p0;     /* TW: 0x00475C6F */
        uintptr_t va_uc_skip_human_cap[4];/* TW: 0x0042739C / 0x004275AD / 0x0042A670 / 0x0042EA03 */

        /* unit_lod_perf.c: B1 + Smart ULOD + Shadow LOD + SSE2 Cubic + 4-Thread Worker Balance */
        uintptr_t fn_unit_calc_vis_lvl;   /* TW: 0x00508A60 B1 / Smart Unit LOD */
        uintptr_t fn_unit_calc_sh_lod;    /* TW: 0x00508B70 Smart Shadow LOD */
        uintptr_t fn_sample_cubic_ch;     /* TW: 0x0066B280 Cubic Channel Sampler */
        uintptr_t fn_comp_build_cmd;      /* TW: 0x00505A90 BuildWorkerCmd pre-hook */
        uintptr_t va_wk_nosleep;          /* TW: 0x00688DE9 Worker Sleep(0) removal */

        /* unit_visibility.c: G12 + B84 (NO G14) */
        uintptr_t va_g12_density_load;    /* TW: 0x00508E1F G12 density counter load */
        uintptr_t va_b84_gate_a;          /* TW: 0x004EA001 comiss xmm0, ds:dat_f10000 */
        uintptr_t va_b84_gate_b;          /* TW: 0x004D70E7 comiss xmm0, ds:dat_f10000 */
        uintptr_t dat_f10000;             /* TW: 0x007180DC float 10000.0 */
        uintptr_t va_b84_keyprobe;        /* TW: 0x0052DDFB call R_ftol2_sse + add eax, edi */
        uintptr_t va_b84_baseimm;         /* TW: 0x0052FE26 add edx, 4E20h */
        uintptr_t va_b84_retire;          /* TW: 0x0052FC70 RG_CampData_RetireFarUnits_R37 */
        uintptr_t va_b84_offbias;         /* TW: 0x0052DB39 sub ebx, 3E8h in SortOffset_R38 */
        uintptr_t va_b84_scan;            /* TW: 0x005305E0 RG_CampData_ScanNearbyRows_R138 */
        uintptr_t fn_b84_getworldpos4;    /* TW: 0x004313D0 RG_SubOfficerEntry_GetWorldPos4_R168 */
        uintptr_t fn_b84_row_getstate;    /* TW: 0x0052D960 StageRow_GetState */
        uintptr_t fn_b84_sortoffset;      /* TW: 0x0052DAC0 RG_CampData_SortOffset_R38 */
        uintptr_t fn_b84_sortkey;         /* TW: 0x0052DCF0 RG_CampData_RetireSortKey_R38 */
        uintptr_t fn_b84_retireslot;      /* TW: 0x0052F700 RG_SubOfficer_RetireSlot_R38 */
        uintptr_t fn_b84_spawn_entry;     /* TW: 0x00530240 RG_CampUnit_SpawnOrRetireEntry_R138 */
        uintptr_t fn_act_human_vt30;      /* TW: 0x004D2C10 CActHuman vtable[30] identity check */
    } unit;

    /* ---- Domain: fps (Frame pacer, interpolation & shadow rate decoupling) ---- */
    struct {
        uintptr_t fn_frametick_update;    /* TW: 0x00613970 RG_FrameTick_Update_R14 */
        uintptr_t va_frametick_call;      /* TW: 0x0040CEE7 RunFrameLoop+0x87 (5B call 0x613970) */
        uintptr_t va_input_update_call;   /* TW: 0x0040D1F1 RunFrameLoop+0x391 (5B call 0x618190) */
        uintptr_t fn_input_update_all;    /* TW: 0x00618190 RG_Input_UpdateAllPlayerStates_R126 */
        uintptr_t dat_frame_timing;       /* TW: 0x00756060 RVG_FrameTiming_R14 */
        uintptr_t dat_cfg_video_timebase; /* TW: 0x007B5B70 RVG_CfgVideo_TimeBase_R125 */
        uintptr_t dat_stage_rt_ptr;       /* TW: 0x0075D53C RVG_StageRuntimePtr_R109 */
        uintptr_t dat_movie_ctx_ptr;      /* TW: 0x0075D69C RVG_MovieDecoderCtxPtr_R253 */

        /* Camera, HUD Projection & Frustum Culling Padding (fps_interp_cam.c) */
        uintptr_t fn_cam_commit;          /* TW: 0x00664980 RG_ksg2_CCamera_Commit_R188 */
        uintptr_t fn_mat4_inverse;        /* TW: 0x00411640 GG_Matrix4_Inverse_R129 */
        uintptr_t fn_update_per_player;   /* TW: 0x0054C570 RG_PlayerView_UpdatePerPlayer_R126 */
        uintptr_t va_frustum_build_1;     /* TW: 0x0040B36F call 0x4843E0 */
        uintptr_t va_frustum_build_2;     /* TW: 0x004884FD call 0x4843E0 */
        uintptr_t va_frustum_build_3;     /* TW: 0x004888A9 call 0x4843E0 */
        uintptr_t fn_build_frustum_planes;/* TW: 0x004843E0 GG_Matrix4_BuildFrustumPlanes_R11 */
        uintptr_t va_frustum_battle_call; /* TW: 0x004E9B65 call 0x4EAB80 */
        uintptr_t fn_battle_update_frustum;/* TW: 0x004EAB80 RG_BattleSim_UpdateViewFrustum_R106 */
        uintptr_t dat_view_ctx_ptr;       /* TW: 0x0075D474 RVG_CViewContextPtr_R126 */
        uintptr_t dat_scene_ptr;          /* TW: 0x0075D4C8 RVG_ScenePtr_R94 */

        /* Unit Bone/Skin Matrix & Cloth Interpolation (fps_interp_unit.c) */
        uintptr_t dat_action_mgr_ptr;     /* TW: 0x0075D51C RVG_CActionMgrPtr_R106 */
        uintptr_t vft_cloth_object;       /* TW: 0x006E843C CClothObject vtable */

        /* Env Time, PostFX, BattleHeap FX, Ribbons, Weather, StageDyn & CustomPT (fps_interp_fx.c) */
        uintptr_t va_fade_timer30_call;   /* TW: 0x00590200 call 0x590390 */
        uintptr_t fn_fade_timer30;        /* TW: 0x00590390 RG_PostFx_UpdateBloomFlashTimer30_R137 */
        uintptr_t va_fbblur_comp_call;    /* TW: 0x005902FF call 0x6808A0 */
        uintptr_t fn_fbblur_comp;         /* TW: 0x006808A0 RG_ksg2_CPostEffectFeedBackBlur_Composite_S203 */
        uintptr_t va_fx_slot_update_call; /* TW: 0x00584D47 call 0x584D60 */
        uintptr_t fn_fx_slot_update;      /* TW: 0x00584D60 RG_BattleHeap_UpdateEffectSlots_R129 */
        uintptr_t va_fx_dt_disp32;        /* TW: 0x00584EE8 mulss xmm0, ds:0x724A88 disp32 operand */
        uintptr_t dat_inv60_float;        /* TW: 0x00724A88 RVG_fInv60_R172 */
        uintptr_t va_fx_build_1p_call;    /* TW: 0x0040B25E call 0x584F60 */
        uintptr_t va_fx_build_2p_call;    /* TW: 0x0040B290 call 0x584F60 */
        uintptr_t fn_fx_build_dl;         /* TW: 0x00584F60 RG_BattleHeap_BuildEffectDisplayList_R136 */
        uintptr_t va_fx_render_dl_call;   /* TW: 0x005852B1 call 0x62CFE0 */
        uintptr_t fn_fx_render_dl;        /* TW: 0x0062CFE0 RG_EffectDisplayList_RenderDispatch_R136 */
        uintptr_t va_ribbon_1p_call;      /* TW: 0x0040B26A call 0x58BBD0 */
        uintptr_t va_ribbon_2p_call;      /* TW: 0x0040B29C call 0x58BBD0 */
        uintptr_t fn_ribbon_update35;     /* TW: 0x0058BBD0 RG_BattleHeap_Update35SubObjects_R136 */
        uintptr_t fn_ribbon_transform;    /* TW: 0x0058A170 RG_BattleHeap_TransformSubEntries_R136 */
        uintptr_t fn_ribbon_bezier;       /* TW: 0x0058A1D0 RG_BattleHeap_UpdateBezierSubObject_R129 */
        uintptr_t va_custompt_1p_call;    /* TW: 0x0040B278 call 0x5826E0 */
        uintptr_t va_custompt_2p_call;    /* TW: 0x0040B2AA call 0x5826E0 */
        uintptr_t fn_custompt_build;      /* TW: 0x005826E0 RG_CustomParticle_BuildQuads_R136 */
        uintptr_t va_scene_slots_disp32;  /* TW: 0x00496D7C RG_RegisterPieces_SubmitRenderSlots_S237+0x30C */
        uintptr_t dat_shmgr_ptr;          /* TW: 0x0075AE54 RVG_KsgCShaderStateManagerPtr_R22 */
        uintptr_t dat_dx9_sys_ptr;        /* TW: 0x0075AF2C GVG_KsgDX9SystemPtr_R134 */
        uintptr_t dat_subobj_tbl_ptr;     /* TW: 0x0075D478 RVG_SubObjectTablePtr_R116 */
        uintptr_t dat_subobj_alt_ptr;     /* TW: 0x0075D47C RVG_SubObjectTableAltPtr_R88 */
        uintptr_t dat_stage_ctx_ptr;      /* TW: 0x0075D490 RVG_StageCtxPtrDirect_R130 */
        uintptr_t dat_battle_heap_ptr;    /* TW: 0x0075D5F4 RVG_BattleHeapGlobalPtr_R116 */

        /* Split-Rate Shadow Decoupling (fps_shadow_rate.c) */
        uintptr_t va_shadow_pass_1p_call; /* TW: 0x0040BF0F call 0x40B2C0 */
        uintptr_t va_shadow_pass_2p_call; /* TW: 0x0040BC45 call 0x40B2C0 */
        uintptr_t fn_draw_shadow_pass;    /* TW: 0x0040B2C0 RG_BattleFrame_DrawShadowPass_R92 */
        uintptr_t vft_lsp_shadow_mapper;  /* TW: 0x006E87E8 CLSPShadowMapper vtable */
        uintptr_t vft_shadow_mapper;      /* TW: 0x006E8858 CShadowMapper vtable */
        uintptr_t vft_shadow_coord_normal;/* TW: 0x0071FF44 CSceneCoordinatorShadowNormal vtable */
        uintptr_t vft_shadow_coord_cloth; /* TW: 0x0071FF50 CSceneCoordinatorShadowCloth vtable */
    } fps;

    /* ---- Domain: video (H.265/MP4 Movie Pipeline & Exact-FPS Pacer) ---- */
    struct {
        uintptr_t fn_movie_release_if;    /* TW: 0x00624040 GG_KsgMedia_ReleaseInterfaces_R216 */
        uintptr_t fn_movie_alloc_impl;    /* TW: 0x00624170 RG_CSimpleMovie_AllocImpl_S253 */
        uintptr_t fn_movie_poll_events;   /* TW: 0x00624560 RG_CSimpleMovie_PollEvents_R253 */
        uintptr_t fn_movie_get_frame_idx; /* TW: 0x006245F0 RG_CSimpleMovie_GetFrameIndex_R253 */
        uintptr_t fn_movie_set_volume;    /* TW: 0x006246A0 RG_CSimpleMovie_SetVolume_R253 */
        uintptr_t fn_movie_draw_texture;  /* TW: 0x00624820 RG_CSimpleMovie_DrawTexture_R253 */
        uintptr_t fn_movie_present;       /* TW: 0x00624A70 RG_CSimpleMovie_Present_R253 */
        uintptr_t va_iroutine_movie_sleep;/* TW: 0x0040D498 call ds:Sleep in RG_IRoutine_RunFrame_R14 */
        uintptr_t dat_movie_ctx_ptr;      /* TW: 0x0075D69C RVG_MovieDecoderCtxPtr_R253 */
    } video;

    /* ---- Domain: audio (WASAPI Mixer, BGM, Voice, KslSeDriver HAL) ---- */
    struct {
        /* Volume & Manager Globals */
        uintptr_t dat_tableset_ptr;       /* TW: 0x0075D660 GVG_KsgTableSetPtr_R189 */
        uintptr_t dat_audio_master_cap;   /* TW: 0x007266A8 RVG_AudioSliderScale_R251 (double 0.78/1.00) */
        uintptr_t dat_audio_bgm_base;     /* TW: 0x00724A78 RVG_BgmDefaultGain_R251 (float 0.563/0.398) */
        uintptr_t dat_battle_snd_mgr_ptr; /* TW: 0x0075D600 RVG_CBattleSoundManagerPtr_R162 */
        uintptr_t dat_bgm_mgr_ptr;        /* TW: 0x0075D604 RVG_CBGMManagerPtr_R158 */
        uintptr_t dat_se_mgr_ptr;         /* TW: 0x0075D608 RVG_CSEManagerPtr_R162 */
        uintptr_t dat_voice_mgr_ptr;      /* TW: 0x0075D610 RVG_CVoiceManagerPtr_R169 */
        uintptr_t dat_se_bank_range_tbl;  /* TW: 0x007138D0 RVG_SEBankRangeTable_R251 */
        uintptr_t dat_sound_dev_tbl;      /* TW: 0x0075B0D0 RVG_SoundDeviceTable_R169 */
        uintptr_t dat_linkdata_arch_ptr;  /* TW: 0x0075D444 RVG_LinkDataArchivePtr_R166 */
        uintptr_t va_bgm_path_push_imm;   /* TW: 0x0059C74E imm32 ptr inside 0x59C74D push */

        /* BGM Manager & KslStrDriver Hooks */
        uintptr_t fn_audio_apply_bus_gain;/* TW: 0x0059C2C0 RG_Audio_ApplyBusGainMultipliers_S253 */
        uintptr_t fn_bgm_load_link;       /* TW: 0x0059C6B0 RG_CBGMManager_LoadLink_R158 */
        uintptr_t fn_bgm_release;         /* TW: 0x0059C820 RG_CBGMManager_Release_R158 */
        uintptr_t fn_bgm_tick;            /* TW: 0x0059C890 RG_CBGMManager_Tick_R158 */
        uintptr_t fn_bgm_stop;            /* TW: 0x0059CC00 RG_CBGMManager_StopAndReset_R158 */
        uintptr_t fn_bgm_wait_idle;       /* TW: 0x0059CC80 RG_CBGMManager_WaitIdle_R158 */
        uintptr_t fn_bgm_suspend;         /* TW: 0x0059CD20 RG_CBGMManager_SuspendForMovie_S255 */
        uintptr_t fn_bgm_resume;          /* TW: 0x0059CE10 RG_CBGMManager_ResumeFromMovie_R255 */
        uintptr_t fn_bgm_pause_spooler;   /* TW: 0x0059CE90 RG_CBGMManager_PauseSpoolerForFileIO_S255 */
        uintptr_t fn_bgm_str_set_mvol;    /* TW: 0x00622DD0 GG_KslStrDriver_SetMasterVolume_R251 */
        uintptr_t fn_bgm_str_get_status;  /* TW: 0x006230D0 GG_KslStrDriver_GetStatusFlags_R255 */

        /* Voice Manager & KslImsPlayer Hooks */
        uintptr_t fn_voice_load_bank;     /* TW: 0x0059F890 RG_CVoiceManager_LoadBank_S251 */
        uintptr_t fn_voice_release_bank;  /* TW: 0x0059FB50 RG_CVoiceManager_ReleaseBank_R257 */
        uintptr_t fn_voice_update_slots;  /* TW: 0x0059FC00 RG_CVoiceManager_UpdateSlots_S257 */
        uintptr_t fn_voice_stop_slot;     /* TW: 0x0059FF90 RG_CVoiceManager_StopSlot_S257 */
        uintptr_t fn_voice_stop_all;      /* TW: 0x0059FFF0 RG_CVoiceManager_StopAll_S257 */
        uintptr_t fn_voice_set_mvol;      /* TW: 0x005A0060 RG_CVoiceManager_SetMasterVolume_R253 */
        uintptr_t fn_voice_cancel_async;  /* TW: 0x005A0110 RG_CVoiceManager_CancelAsyncSlot_S257 */
        uintptr_t fn_voice_submit_stream; /* TW: 0x005A0320 RG_CVoiceManager_SubmitVoiceStream_S257 */
        uintptr_t fn_voice_play_2d;       /* TW: 0x005A0490 RG_CVoiceManager_PlayVoice2D_S257 */
        uintptr_t fn_voice_play_3d;       /* TW: 0x005A04F0 RG_CVoiceManager_PlayVoice3D_S257 */
        uintptr_t fn_voice_ims_get_status;/* TW: 0x0061CB60 GG_KslImsPlayer_GetSlotStatus_S257 */

        /* SE Driver HAL & KslSeManagerCore Hooks */
        uintptr_t fn_se_drv_release;      /* TW: 0x0061D290 GG_KslSeDriver_ReleaseBuffers_R258 */
        uintptr_t fn_se_drv_commit_flush; /* TW: 0x0061D940 GG_KslSeDriver_CommitAndFlush_S258 */
        uintptr_t fn_se_drv_stop_bank;    /* TW: 0x0061DB60 GG_KslSeDriver_StopBankVoices_S258 */
        uintptr_t fn_se_mgr_release_voice;/* TW: 0x00620410 GG_KslSeManagerCore_ReleaseVoice_R258 */
        uintptr_t fn_se_mgr_update_params;/* TW: 0x006204A0 GG_KslSeManagerCore_CommitVoiceParams_S258 */
        uintptr_t fn_se_mgr_update_states;/* TW: 0x00620530 GG_KslSeManagerCore_UpdateVoiceStates_R258 */

        /* Combat Mix & Extended SE Router (Phase 3A: audio_combat_mix) */
        uintptr_t dat_snd_mgr_ptr;        /* TW: 0x0075D60C CSoundManager* (+0x04..+0x0C listener pos) */
        uintptr_t dat_se_action_tbl;      /* TW: 0x00713498 RVG_SEActionEventTable_R251 (245 x u32) */
        uintptr_t va_load_bank_hdr_call;  /* TW: 0x0059D7EA call R_LinkData_GetEntryWithInit_S191 */
        uintptr_t va_load_bank_dat_call;  /* TW: 0x0059D856 call R_LinkData_GetEntryWithInit_S191 */
        uintptr_t va_emit_hit_call;       /* TW: 0x0050E00F call 0x00576C10 (PlayActorHitSE) */
        uintptr_t fn_play_actor_hit_se;   /* TW: 0x00576C10 RG_BattleSound_PlayActorHitSE_S251 */
        uintptr_t fn_play_hit_se;         /* TW: 0x0059A980 RG_CBattleSoundManager_PlayHitSE_S251 */
        uintptr_t va_act_rand_vol_chk;    /* TW: 0x0059A83E PlaySEActionById rand-vol check */
        uintptr_t va_act_rand_vol_do;     /* TW: 0x0059A846 */
        uintptr_t va_act_rand_vol_skip;   /* TW: 0x0059A89A */
        uintptr_t va_hit_rand_vol_chk;    /* TW: 0x0059A9BA PlayHitSE rand-vol check */
        uintptr_t va_hit_rand_vol_do;     /* TW: 0x0059A9C2 */
        uintptr_t va_hit_rand_vol_skip;   /* TW: 0x0059AA16 */
        uintptr_t va_lin_to_mb_pos_cap;   /* TW: 0x00618E39 GG_KslDSound_LinearToMillibel_S312 */
        uintptr_t fn_se_play_2d;          /* TW: 0x0059D240 RG_CSEManager_PlaySE_R167 */
        uintptr_t fn_se_play_3d;          /* TW: 0x0059D440 RG_CSEManager_PlaySE3D_R312 */
        uintptr_t fn_se_get_3d_dist;      /* TW: 0x0059DC70 RG_CSEManager_Get3DDistanceLimits_R311 */
        uintptr_t fn_se_resolve_slot;     /* TW: 0x0059DB40 RG_CSEManager_ResolveSeIdToPortSlot_R311 */
        uintptr_t va_se_3d_track_jge1;    /* TW: 0x0059C1BC Update3DSeTrackSlots */
        uintptr_t va_se_3d_track_jge2;    /* TW: 0x0059C273 Alloc3DSeTrackSlot */
        uintptr_t va_se_act_cap1;         /* TW: 0x00575B34 */
        uintptr_t va_se_act_cap2;         /* TW: 0x0059A811 */
        uintptr_t va_se_act_tbl2;         /* TW: 0x0059A81E */
        uintptr_t va_se_act_cap3;         /* TW: 0x0059F2D0 */
        uintptr_t va_se_act_tbl3;         /* TW: 0x0059F2DD */
        uintptr_t va_se_act_cap4;         /* TW: 0x0059F32F */
        uintptr_t va_se_act_tbl4;         /* TW: 0x0059F336 */
        uintptr_t va_se_act_cap5;         /* TW: 0x0059F3D2 */
        uintptr_t va_se_act_tbl5;         /* TW: 0x0059F3DA */
    } audio;

    /* ---- Domain: moveset (SP Movesets, 18 HD Weapons, VFX & Weapon Cards) ---- */
    struct {
        uintptr_t fn_map_wpn_model;       /* TW: 0x004EFAB0 W-H1 RG_CModelDataMgr_MapWeaponModelLinkId_R172 */
        uintptr_t fn_map_wpn_tex;         /* TW: 0x004EFB20 W-H2 RG_CModelDataMgr_MapWeaponTexLinkId_R172 */
        uintptr_t va_volley_spread_cmp;   /* TW: 0x0051FB12 W-H3 Yueying bladebow volley fan-spread */
        uintptr_t va_actdata_heel_20;     /* TW: 0x004E2B9C W-H4 Zhang He heel bonus check (actdata) */
        uintptr_t va_actdata_heel_40;     /* TW: 0x004E2BB0 W-H4 Yueying heel bonus check (actdata) */
        uintptr_t va_actwpn_heel_20;      /* TW: 0x004ED8BE W-H4 Zhang He heel bonus check (actwpn) */
        uintptr_t va_actwpn_heel_40;      /* TW: 0x004ED8D2 W-H4 Yueying heel bonus check (actwpn) */
        uintptr_t dat_char_ref_height;    /* TW: 0x007572C0 W-H4 RVG_CharRefHeightTable72_R172 */
        uintptr_t dat_motion_base_char;   /* TW: 0x00757748 W-H4 RVG_MotionBaseCharIndex65_R172 */
        uintptr_t va_wlview_remap_site;   /* TW: 0x00422F57 W-H5 CameraMgr_GetWlviewCamera inline call */
        uintptr_t dat_wpn_name_tbl;       /* TW: 0x00751528 W-H6 RVG_WeaponNameStringTable (.data) */
        uintptr_t va_notify_model_call;   /* TW: 0x00500EC4 W-H9 RG_CModelDataMgr_NotifyModelEntries_R80 call */
        uintptr_t va_load_chara_ui_p1;    /* TW: 0x00572E7E W-H7 1P charaXX_t.lzp load call */
        uintptr_t va_load_chara_ui_p2;    /* TW: 0x00572EC6 W-H7 2P charaXX_t.lzp load call */
        uintptr_t va_camp_wpn_uv_add;     /* TW: 0x005E8C6B W-H8 add ebx, 0x007101B0 */
        uintptr_t dat_camp_wpn_uv_tbl;    /* TW: 0x007101B0 W-H8 RVG_CampWeaponCardUvTable_R244 */
        uintptr_t va_yy_volley_cnt_cmp;   /* TW: 0x0051E3CC W-H3b Yueying Renbu-3 volley count=2 fix */
        uintptr_t va_w11_hook;            /* TW: 0x005203FA W-H11 Ling Tong multi-bone hitbox */
        uintptr_t va_w11_resume;          /* TW: 0x00520400 */
        uintptr_t va_w11_skip;            /* TW: 0x00520286 */
        uintptr_t va_w12_hook;            /* TW: 0x00520578 W-H12 Ling Tong setup hitbox params */
        uintptr_t va_w12_resume;          /* TW: 0x0052057D */
        uintptr_t va_w12_skip;            /* TW: 0x00520598 */
        uintptr_t va_w13_hook;            /* TW: 0x0051FF72 W-H13 Ling Tong resolve attack source bone */
        uintptr_t va_w14_hook;            /* TW: 0x00502A39 W-H14 Ling Tong cache bone matrices */
        uintptr_t fn_w14_get_bone_mat;    /* TW: 0x005013B0 */
        uintptr_t va_w14_resume;          /* TW: 0x00502A41 */
        uintptr_t va_w14_skip;            /* TW: 0x00502A56 */
        uintptr_t va_w15_hook;            /* TW: 0x0051D775 W-H15 Ling Tong melee prop damage */
        uintptr_t va_w15_resume;          /* TW: 0x0051D77A */
        uintptr_t va_w15_normal;          /* TW: 0x0051D7D8 */
        uintptr_t va_w15_done;            /* TW: 0x0051D8DB */
        uintptr_t va_w16_hook;            /* TW: 0x0051C9DE W-H16 Ling Tong melee hit */
        uintptr_t va_w16_resume;          /* TW: 0x0051C9E3 */
        uintptr_t va_w16_normal;          /* TW: 0x0051CA45 */
        uintptr_t va_w16_done;            /* TW: 0x0051CB67 */
        uintptr_t va_w17_hook;            /* TW: 0x0058C544 W-H17 Ling Tong weapon trail ribbon */
        uintptr_t va_w17_resume;          /* TW: 0x0058C549 */
        uintptr_t va_w17_normal;          /* TW: 0x0058C5A1 */
        uintptr_t va_w17_done;            /* TW: 0x0058C6BB */
        uintptr_t va_w18_hook;            /* TW: 0x004E2732 W-H18 SyncWeaponAnimsOnActionChange */
        uintptr_t va_w18_resume;          /* TW: 0x004E273E */
        uintptr_t va_w19_hook;            /* TW: 0x0050C412 W-H19 Yueying Bullet 42 grapple whitelist */
        uintptr_t va_w19_resume;          /* TW: 0x0050C41C */
        uintptr_t va_w19_skip;            /* TW: 0x0050C4E6 */
        uintptr_t va_w20_hook;            /* TW: 0x0051E4F8 W-H20 Yueying elemental bolt remap */
        uintptr_t fn_w20_get_elem;        /* TW: 0x004E3D30 RG_CAct_vf50_GetAttackElement_R147 */
        uintptr_t fn_w20_get_bullet;      /* TW: 0x004FB7C0 */
        uintptr_t va_w20_resume;          /* TW: 0x0051E501 */
        uintptr_t va_w21_aux_eff;         /* TW: 0x004FC589 W-H21 effg1e slot 106 Yueying lightning */
    } moveset;

    /* ---- Domain: map (35-Map HD Expansion, Sky/Fog, MiniMap, Water Profile) ---- */
    struct {
        /* Data globals & stock tables */
        uintptr_t dat_map_gimmick_ptr;    /* TW: 0x0075D490 (alias of fixes.dat_stage_ctx_ptr / scenario.dat_stage_ctx_ptr) */
        uintptr_t dat_fervr_ptr;          /* TW: 0x0075D4AC (FERVR water-profile context pointer) */
        uintptr_t dat_oplw_flag_23;       /* TW: 0x0074FB48 */
        uintptr_t dat_far_flag_23;        /* TW: 0x0074FB60 */
        uintptr_t dat_qual_flag_23;       /* TW: 0x0074FB78 */
        uintptr_t dat_hq_flag_23;         /* TW: 0x0074FB90 */
        uintptr_t dat_dist_mode_23;       /* TW: 0x0074FBA8 */
        uintptr_t dat_sky_group_10;       /* TW: 0x0074F148 */
        uintptr_t dat_shadow_alpha_23;    /* TW: 0x00717C48 */
        uintptr_t dat_brief_map_sz_23;    /* TW: 0x00755C38 */
        uintptr_t dat_castle_gate_pos;    /* TW: 0x007183C0 */
        uintptr_t dat_castle_gate_rects;  /* TW: 0x00718700 */
        uintptr_t dat_mm_layout_23;       /* TW: 0x00754BA8 */
        uintptr_t dat_mm_uv_stock;        /* TW: 0x00716070 */
        uintptr_t dat_mm_off_stock;       /* TW: 0x00766668 */
        uintptr_t fn_base_spawn_unit;     /* TW: 0x00524960 */

        /* M-T2 (7 sites), M-T3 (6 sites), M-T5 (2 sites), M-T6 (1), M-T7 (3) */
        uintptr_t va_mt2_sites[7];
        uintptr_t va_mt3_sky_fn;          /* TW: 0x0049C2F0 */
        uintptr_t va_mt3_cmp10;           /* TW: 0x0049B87A */
        uintptr_t va_mt3_refs[4];         /* 409578, 4095D1, 49B885, 49C3EA */
        uintptr_t va_mt5_weather_slot;    /* TW: 0x0059938D */
        uintptr_t va_mt5_weather_ret;     /* TW: 0x005993A0 */
        uintptr_t va_mt5_weather_ok;      /* TW: 0x00599397 */
        uintptr_t va_mt5_weather_oob;     /* TW: 0x005993A6 */
        uintptr_t va_mt5_footstep;        /* TW: 0x005928E0 */
        uintptr_t va_mt5_footstep_ret;    /* TW: 0x00592A3A */
        uintptr_t va_mt5_footstep_next;   /* TW: 0x005928E9 */
        uintptr_t va_mt5_footstep_ok;     /* TW: 0x00592A43 */
        uintptr_t va_mt5_footstep_ret0;   /* TW: 0x00592D43 */
        uintptr_t va_mt6_shadow_alpha;    /* TW: 0x004F45F6 */
        uintptr_t va_mt7_gimmick_load;    /* TW: 0x005411F0 */
        uintptr_t va_mt7_gimmick_exec1;   /* TW: 0x005412B4 */
        uintptr_t va_mt7_gimmick_exec2;   /* TW: 0x0054140C */

        /* M-H14 MiniMap (16 relocs + 1 inline) */
        uintptr_t va_mh14_relocs[16];
        uintptr_t va_mh14_mmid;           /* TW: 0x00561CFC */

        /* M-H2..M-H13 & M-H15 inline sites (34) + 3 gates/branches */
        uintptr_t va_mh_inline[34];
        uintptr_t va_mh13_gate2;          /* TW: 0x0048CFB1 */
        uintptr_t va_mh13_gate2_ok;       /* TW: 0x0048CFB6 */
        uintptr_t va_mh13_gate2_skip;     /* TW: 0x0048CFEF */
        uintptr_t va_mh13_s25_ships;      /* TW: 0x0048BF6E */
        uintptr_t va_mh13_s25_ok;         /* TW: 0x0048BF77 */
        uintptr_t va_mh13_s25_skip;       /* TW: 0x0048CA59 */
        uintptr_t va_mh13_s25_ship_ok;    /* TW: 0x0048C5A2 */
        uintptr_t va_mh15_snd_gate;       /* TW: 0x0059AFCB */

        /* M-T8 (2), M-T9 (2), M-T10 (1+3), M-T19 (7), M-T13 (2), M-H16 (1), ForceMap (2) */
        uintptr_t va_mt8_brief_w;         /* TW: 0x005F4B30 */
        uintptr_t va_mt8_brief_h;         /* TW: 0x005F4B3D */
        uintptr_t va_mt9_sun_az;          /* TW: 0x0054A1E2 */
        uintptr_t va_mt9_sun_el;          /* TW: 0x0054A366 */
        uintptr_t va_mt10_var_water;      /* TW: 0x00485392 */
        uintptr_t va_mt10_water_hit;      /* TW: 0x004853BA */
        uintptr_t va_mt10_water_miss;     /* TW: 0x00485397 */
        uintptr_t va_mt10_water_flat;     /* TW: 0x004853A6 */
        uintptr_t va_mt19_sites[7];
        uintptr_t va_mt13_vd_lim;         /* TW: 0x00420904 */
        uintptr_t va_mt13_vd_fade;        /* TW: 0x00420B90 */
        uintptr_t va_mh16_base_spawn;     /* TW: 0x005271C8 */
        uintptr_t va_forcemap_call;       /* TW: 0x00409F63 */
        uintptr_t va_forcemap_spawn;      /* TW: 0x0042A3CF */
    } map;

    /* ---- Domain: musou (23-Slot Musou Mode, 7-Char 3D Ring, Narration & Voices) ---- */
    struct {
        uintptr_t fn_char_get_faction4;   /* TW: 0x00423520 */
        uintptr_t fn_camsel_init_slot;    /* TW: 0x005A1120 */
        uintptr_t fn_camsel_layout_card;  /* TW: 0x005A4E20 */
        uintptr_t fn_musou_prog_init;     /* TW: 0x0060F0E0 */
        uintptr_t fn_coord_xform_apply;   /* TW: 0x00567810 */
        uintptr_t fn_face_icon_set_uv;    /* TW: 0x00571D20 */
        uintptr_t dat_camsel_subobj_ptr;  /* TW: 0x0075D58C */
        uintptr_t dat_musou_nameplate_uv; /* TW: 0x00714620 */
        uintptr_t dat_stsel_portrait_uv;  /* TW: 0x00713060 */
        uintptr_t dat_stend_card_uv;      /* TW: 0x00713358 */
        uintptr_t dat_old_unlock_tbl;     /* TW: 0x0070FCA0 */

        /* Group A: State Machine & Table Relocations */
        uintptr_t va_prog_init_sent;      /* TW: 0x0060F0E2 */
        uintptr_t va_run_camp_sent;       /* TW: 0x004043C5 */
        uintptr_t va_setup_battle_cid;    /* TW: 0x00404267 */
        uintptr_t fn_init_musou_start;    /* TW: 0x004042D0 */
        uintptr_t va_scen_tbl_sites[10];  /* 9 base + 1 (+1) */
        uintptr_t va_movie_tbl_sites[10]; /* intro/pb/pr1/pr2/end + 0xC0->0xFF */
        uintptr_t va_mask_tbl_0;          /* TW: 0x0043279D */
        uintptr_t va_mask_tbl_2;          /* TW: 0x004327A5 */

        /* Group B: CCamSelRoutine 3D Ring & Portraits */
        uintptr_t fn_camsel_build_tbl;    /* TW: 0x005A42F0 */
        uintptr_t va_camsel_hi1;          /* TW: 0x005A4630 */
        uintptr_t va_camsel_hi2;          /* TW: 0x005A463B */
        uintptr_t va_camsel_umi;          /* TW: 0x005A4964 */
        uintptr_t fn_camsel_layout_ring;  /* TW: 0x005A5060 */
        uintptr_t fn_camsel_submit_ring;  /* TW: 0x005A5930 */
        uintptr_t va_camsel_desc_clr;     /* TW: 0x005A5AFC */
        uintptr_t va_camsel_uv_sites[7];  /* anchors, p70x2, p60, np x3 */

        /* Group C: CNarrationRoutine */
        uintptr_t va_narr_cast_sites[3];  /* 5AF465, 5B0F1F, 5B109B */
        uintptr_t va_narr_map_x;          /* TW: 0x005AFC27 */
        uintptr_t va_narr_map_y;          /* TW: 0x005AFC43 */
        uintptr_t va_narr_voice;          /* TW: 0x005AF562 */
        uintptr_t va_narr_tag_call;       /* TW: 0x005B0843 */

        /* Group D: CCamEnd & CMusouSaveLoad */
        uintptr_t va_stend_uv1;           /* TW: 0x005A3796 */
        uintptr_t va_stend_uv2;           /* TW: 0x005A37A0 */
        uintptr_t va_saveload_cnt1;       /* TW: 0x005AD7A0 */
        uintptr_t va_saveload_cnt2;       /* TW: 0x005AE321 */
        uintptr_t va_saveload_face_call;  /* TW: 0x005AE3AD */

        /* Group E: Unlock & Clear Integration */
        uintptr_t fn_count_clr_fac;       /* TW: 0x0060FFA0 */
        uintptr_t fn_has_any_clr;         /* TW: 0x0060FFE0 */
        uintptr_t va_check_unlocks_clr;   /* TW: 0x0042C6E5 */
        uintptr_t va_commit_next_stage;   /* TW: 0x0042CF3B */
        uintptr_t va_commit_musou_clr;    /* TW: 0x0042CF4F */
        uintptr_t va_coption_any_clr;     /* TW: 0x005C80E0 */
        uintptr_t va_coption_any_cmp;     /* TW: 0x005C80F9 */
    } musou;

    /* ---- Domain: gallery (Movie <256, 253 Subtitles, 410 Gallery, 43 BGM Test) ---- */
    struct {
        uintptr_t dat_gallery_order_41;   /* TW: 0x00719014 */
        uintptr_t dat_movie_title_192;    /* TW: 0x00750CB8 */
        uintptr_t dat_movie_thumb_uv_170; /* TW: 0x00710960 */
        uintptr_t dat_bgm_scen_40;        /* TW: 0x00750AD8 */
        uintptr_t dat_bgm_label_40;       /* TW: 0x00750B78 */

        uintptr_t va_movie_gates[6];      /* 5B3316, 5E5ECA, 5E6282, 5E67B6, 6116B5, 62499A */
        uintptr_t va_gallery_relocs[4];   /* 5E5EC3, 5E67AF, 5E67C2, 5E6C8C */
        uintptr_t va_gallery_grid_chk;    /* TW: 0x005E676D */
        uintptr_t va_gallery_grid_skip;   /* TW: 0x005E67EC */
        uintptr_t fn_test_movie_bit;      /* TW: 0x0060EE90 */
        uintptr_t fn_unlock_movie_bit;    /* TW: 0x0060EED0 */
        uintptr_t fn_build_cat_flags;     /* TW: 0x005E4D00 */
        uintptr_t va_commit_movie_1;      /* TW: 0x0042CF73 */
        uintptr_t va_commit_movie_2;      /* TW: 0x0042CFCA */

        uintptr_t va_bgm_imms[17];        /* 17 Sound Test 40->43 / 39->42 immediates */
        uintptr_t va_bgm_relocs[11];      /* 7 bgm_id + 2 scen + 2 label */
        uintptr_t fn_unlock_bgm_bit;      /* TW: 0x0060EE50 */
        uintptr_t va_bgm_prev_chk;        /* TW: 0x005D2A39 */
        uintptr_t va_bgm_det_chk;         /* TW: 0x005D2D94 */
        uintptr_t va_bgm_init_rows_setnz; /* TW: 0x005D272C */
    } gallery;

    /* ---- Domain: ui_save (Free Mode 36x4, Banners, Extended Font, Sidecar Save) ---- */
    struct {
        uintptr_t fn_save_singleton_get;  /* TW: 0x00403300 */
        uintptr_t fn_coord_xform_apply;   /* TW: 0x00567810 (independent copy so Batch 1 never depends on musou) */
        uintptr_t dat_tableset_main;      /* TW: 0x007B5A98 */
        uintptr_t dat_save_singleton_buf; /* TW: 0x00781B08 */
        uintptr_t dat_preview_uv_19;      /* TW: 0x00712630 */
        uintptr_t dat_snsel_title_rect;   /* TW: 0x00712760 */
        uintptr_t dat_font_big5_tbl;      /* TW: 0x00714938 */
        uintptr_t dat_font_color_tbl;     /* TW: 0x00754AB8 */
        uintptr_t dat_gamemode_mgr_ptr;   /* TW: 0x0075D5E8 */
        uintptr_t dat_movie_player_id;    /* TW: 0x00781968 */

        /* M-T12 Save worker & officer init calls */
        uintptr_t va_save_write_call;     /* TW: 0x00403207 */
        uintptr_t va_save_read1_call;     /* TW: 0x00403224 */
        uintptr_t va_save_read2_call;     /* TW: 0x00403241 */
        uintptr_t va_init_officers_call;  /* TW: 0x0060FB46 */

        /* M-T11 CSnSelRoutine hooks & patches */
        uintptr_t va_snsel_build_call;    /* TW: 0x005BA377 */
        uintptr_t va_snsel_inline[13];    /* 5BA967..5BCF70 */
        uintptr_t va_snsel_patches[14];   /* imm/u8/SIB patches */

        /* M-H16 GameModeManager btl pack sentinels (11) + call (1) */
        uintptr_t va_mh16_sites[11];
        uintptr_t va_mh16_btl_call;       /* TW: 0x00572EA2 */

        /* M-H18 Movie <256 (8 sites) */
        uintptr_t va_mh18_sites[8];

        /* Station title banners (3 calls) */
        uintptr_t va_station_calls[3];    /* 5727E1, 57286D, 5A30EE */

        /* Extended Big5 font detours (3) */
        uintptr_t fn_font_find_big5;      /* TW: 0x00558590 */
        uintptr_t fn_font_emit_quad52;    /* TW: 0x00558CB0 */
        uintptr_t fn_font_emit_quad96;    /* TW: 0x00558FF0 */

        /* GameData / CourseSel unselected sentinels (3) */
        uintptr_t va_gd_map_sent;         /* TW: 0x00404168 */
        uintptr_t va_gd_scn_sent;         /* TW: 0x00404172 */
        uintptr_t va_cs_scn_sent;         /* TW: 0x005AA657 */
    } ui_save;

    /* ---- Domain: scenario (PS2 Special Scenario Engine, 18 Opcodes, 20 Factions, S23/25/26/27) ---- */
    struct {
        /* Game globals & callable engine functions */
        uintptr_t dat_stage_ctx_ptr;      /* TW: 0x0075D490 (canonical: fixes.dat_stage_ctx_ptr) */
        uintptr_t dat_player_rec_ptr;     /* TW: 0x0075D494 */
        uintptr_t dat_battle_sgl_ptr;     /* TW: 0x0075D498 */
        uintptr_t dat_oplw_ptr;           /* TW: 0x0075D4A8 */
        uintptr_t dat_scene_ptr;          /* TW: 0x0075D4C8 */
        uintptr_t dat_base_mgr_ptr;       /* TW: 0x0075D4FC */
        uintptr_t dat_gimmick_mgr_ptr;    /* TW: 0x0075D500 */
        uintptr_t dat_action_mgr_ptr;     /* TW: 0x0075D51C */
        uintptr_t dat_landscape_ptr;      /* TW: 0x0075D524 */
        uintptr_t dat_if_act_mgr_ptr;     /* TW: 0x0075D530 */
        uintptr_t dat_scen_mgr_ptr;       /* TW: 0x0075D53C (canonical: audio.dat_stage_rt_ptr) */
        uintptr_t dat_director_ptr;       /* TW: 0x0075D550 */
        uintptr_t dat_officer_names;      /* TW: 0x007503D0 */
        uintptr_t fn_get_stage_rt;        /* TW: 0x005287E0 */
        uintptr_t fn_act_get_slot;        /* TW: 0x004DADB0 */
        uintptr_t fn_mat_euler_trans;     /* TW: 0x0048F3C0 */
        uintptr_t fn_base_set_burn;       /* TW: 0x004C2830 */
        uintptr_t fn_spawn_bullet_sim;    /* TW: 0x004E7D50 */

        /* Stock .rdata / .data tables copied on install */
        uintptr_t dat_scen_bgroup_50;     /* TW: 0x00719048 */
        uintptr_t dat_scen_map_50;        /* TW: 0x0071907C */
        uintptr_t dat_scen_fac3_50;       /* TW: 0x007190B0 */
        uintptr_t dat_scen_star_50;       /* TW: 0x00719148 */
        uintptr_t dat_scen_sold_50;       /* TW: 0x0071917C */
        uintptr_t dat_faction_names_17;   /* TW: 0x007509F8 */
        uintptr_t dat_stage_names_24;     /* TW: 0x00750A78 */
        uintptr_t dat_gate_names_23;      /* TW: 0x00751878 */

        /* Core hooks, detours & jump targets */
        uintptr_t va_mh2_scen_add200;     /* TW: 0x00429DF2 */
        uintptr_t fn_eval_cond;           /* TW: 0x0053CED0 */
        uintptr_t fn_exec_act;            /* TW: 0x00540070 */
        uintptr_t va_call_layout_rows;    /* TW: 0x0043086E */
        uintptr_t va_call_find_slot;      /* TW: 0x0042FF1E */
        uintptr_t va_mt9_bgroup_loop;     /* TW: 0x00572CB7 */
        uintptr_t va_mt9_bgroup_ret;      /* TW: 0x00572D7B */
        uintptr_t fn_gim_disp;            /* TW: 0x004CF710 */
        uintptr_t fn_gim_chk;             /* TW: 0x004CF8B0 */
        uintptr_t va_call_gim_tick;       /* TW: 0x004C111F */
        uintptr_t fn_hud_gate;            /* TW: 0x00539290 */
        uintptr_t va_gate_name_cmp;       /* TW: 0x0054BBCB */
        uintptr_t va_gate_name_ref;       /* TW: 0x0054BBE6 */
        uintptr_t va_base_fire_fix;       /* TW: 0x004CB927 */
        uintptr_t va_minimap_act720;      /* TW: 0x00560E53 */
        uintptr_t va_minimap_zero_filter; /* TW: 0x00560DED, EN: 0x005602DD */
        uintptr_t va_loading_mes_sites[3];/* 5AC4B6, 5AC4C6, 5AC5BC */
        uintptr_t fn_assign_win_lose;     /* TW: 0x00433360 */
        uintptr_t va_win_marks_jmp;       /* TW: 0x00431DF5 */
        uintptr_t va_win_marks_case5;     /* TW: 0x00431DFE */
        uintptr_t va_win_marks_case0;     /* TW: 0x00431C06 */
        uintptr_t va_win_marks_done;      /* TW: 0x00431EFE */
        uintptr_t va_cond290_chief;       /* TW: 0x0053C9B9 */
        uintptr_t va_mt12_save_guard;     /* TW: 0x0042CDDE */

        /* Bulk relocation & bound-check arrays */
        uintptr_t va_bgroup_refs[7];      /* 4208FD..5C38ED */
        uintptr_t va_map_refs[5];         /* 4042B7..407390 */
        uintptr_t va_fac3_refs[5];        /* 5BC148..5BD003 */
        uintptr_t va_star_sold_refs[3];   /* 52892D, 5BB149, 42A2FE */
        uintptr_t va_fac_name_refs[10];   /* 423E94..5EE3AD */
        uintptr_t va_stage_name_sites[2]; /* 5BCDC4, 5BCDD3 */
        uintptr_t va_fac_bounds[13];      /* 429BD8..5EE3A1 */
        uintptr_t va_fac_sentinels[26];   /* 42D79E..5FAE65 */
        uintptr_t va_voice_limits[9];     /* 5A0288..546223 */
        uintptr_t va_bgm_ext_sites[10];   /* 59C74D..4334FE */
    } scenario;

    /* ---- Domain: menghuo (Meng Huo cid=41 Full Battle/UI/Audio/Save/Dict Port) ---- */
    struct {
        /* Callable engine functions & data pointers */
        uintptr_t fn_asyncio_release_sem; /* TW: 0x00402BD0 */
        uintptr_t fn_init_officer_save;   /* TW: 0x0060F420 */
        uintptr_t fn_set_atlas_grid_uv;   /* TW: 0x00567810 (canonical: ui_save.fn_coord_xform_apply) */
        uintptr_t fn_count_slots_by_se;   /* TW: 0x0059E0F0 */
        uintptr_t fn_trace_atk_seg;       /* TW: 0x004852C0 */
        uintptr_t fn_get_act_slot_by_id;  /* TW: 0x004E79F0 */
        uintptr_t fn_prop_can_be_dmg;     /* TW: 0x004D9780 */
        uintptr_t fn_prop_apply_hit;      /* TW: 0x0049DA70 */
        uintptr_t fn_prop_set_hit_flag;   /* TW: 0x004DB220 */
        uintptr_t fn_play_prop_hit_se;    /* TW: 0x00576C50 */
        uintptr_t fn_spawn_prop_hit_fx;   /* TW: 0x00577060 */
        uintptr_t fn_bullet_van_probe;    /* TW: 0x004FBF80 */
        uintptr_t dat_lcg_rand_state;     /* TW: 0x0075BBE0 RVG_LcgRandState_R153 */
        uintptr_t dat_gamemode_mgr_sgl;   /* TW: 0x0075D5C8 */
        uintptr_t dat_officer_name_41_ex; /* TW: 0x0071E47C */
        uintptr_t dat_officer_name_331_ex;/* TW: 0x0071E5CB */
        uintptr_t dat_char_ref_height;    /* TW: 0x007572C0 (canonical: moveset.dat_char_ref_height) */
        uintptr_t dat_motion_base_char;   /* TW: 0x00757748 (canonical: moveset.dat_motion_base_char) */
        uintptr_t dat_weapon_name_tbl;    /* TW: 0x00751528 (canonical: moveset.dat_wpn_name_tbl) */
        uintptr_t dat_base_stats_41;      /* TW: 0x0070FA58 */
        uintptr_t dat_sp_pad_41;          /* TW: 0x0070FA55 */
        uintptr_t dat_def_icon_a41;       /* TW: 0x00719435 */
        uintptr_t dat_def_icon_b41;       /* TW: 0x00719531 */
        uintptr_t dat_def_icon_c41;       /* TW: 0x0071955D */
        uintptr_t dat_npc_mot_tbl_a;      /* TW: 0x00719610 */
        uintptr_t dat_npc_mot_tbl_b;      /* TW: 0x007196E8 */
        uintptr_t dat_unlock_cond_41;     /* TW: 0x0070FCF2 */
        uintptr_t dat_charasel_uv_41;     /* TW: 0x00712D10 */
        uintptr_t dat_charasel_anchor_41; /* TW: 0x00712FA0 */
        uintptr_t dat_dict_portrait_uv;   /* TW: 0x007117D0 */
        uintptr_t dat_dict_battle_uv;     /* TW: 0x00711D40 */
        uintptr_t dat_dict_chron_bust;    /* TW: 0x00722874 */

        /* Core tables & inline sites */
        uintptr_t va_novoice_sent;        /* TW: 0x0042402E */
        uintptr_t fn_skill_row_stub;      /* TW: 0x00423CA0 */
        uintptr_t va_skill_loop_cap;      /* TW: 0x00423DA5 */
        uintptr_t va_def_icon_cap;        /* TW: 0x004306B7 */
        uintptr_t va_base_stats_refs[4];  /* 60F239, 60F24F, 60F266, 60F27D */
        uintptr_t va_wpn_name_refs[5];    /* 569DE7, 56FCBD, 57160E, 5EA8AD, 5F5665 */
        uintptr_t va_wpn_name_gates[5];   /* 569DDE, 56FCB4, 571605, 5F565C, 5EA8A3 */
        uintptr_t va_fgt_cap_423533;      /* TW: 0x00423533 */
        uintptr_t va_char_height_refs[4]; /* 4E2BC3, 4E2BEB, 4ED8E4, 4ED8FF */
        uintptr_t va_mot_base_refs[2];    /* 4E2BE4, 4ED8F2 */
        uintptr_t va_ptn_resolve_row;     /* TW: 0x0050A31D */

        /* Models, motions, battle core & ASM jump targets */
        uintptr_t fn_map_char_tex;        /* TW: 0x004EFB90 */
        uintptr_t va_ensure_char_mdl;     /* TW: 0x004EF443 */
        uintptr_t va_ensure_char_tex;     /* TW: 0x004EF4D7 */
        uintptr_t va_char_tex_flags;      /* TW: 0x004EFC65 */
        uintptr_t va_wpn_lod_group;       /* TW: 0x004F0A9E */
        uintptr_t va_copy_p_mdl_bank;     /* TW: 0x004F0D60 */
        uintptr_t va_copy_p_mot_bank;     /* TW: 0x004F0600 */
        uintptr_t va_load_stg_hero73;     /* TW: 0x004F06FB */
        uintptr_t va_load_stg_hero73_yes; /* TW: 0x004F06C5 */
        uintptr_t va_load_stg_hero73_no;  /* TW: 0x004F0709 */
        uintptr_t va_load_stg_hero73_ok;  /* TW: 0x004F0700 */
        uintptr_t va_spawn_act_cost73;    /* TW: 0x004FDD45 */
        uintptr_t va_spawn_act_cost73_yes;/* TW: 0x004FDD4E */
        uintptr_t va_spawn_act_cost73_no; /* TW: 0x004FDDCC */
        uintptr_t va_load_btl_cid;        /* TW: 0x004EEE39 */
        uintptr_t va_load_btl_mot;        /* TW: 0x004EEEE9 */
        uintptr_t va_cap_mdl74;           /* TW: 0x0042ABFB */
        uintptr_t va_cap_mot66;           /* TW: 0x0042AE07 */
        uintptr_t va_ensure_unit_mot;     /* TW: 0x004EF557 */
        uintptr_t va_ensure_prev_mot;     /* TW: 0x004EF5DD */
        uintptr_t va_common_wpn_refs[3];  /* 4F0472, 4F0493, 4F0548 */
        uintptr_t va_wpn_override_4_5;    /* TW: 0x004E44AE */
        uintptr_t va_stage_cond_caps[2];  /* 432438, 432774 */
        uintptr_t va_arb_cap_474008;      /* TW: 0x00474008 */
        uintptr_t va_wpnvar3_42afbe;      /* TW: 0x0042AFBE */
        uintptr_t va_cmdsort_5fb01e;      /* TW: 0x005FB01E */
        uintptr_t va_cloth_sort_w[2];     /* 507A4A, 507F66 */
        uintptr_t va_cloth_sort_key73;    /* TW: 0x00507AC7 */
        uintptr_t va_officer_mdl73[8];    /* 4DA74E, 4DB107, 4DB460, 4DB4F0, 4DB8E0, 508DE9, 50BD0F, 50C386 */
        uintptr_t va_officer_mdl73_ebx;   /* TW: 0x0052093A */
        uintptr_t va_bullet_prop_probe;   /* TW: 0x004FB215 */
        uintptr_t va_kill_cam_73;         /* TW: 0x00577003 */
        uintptr_t va_npc_horse_65;        /* TW: 0x004FE793 */
        uintptr_t va_npc_mot_mem_65;      /* TW: 0x0050B10E */
        uintptr_t va_bheap_oom_unlock;    /* TW: 0x005841A5 */

        /* Flow, save, 2D UI & return-address comparisons */
        uintptr_t fn_load_player_save;    /* TW: 0x004041C0 */
        uintptr_t va_result_commit_copy;  /* TW: 0x0042CCD0 */
        uintptr_t va_init_officer_wpn;    /* TW: 0x0060F4C8 */
        uintptr_t fn_draw_select_icon;    /* TW: 0x00571C70 */
        uintptr_t fn_draw_face_icon;      /* TW: 0x00571D20 */
        uintptr_t fn_draw_nameplate;      /* TW: 0x00571DC0 */
        uintptr_t va_ret_hud_nameplate;   /* TW: 0x00557AE7 */
        uintptr_t va_ret_offinfo_panel;   /* TW: 0x005ED4F5 */
        uintptr_t va_ret_dlg_face_1;      /* TW: 0x0056BB02 */
        uintptr_t va_ret_dlg_face_2;      /* TW: 0x0056BECA */

        /* Audio & dialogue hooks */
        uintptr_t va_check_bank_port4;    /* TW: 0x0059D97E */
        uintptr_t va_release_bank_port4;  /* TW: 0x0059DA08 */
        uintptr_t va_voice2d_col15_16;    /* TW: 0x0059F104 */
        uintptr_t va_voice3d_col15_16;    /* TW: 0x0059F1A4 */
        uintptr_t va_dispatch_se2d_id;    /* TW: 0x0059F143 */
        uintptr_t va_dispatch_se3d_id;    /* TW: 0x0059F1DB */
        uintptr_t fn_can_play_se;         /* TW: 0x0059DD50 */
        uintptr_t va_dlg_sub3_vgrp;       /* TW: 0x0053FD73 */
        uintptr_t va_dlg_sub4_vgrp;       /* TW: 0x005743E0 */
        uintptr_t va_dlg_sub5_vgrp;       /* TW: 0x005745CD */
        uintptr_t va_victory_voice;       /* TW: 0x0040AE3C */
        uintptr_t va_defeat_voice;        /* TW: 0x0040AF5E */
        uintptr_t va_gal_voice_lim;       /* TW: 0x005E7F1F */
        uintptr_t fn_gal_voice_map;       /* TW: 0x005EC4C0 */

        /* M7.3 UI/Camp/Skill/Challenge & M7.4 Dictionary hooks */
        uintptr_t va_charasel_anc_ref;    /* TW: 0x005A993D */
        uintptr_t va_charasel_uv_ref;     /* TW: 0x005A999F */
        uintptr_t va_ribbon_cell;         /* TW: 0x0055E58B */
        uintptr_t va_ribbon_sel;          /* TW: 0x0055E6B5 */
        uintptr_t fn_gal_find_next;       /* TW: 0x005E3A80 */
        uintptr_t fn_camp_build_submenu;  /* TW: 0x005E4A00 */
        uintptr_t fn_challenge_eye_strip; /* TW: 0x005FDE40 */
        uintptr_t fn_officer_info_filter; /* TW: 0x00430480 */
        uintptr_t va_unlock_loop_42c988;  /* TW: 0x0042C988 */
        uintptr_t fn_dict_relocate_dicc;  /* TW: 0x005D86B0 */
        uintptr_t va_dict_portrait_refs[2];/* 5D61ED, 5D61F7 */
        uintptr_t va_dict_battle_refs[2]; /* 5D4A91, 5D4A9B */
        uintptr_t va_dict_chron_ref;      /* TW: 0x005DDC8B */
    } menghuo;

    /* ---- Domain: hd (HD Texture / G1T / Companion Normal Map Engine) ---- */
    struct {
        uintptr_t fn_load_ui_tex_pack;     /* TW: 0x00573C90 RG_LinkData_LoadUiTexPack_S192 (__cdecl) */
        uintptr_t fn_create_upload_gt1g;   /* TW: 0x006270E0 GG_KsgCDX9TexContext_CreateAndUploadGt1g_R194 */
        uintptr_t fn_create_gt1g_surf;     /* TW: 0x00627170 GG_KsgCDX9TexContext_CreateGt1gSurfaces_R194 */
        uintptr_t fn_upload_gt1g_surf;     /* TW: 0x00627260 GG_KsgCDX9TexContext_UploadGt1gSurfaces_R194 */
        uintptr_t va_call_create_tex2d;    /* TW: 0x006274EA call 0x62A160 inside CreateAndUploadTextures_R194 */
        uintptr_t fn_create_tex2d;         /* TW: 0x0062A160 GG_KsgDX9Device_CreateTextureFromPackedDesc_R191 */
        uintptr_t va_call_upload_tex2d;    /* TW: 0x00627504 call 0x62A2C0 inside CreateAndUploadTextures_R194 */
        uintptr_t fn_upload_tex2d;         /* TW: 0x0062A2C0 GG_KsgCDX9TexContext_UploadTexture2D_R194 */
        uintptr_t fn_tex_ctx_list_release; /* TW: 0x006276B0 RG_ksg2_S_DX9_GD_TEX_CTX_LIST_Release_R193 */
        uintptr_t dat_stream_vftable;      /* TW: 0x006E9A54 ksg2::CByteArrayInputStream vftable */
        uintptr_t dat_tex_ctx_list_vft;    /* TW: 0x007249AC RVG_ksg2_S_DX9_GD_TEX_CTX_LIST_vftable_7249AC */
        uintptr_t dat_fmt_to_d3d_lut;      /* TW: 0x0070F328 GVG_KsgFormatToD3DFormat_R78 */
        uintptr_t dat_fmt_bpp_lut;         /* TW: 0x0070F3C8 GVG_KsgFormatBitsPerPixel_R78 */
    } hd;

    /* ---- Domain: diag (CRT UEF Protection & Watson/WER Dump Interception) ---- */
    struct {
        uintptr_t iat_set_uef;             /* TW: 0x006E41A8, EN: 0x006E31A8 __imp_SetUnhandledExceptionFilter */
        uintptr_t iat_uef;                 /* TW: 0x006E41D4, EN: 0x006E31D4 __imp_UnhandledExceptionFilter */
        uintptr_t va_cxx_set_uef_call;     /* TW: 0x006B83DE, EN: 0x006B6C9F R_CxxSetUnhandledExceptionFilter call ds:SetUEF */
        uintptr_t va_watson_clear_uef;     /* TW: 0x006AE511, EN: 0x006ACBE0 R_invoke_watson call ds:SetUEF(NULL) */
        uintptr_t va_watson_call_uef;      /* TW: 0x006AE51B, EN: 0x006ACBEA R_invoke_watson call ds:UnhandledExceptionFilter */
        uintptr_t va_gsfail_clear_uef;     /* TW: 0x006B26DC, EN: 0x006B0F9C R_report_gsfailure call ds:SetUEF(NULL) */
        uintptr_t va_gsfail_call_uef;      /* TW: 0x006B26E7, EN: 0x006B0FA7 R_report_gsfailure call ds:UnhandledExceptionFilter */
        uintptr_t va_abort_clear_uef;      /* TW: 0x006B4AA3, EN: 0x006B3363 R_abort call ds:SetUEF(NULL) */
        uintptr_t va_abort_call_uef;       /* TW: 0x006B4AAD, EN: 0x006B336D R_abort call ds:UnhandledExceptionFilter */
    } diag;

    /* ---- Non-rebased pointer fields MUST stay below this sentinel ---- */
    const struct uc_site           *uc_sites;
    uint32_t                        uc_site_count;
    const sm5_mh_u8_site_t         *mh_s1_sites;
    uint32_t                        mh_s1_count;
    const sm5_mh_u8_site_t         *mh_s7_sites;
    uint32_t                        mh_s7_count;
    const sm5_mh_u8_site_t         *mh_caps_sites;
    uint32_t                        mh_caps_count;
    const sm5_mh_u8_site_t         *mh_dict_sites;
    uint32_t                        mh_dict_count;
    const sm5_mh_save_disp32_site_t *mh_save_disp32_sites;
    uint32_t                        mh_save_disp32_count;
} sm5_va_t;

_Static_assert((offsetof(sm5_va_t, uc_sites) % sizeof(uintptr_t)) == 0,
               "All VA fields before uc_sites must be uintptr_t-aligned");

extern sm5_va_t g_va;

#endif /* SM5_VA_H */
