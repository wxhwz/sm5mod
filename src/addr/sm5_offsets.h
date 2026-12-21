/* ============================================================================
 * sm5_offsets.h - Cross-Language Invariant Engine Struct Member Offsets
 *
 * Across PC language builds (TW/JP/EN/SC), engine C++ struct layouts are
 * identical while code/data VAs shift. Verified via IDA read-only + live CE.
 * ============================================================================ */
#ifndef SM5_OFFSETS_H
#define SM5_OFFSETS_H

/* GSG_KsgDX9Device */
#define SM5_OFF_DX9DEV_CUR_RT0       0x0008u
#define SM5_OFF_DX9DEV_BB_SET        0x0078u
#define SM5_OFF_DX9DEV_RT_STACK      0x007Cu
#define SM5_OFF_DX9DEV_BOUND_RT      0x0080u
#define SM5_OFF_DX9DEV_RT_DIRTY0     0x0090u
#define SM5_OFF_DX9DEV_RT_DIRTY1     0x0091u
#define SM5_OFF_DX9DEV_DEVLOST       0x0093u
#define SM5_OFF_DX9DEV_DRAW_PENDING  0x00C0u
#define SM5_OFF_DX9DEV_PRES_W        0x00C8u
#define SM5_OFF_DX9DEV_PRES_H        0x00CCu
#define SM5_OFF_DX9DEV_D3D9          0x00F4u
#define SM5_OFF_DX9DEV_ID3DDEV       0x00F8u
#define SM5_OFF_DX9DEV_CONFIG        0x00FCu
#define SM5_OFF_DX9DEV_STAGE_CACHE   0x02F0u

/* Wrapped CDX9Surface (68B) */
#define SM5_OFF_SURFWRAP_RAW         0x0008u
#define SM5_OFF_SURFWRAP_W           0x0018u
#define SM5_OFF_SURFWRAP_H           0x001Cu

/* RSG_KsgCShaderStateManager / RSG_KsgViewColorState */
#define SM5_OFF_SHMGR_VIEW_COLOR     0x001Cu
#define SM5_OFF_VCS_DIR_COUNT        0x0000u
#define SM5_OFF_VCS_DIR_LIGHTS       0x0010u
#define SM5_OFF_VCS_AMBIENT          0x0020u

/* Wrapped RenderTarget entry (RTChain[i]) */
#define SM5_OFF_RTWRAP_TEX           0x0008u
#define SM5_OFF_RTWRAP_W             0x0020u
#define SM5_OFF_RTWRAP_H             0x0022u

/* RSG_StageRuntime_R */
#define SM5_OFF_STAGERT_FLAGS_A      0x0000u /* bit0 = 2P split-screen */
#define SM5_OFF_STAGERT_MAP_ID       0x0010u /* active battle map_id (0..34) */

/* GSG_KsgPresentDesc (passed to RecreateDeviceAndResources) */
#define SM5_OFF_PRESDESC_BB_COUNT    0x0008u
#define SM5_OFF_PRESDESC_MSAA_SLOT   0x001Cu

/* GSG_KsgGlobalState */
#define SM5_OFF_GS_ACTIVE_ROUTINE    0x0030u
#define SM5_OFF_GS_EXIT_REQ          0x0048u
#define SM5_OFF_GS_HWND              0x0050u
#define SM5_OFF_GS_SAVED_MENU        0x0054u
#define SM5_OFF_GS_SHOW_D3D_CURSOR   0x0058u
#define SM5_OFF_GS_CLIP_CURSOR       0x0059u
#define SM5_OFF_GS_WINDOWED_STYLE    0x005Cu
#define SM5_OFF_GS_WINDOWED_LOGICAL  0x0060u
#define SM5_OFF_GS_WM_DESTROYED      0x0062u
#define SM5_OFF_GS_PRESENT_WINDOWED  0x008Cu
#define SM5_OFF_GS_BACKBUF_WIDTH     0x00BCu
#define SM5_OFF_GS_BACKBUF_HEIGHT    0x00C0u
#define SM5_OFF_GS_VP_X              0x00C4u
#define SM5_OFF_GS_VP_Y              0x00C8u
#define SM5_OFF_GS_MODE_SUP          0x0241u /* 577: uint8_t[11] supported flags */
#define SM5_OFF_GS_MODE_W            0x024Cu /* 588: int[11] widths */
#define SM5_OFF_GS_MODE_H            0x0278u /* 632: int[11] heights */

/* GSG_KsgTableSet */
#define SM5_OFF_TS_SE_VOL            0x00A8u /* uint32_t KsgTableSet[42] (0..15) */
#define SM5_OFF_TS_BGM_VOL           0x00ACu /* uint32_t KsgTableSet[43] (0..15) */
#define SM5_OFF_TS_VOICE_VOL         0x00B0u /* uint32_t KsgTableSet[44] (0..15) */
#define SM5_OFF_TS_MODE_INDEX        0x00D0u
#define SM5_OFF_TS_WINDOWED          0x00D4u
#define SM5_OFF_TS_MSAA              0x00E0u /* uint32_t KsgTableSet[56]: 0=ON(4x), 1=OFF */
/* SM5_OFF_TS_FILTER_MODE (0x00E4u, KsgTableSet[57]: 0=High/Aniso, 1=Med, 2=Low) defined below */
#define SM5_OFF_TS_QUALITY_PRESET    0x00E8u /* uint32_t KsgTableSet[58]: 0=High, 1=Med, 2=Low, 3=Custom */
#define SM5_OFF_TS_CHARA_COUNT       0x00ECu /* uint32_t KsgTableSet[59]: 0=Max, 1=High(36), 2=Normal(24) */
#define SM5_OFF_TS_VIEW_DIST         0x00F0u /* uint32_t KsgTableSet[60]: 0=Farthest, 1=Far, 2=Normal */
#define SM5_OFF_TS_LOD               0x00F4u /* uint32_t KsgTableSet[61]: 0=High, 1=Med, 2=Low */
#define SM5_OFF_TS_TEXTURE           0x00F8u /* uint32_t KsgTableSet[62]: 0=High, 1=Med, 2=Low */
#define SM5_OFF_TS_SHADOW            0x00FCu /* uint32_t KsgTableSet[63]: 0=ON, 1=OFF */
#define SM5_OFF_TS_BLOOM             0x0100u /* uint32_t KsgTableSet[64]: 0=ON, 1=OFF */
#define SM5_OFF_TS_SHADER            0x0104u /* uint32_t KsgTableSet[65]: 0=High, 1=Med, 2=Low */

/* Graphics Options UI (COptionGraphics sub-object at p_options[1]) */
#define SM5_OFF_OPT_UI_ROW_ENABLE    0x1984u /* uint8_t row[0..8] enable flags (1=editable, 0=greyed) */
#define SM5_OFF_OPT_UI_ROW_STRIDE    0x0018u /* 24B per row entry */
#define SM5_GFX_OPT_ROW_COUNT        9u      /* 0..7 graphics options + 8=Reset to Default */

/* GSG_KsgViewCamera (stride 0x280 at ViewCtx + 0x38) */
#define SM5_OFF_CAM_SLOT_BASE        0x0038u
#define SM5_OFF_CAM_STRIDE           0x0280u
#define SM5_OFF_CAM_EYE              0x0004u
#define SM5_OFF_CAM_TARGET           0x0014u
#define SM5_OFF_CAM_UP               0x0024u
#define SM5_OFF_CAM_VIEW             0x0074u
#define SM5_OFF_CAM_PROJ             0x00B4u
#define SM5_OFF_CAM_VIEW_PROJ        0x00F4u
#define SM5_OFF_CAM_NEAR             0x0134u
#define SM5_OFF_CAM_FAR              0x0138u
#define SM5_OFF_CAM_FOV              0x013Cu
#define SM5_OFF_CAM_ASPECT           0x0140u

/* RSG_LinkDataArchive */
#define SM5_OFF_ARCH_PATH            0x0018u
#define SM5_OFF_ARCH_ENTRIES         0x0240u
#define SM5_ARCH_ENTRY_STRIDE        20u

/* RSG_AsyncIOStaticCtx */
#define SM5_OFF_ASYNC_WORKER_TASK    0x0018u
#define SM5_OFF_ASYNC_WAIT_FLAG      0x001Eu
#define SM5_OFF_ASYNC_STOP_REQ       0x001Fu

/* RSG_IndexedCacheConfig */
#define SM5_OFF_ICACHE_ENABLED       0x0420u

/* RSG_KsgScene */
#define SM5_OFF_SCENE_B_SLOTS        0x021C4u /* 1216 x 68B inline draw-slot array */
#define SM5_OFF_SCENE_C_SLOTS        0x164F0u /* 2 x 512 x 68B inline C-channel slot array */
#define SM5_OFF_SCENE_DYN_ARENAS     0x274F0u /* 2 banks x 2 views x 12B {base, cur, cap} */
#define SM5_OFF_SCENE_REF_OBJ        0x27520u /* stock a_objects[2][256] */
#define SM5_OFF_SCENE_REF_CULL       0x27D20u /* stock a_culled[2][256] */
#define SM5_OFF_SCENE_OPLW_FLAG      0x27FC0u
#define SM5_OFF_SCENE_REF_COUNT      0x27FF4u /* uint32_t a_ref_count[2] */
#define SM5_OFF_SCENE_OPLW_COUNT     0x28010u /* uint32_t a_oplw_slot_count[2] (water batches) */
#define SM5_OFF_SCENE_PRESENT_CTR    0x28244u
#define SM5_OFF_SCENE_FRUSTUM_PTR    0x2824Cu /* float *p_view_frustum[2] */
#define SM5_OFF_SCENE_LAND_BASE      0x28254u /* landscape view 0 */
#define SM5_OFF_SCENE_LAND_MESH      0x28258u /* landscape view 1 (2P mesh) */
#define SM5_OFF_SCENE_GRID           0x282A4u /* RSG_KsgGrid inline */
#define SM5_OFF_SCENE_GRID_EYE       0x02FB4u /* cam eye inside grid (stride 0x158) */
#define SM5_OFF_SCENE_GRID_CAM_STRIDE 0x0158u
#define SM5_OFF_SCENE_TREE_FADE_DIST 0x2B518u /* float C-slot fade radius (stock 6000) */
#define SM5_OFF_SCENE_TREE_FADE_INV  0x2B51Cu /* float 1.0f / fade radius */
#define SM5_OFF_SCENE_DRAW_CAP       0x2B53Cu /* float f_draw_distance_cap */
#define SM5_OFF_SCENE_HQ_SHADOW      0x2B56Du
#define SM5_OFF_SCENE_BUILD_BC       0x2B56Eu

/* GSG_KsgTableSet texture quality mode (table[57]) */
#define SM5_OFF_TS_FILTER_MODE       0x00E4u

/* RSG_CActionMgrComposite (0xFA920 bytes) */
#define SM5_OFF_COMP_POOL700         0x00048u /* 700 x 0x574 GSG_KsgClothModelObject */
#define SM5_OFF_COMP_POOL700_FLAGS   0x005ACu /* +0x48 + 0x564 */
#define SM5_OFF_COMP_POOL200         0xEE978u /* 200 x 0xC0 GSG_KsgModelObject */
#define SM5_OFF_COMP_POOL200_RESET   0xEEA04u /* +0xEE978 + 0x8C */
#define SM5_OFF_COMP_POOL200_FLAGS   0xEEA2Cu /* +0xEE978 + 0xB4 */
#define SM5_SIZE_COMP_STRUCT         0xFA920u
#define SM5_STRIDE_POOL700           0x00574u
#define SM5_STRIDE_POOL200           0x000C0u
#define SM5_OFF_POOL700_FLAGS        0x00564u
#define SM5_OFF_POOL200_FLAGS        0x000B4u
#define SM5_OFF_POOL200_RESET        0x0008Cu

/* FrontEndSceneCoordinator */
#define SM5_OFF_FESC_CAM_ASPECT      0x03C4u

/* Note: COptionRoutine exit-commit flag offset is language-dependent (TW +0x29408, EN +0x2B014).
 * ui_resolution.c jumps back to the native post-`je` fall-through instead of hardcoding it. */

/* RSG_CBattleSoundManager */
#define SM5_OFF_BSM_SE_MULT          0x0644u /* float (0.84 during dialogue, 1.0 normal) */
#define SM5_OFF_BSM_BGM_DUCK_DLG     0x0648u /* float (0.63 during dialogue, 1.0 normal) */
#define SM5_OFF_BSM_BGM_DUCK_SYS     0x064Cu /* float (0.50 during pause/movie, 1.0 normal) */

/* RSG_CBGMManager (96B) */
#define SM5_OFF_BGM_STREAM_PLAYER    0x0004u /* void *p_stream_player (+0x0C -> KslStrDriver*) */
#define SM5_OFF_BGM_LINK_SET         0x0008u
#define SM5_OFF_BGM_CUR_ID           0x000Cu
#define SM5_OFF_BGM_CUR_VOL          0x0010u
#define SM5_OFF_BGM_CUR_PITCH        0x0014u
#define SM5_OFF_BGM_CUR_FADE_IN      0x0018u
#define SM5_OFF_BGM_CUR_FLAGS        0x001Cu
#define SM5_OFF_BGM_CUR_POS          0x0020u
#define SM5_OFF_BGM_PEND_ID          0x0024u
#define SM5_OFF_BGM_PEND_VOL         0x0028u
#define SM5_OFF_BGM_PEND_PITCH       0x002Cu
#define SM5_OFF_BGM_PEND_FADE_IN     0x0030u
#define SM5_OFF_BGM_PEND_FLAGS       0x0034u
#define SM5_OFF_BGM_PEND_POS         0x0038u
#define SM5_OFF_BGM_HDR_BUF          0x003Cu
#define SM5_OFF_BGM_SAVED_ID         0x0040u
#define SM5_OFF_BGM_SAVED_VOL        0x0044u
#define SM5_OFF_BGM_SAVED_PITCH      0x0048u
#define SM5_OFF_BGM_SAVED_FLAGS      0x004Cu
#define SM5_OFF_BGM_SAVED_POS        0x0050u
#define SM5_OFF_BGM_PLAYING_ID       0x0054u
#define SM5_OFF_BGM_START_TICK       0x0058u

/* RSG_CVoiceManager (0xD0 bytes) */
#define SM5_OFF_VMGR_STREAM_PLAYER   0x0004u /* void *p_stream_player (+0x0C -> KslImsPlayerCore*) */
#define SM5_OFF_VMGR_INDEX_TABLE     0x0008u /* uint32_t *p_voice_idx_tbl */
#define SM5_OFF_VMGR_SLOT0_BASE      0x000Cu /* 2 x 64B vanilla slots */
#define SM5_OFF_VMGR_SLOT0_FLAGS     0x0028u /* +0x0C + 0x1C */
#define SM5_OFF_VMGR_SLOT_STRIDE     0x0040u
#define SM5_OFF_VMGR_MIN_DIST        0x008Cu
#define SM5_OFF_VMGR_MAX_DIST        0x0090u
#define SM5_OFF_VMGR_ASYNC_LINK_ID   0x0094u
#define SM5_OFF_VMGR_ASYNC_FAIL      0x00A4u
#define SM5_OFF_VMGR_ASYNC_ENABLE    0x00A8u
#define SM5_OFF_VMGR_MASTER_VOL      0x00ACu

/* Inside each 64B CVoiceManager slot (+0x0C / +0x4C) */
#define SM5_OFF_VSLOT_BUF_PTR        0x0000u
#define SM5_OFF_VSLOT_ENTRY_SIZE     0x0004u
#define SM5_OFF_VSLOT_VOICE_ID       0x0010u
#define SM5_OFF_VSLOT_VOLUME         0x0014u
#define SM5_OFF_VSLOT_PITCH          0x0018u
#define SM5_OFF_VSLOT_FLAGS          0x001Cu
#define SM5_OFF_VSLOT_PAN_OR_POS     0x0020u

/* GSG_KsgSoundDevice & CKslDeviceCore 3D Listener */
#define SM5_OFF_SDEV_CORE            0x003Cu
#define SM5_OFF_CORE_LISTENER_POS    0x0018u
#define SM5_OFF_CORE_LISTENER_VEL    0x0028u
#define SM5_OFF_CORE_LISTENER_FWD    0x0038u
#define SM5_OFF_CORE_LISTENER_TOP    0x0048u
#define SM5_OFF_CORE_DIST_FACTOR     0x0058u
#define SM5_OFF_CORE_ROLLOFF         0x005Cu

/* KslSeManagerCore / KslSeDriver / KslSeObj / CSEManager */
#define SM5_OFF_SEMGR_CORE           0x0000u
#define SM5_OFF_SEMGR_DRIVER         0x0004u
#define SM5_OFF_SEMGR_CS             0x006Cu
#define SM5_OFF_SEMGR_NUM_2D         0x0094u
#define SM5_OFF_SEMGR_NUM_3D         0x0098u
#define SM5_OFF_SEMGR_ACTIVE_HEAD    0x00B4u
#define SM5_OFF_SEMGR_MASK_PTR       0x00C4u

#define SM5_OFF_SEDRV_PORTS_PTR      0x0008u
#define SM5_OFF_SEDRV_MAX_PORTS      0x0010u
#define SM5_OFF_SEDRV_MUTE           0x0034u
#define SM5_OFF_SEDRV_FADE_DUR       0x0038u
#define SM5_OFF_SEDRV_FADE_START     0x003Cu
#define SM5_OFF_SEDRV_FADE_FROM      0x0040u
#define SM5_OFF_SEDRV_FADE_TO        0x0044u
#define SM5_OFF_SEDRV_MASTER_VOL     0x0048u
#define SM5_OFF_SEDRV_FADE_INIT      0x004Cu

#define SM5_OFF_SEPORT_BANKS_PTR     0x0010u
#define SM5_OFF_SEPORT_NUM_BANKS     0x0014u
#define SM5_SEPORT_STRIDE            24u

#define SM5_OFF_SEOBJ_NEXT           0x0000u
#define SM5_OFF_SEOBJ_VBASE          0x0008u
#define SM5_OFF_SEOBJ_STATUS         0x0010u
#define SM5_OFF_SEOBJ_DIRTY          0x0012u
#define SM5_OFF_SEOBJ_STOP_FLAGS     0x0014u
#define SM5_OFF_SEOBJ_STOP_MS        0x0018u

#define SM5_OFF_SEDESC_IDX           0x0000u
#define SM5_OFF_SEDESC_PORT          0x0004u
#define SM5_OFF_SEDESC_SUB           0x0005u
#define SM5_OFF_SEDESC_PROG          0x0006u
#define SM5_OFF_SEDESC_PRIO          0x0007u
#define SM5_OFF_SEDESC_VOL           0x0008u
#define SM5_OFF_SEDESC_PITCH         0x000Cu
#define SM5_OFF_SEDESC_PAN_OR_POS    0x0010u
#define SM5_OFF_SEDESC_VEL           0x0020u
#define SM5_OFF_SEDESC_MIN_DIST      0x0030u
#define SM5_OFF_SEDESC_MAX_DIST      0x0034u

#define SM5_OFF_CSEMGR_BANK_IDS      0x000Cu

/* CSimpleMovie internal renderer (CSimpleMovie + 0x18 / m[6]) */
#define SM5_OFF_MOVREN_WIDTH         0x0164u /* 356: int native video width */
#define SM5_OFF_MOVREN_HEIGHT        0x0168u /* 360: int native video height */
#define SM5_OFF_MOVREN_STATE         0x0170u /* 368: int renderer state */

/* DirectInput8 gamepad state object (vector entry +0x04; verified from 0x614F00) */
#define SM5_OFF_PAD_AXES_CUR         0x0108u /* float*  [axis_cnt] (neutral = 0.0f) */
#define SM5_OFF_PAD_AXES_PREV        0x010Cu /* float*  [axis_cnt] */
#define SM5_OFF_PAD_AXES_REPEAT      0x0110u /* float*  [axis_cnt] */
#define SM5_OFF_PAD_AXES_TIMERS      0x0114u /* double* [2 * axis_cnt] (+dir, -dir) */
#define SM5_OFF_PAD_POV_CUR          0x0118u /* inline uint8_t[pov_sz] (<= 4B, 1=U,2=D,4=L,8=R) */
#define SM5_OFF_PAD_POV_PREV         0x011Cu /* inline uint8_t[pov_sz] (<= 4B) */
#define SM5_OFF_PAD_BTN_CUR          0x0148u /* float*  [btn_cnt] (0.0f / 1.0f) */
#define SM5_OFF_PAD_BTN_DOWN         0x014Cu /* float*  [btn_cnt] */
#define SM5_OFF_PAD_BTN_UP           0x0150u /* float*  [btn_cnt] */
#define SM5_OFF_PAD_BTN_PREV         0x0154u /* float*  [btn_cnt] */
#define SM5_OFF_PAD_BTN_REPEAT       0x0158u /* float*  [btn_cnt] */
#define SM5_OFF_PAD_BTN_TIMERS       0x015Cu /* double* [btn_cnt] */
#define SM5_OFF_PAD_AXIS_CNT         0x0160u /* uint32_t */
#define SM5_OFF_PAD_BTN_CNT          0x0168u /* uint32_t */
#define SM5_OFF_PAD_POV_SZ           0x016Cu /* uint32_t (bytes copied pov_cur->pov_prev, <= 4) */

#endif /* SM5_OFFSETS_H */
