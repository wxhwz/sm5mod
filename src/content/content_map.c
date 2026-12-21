/* ============================================================================
 * content_map.c - P2: 35-Map HD Expansion Hooks & Static Table Relocations
 *
 * Implements M-H2..M-H15 and M-T2, M-T3, M-T5, M-T6, M-T7 per
 * doc/STAGE_MAP_AND_SCENARIO_PORT_PLAN_V2.md (§6.1, §7.1, §7.2):
 *   - All 26 map asset families redirected to Virtual IDs [2200..3479] for map >= 23
 *   - Inline RVG_LinkDataArchivePtr size-read fixups (0x498603, 0x498EEA, 0x4CF6F0)
 *   - Briefing 3D map gates (0x48BA13, 0x48CFB1) & Sound gate (0x59AFCB)
 *   - MiniMapStageLayoutTable[35] + AtlasUV[284] + OffsetXY[284] (nA=0, nB=0 for 23..34
 *     preventing RSG_MiniMapCluster_R.a_marker_prims[20] heap overflow!)
 *   - 5 rendering control flag tables relocated to 35 entries (0x74FB48..0x74FBA8)
 *   - SkyGroup (0x49C2F0) expanded to 35 maps & stg_env table (0x74F148) to 11 groups
 *   - WeatherSlot (0x59938D), Footstep/Splash (0x5928E0), ShadowAlpha[35] (0x717C48)
 *   - Externalized g_gimmickpac_ext[35][1720] (0x5411F0, 0x5412B4, 0x54140C) keeping +0x9A88 intact
 *   - Optional ForceMap debug override at RG_Stage_StartInit_R169 (0x409F63)
 *
 * Zero per-frame / DrawLoop hooks. Every patch byte-verified before write.
 * ============================================================================ */

#include "content_map.h"
#include "sm5_va.h"
#include "content_common.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "fixes/fix_engine.h"
#include <string.h>

/* ---- Config, Stats & Decoupled Callbacks ---- */
static int g_cfg_enable         = 1;
static int g_cfg_force_map      = -1;
static int g_cfg_force_scenario = -1;
static int g_installed          = 0;

static uint32_t      g_stat_gimmickpac_loaded  = 0u;
static volatile LONG g_stat_force_overrides    = 0;
static volatile LONG g_stat_last_sky_query     __attribute__((used)) = -1;

static content_scen_map_resolver_fn g_scen_map_resolver = NULL;

/* Runtime VA mirrors & per-EXE deltas for inline x86 assembly stubs (zero hardcoded VAs) */
static uint32_t g_map_dat_gimmick_ptr   __attribute__((used)) = 0u;
static uint32_t g_map_link_id_delta     __attribute__((used)) = 0u; /* TW: 0, EN: +1 */
static uint32_t g_map_arch_disp_delta   __attribute__((used)) = 0u; /* TW: 0, EN: +0x14 */
static uint32_t g_map_sluice_flag_off   __attribute__((used)) = 0x6BBB4u; /* TW: 0x6BBB4, EN: 0x6BE38 */
static uint32_t g_map_va_mh13_gate2_ok  __attribute__((used)) = 0u;
static uint32_t g_map_va_mh13_gate2_skp __attribute__((used)) = 0u;
static uint32_t g_map_va_mh13_s25_ok    __attribute__((used)) = 0u;
static uint32_t g_map_va_mh13_s25_ship  __attribute__((used)) = 0u;
static uint32_t g_map_va_mh13_s25_skp   __attribute__((used)) = 0u;
static uint32_t g_map_va_mt5_w_ok       __attribute__((used)) = 0u;
static uint32_t g_map_va_mt5_w_oob      __attribute__((used)) = 0u;
static uint32_t g_map_va_mt5_fs_next    __attribute__((used)) = 0u;
static uint32_t g_map_va_mt5_fs_ret     __attribute__((used)) = 0u;
static uint32_t g_map_va_mt5_fs_ok      __attribute__((used)) = 0u;
static uint32_t g_map_va_mt5_fs_ret0    __attribute__((used)) = 0u;
static uint32_t g_map_va_mt10_w_hit     __attribute__((used)) = 0u;
static uint32_t g_map_va_mt10_w_flat    __attribute__((used)) = 0u;

void content_map_set_scen_map_resolver(content_scen_map_resolver_fn fn)
{
    g_scen_map_resolver = fn;
}

static const sm5_param_t k_map_params[] = {
    { "Content", "EnableMapExt", "SM5PORT_MAP", "35-Map HD Expansion",
      "Expand map_id ceiling from 23 to 35 (5 PS2 Special maps + WPRF water profile)",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_enable, 0, 1, 0, 1, 1,
      NULL, NULL, 0, NULL, NULL, NULL },
    { "Content", "ForceMap", "SM5PORT_FORCE_MAP", "Debug: Force Map ID (-1=Off)",
      "Force battle map_id (0..34) for testing; -1 disables",
      SM5_PARAM_INT, SM5_APPLY_RESTART, SM5_PF_ADVANCED, &g_cfg_force_map, 0, -1, -1, 34, 1,
      NULL, NULL, 0, NULL, NULL, NULL },
    { "Content", "ForceScenario", "SM5PORT_FORCE_SCENARIO", "Debug: Force Scenario ID (-1=Off)",
      "Force battle scenario_id (0..62) for testing; -1 disables",
      SM5_PARAM_INT, SM5_APPLY_RESTART, SM5_PF_ADVANCED, &g_cfg_force_scenario, 0, -1, -1, 62, 1,
      NULL, NULL, 0, NULL, NULL, NULL },
};

void content_map_register_params(void)
{
    sm5_param_register_list(k_map_params, SM5_ARRAY_LEN(k_map_params));
}


/* ---- Virtual ID bases (must match tools/build_maps_hd.py & plan §7.1) ---- */
#define VID_AREA_BASE         2200
#define VID_ALG_BASE          2320
#define VID_MINIMAP_BASE      2360
#define VID_MODEL_H_BASE      2400
#define VID_MODEL_M_BASE      2440
#define VID_MODEL_L_BASE      2480
#define VID_MODEL_C_BASE      2520
#define VID_MODEL_R_BASE      2560
#define VID_MODEL_G1T_BASE    2600
#define VID_OPL2_BASE         2640
#define VID_OPL2W_BASE        2680
#define VID_COLL_BASE         2720
#define VID_GND_SDF_BASE      2760
#define VID_FAR_SDF_BASE      2800
#define VID_GND_G1T_BASE      2840
#define VID_LOW_G1T_BASE      2880
#define VID_FAR_G1T_BASE      2920
#define VID_CELL_NOENTER_BASE 2960
#define VID_CELL_SOUKA_BASE   3000
#define VID_CELL_BURNED_BASE  3040
#define VID_CELL_SLOPE_BASE   3080
#define VID_CELL_STEP_BASE    3120
#define VID_BRIEF_BASE_BIN    3160
#define VID_BRIEF_GND_BIN     3200
#define VID_BRIEF_BASE_G1T    3240
#define VID_BRIEF_GND_G1T     3280
#define VID_BRIEF_HEIGHT      3320
#define VID_ACT_BASE          3360
#define VID_SNDSTG_BASE       3400
#define VID_WINCAM_BASE       3440

/* Compile-time verification of inline archive byte displacements:
 * archive byte offset for entry `id` = 4 * (5 * id + 144) = 20 * id + 576 */
#define ARCHIVE_SIZE_DISP(base_id) (4u * (5u * (base_id) + 144u))
typedef char assert_disp_525[(ARCHIVE_SIZE_DISP(525u)   == 0x2B44u)  ? 1 : -1];
typedef char assert_disp_617[(ARCHIVE_SIZE_DISP(617u)   == 0x3274u)  ? 1 : -1];
typedef char assert_disp_877[(ARCHIVE_SIZE_DISP(877u)   == 0x46C4u)  ? 1 : -1];
typedef char assert_disp_2760[(ARCHIVE_SIZE_DISP(2760u) == 0xD9E0u)  ? 1 : -1];
typedef char assert_disp_2920[(ARCHIVE_SIZE_DISP(2920u) == 0xE660u)  ? 1 : -1];
typedef char assert_disp_3360[(ARCHIVE_SIZE_DISP(3360u) == 0x108C0u) ? 1 : -1];

/* ============================================================================
 * Official 35-Map Tables (PC 0..22 verified from IDB + PS3 23..34 from §6.1)
 * ============================================================================ */

/* M-T2: 5 rendering control flag tables (relocated from 0x74FB48..0x74FBA8) */
static uint8_t g_oplw_flag_35[35] = {
    /* 00..22 copied verbatim from 0x74FB48 at install, initialized here as backup */
    0,0,1,1,1,1,1,1,1,1,1,1,1,1,1,0,1,1,0,0,1,1,0,
    /* 23..34 PS3 official (0x7F3780), with S27 Jieting enabled for P5.2 west-bank valley DX9 water */
    1,0,1,1,1,0,1,1,0,1,1,1
};

static uint8_t g_far_flag_35[35] = {
    /* 00..22 copied verbatim from 0x74FB60 */
    0,1,0,1,1,1,1,1,1,0,1,1,0,1,1,1,0,1,0,0,0,0,0,
    /* 23..34 PS3 official (0x7F3740), with S27 Jieting upgraded to 1 (P5.1 80kx80k stitched far mountain) */
    0,1,1,1,1,1,1,0,1,1,1,0
};

static uint8_t g_qual_flag_35[35] = {
    /* 00..22 copied verbatim from 0x74FB78 */
    0,0,1,1,0,1,1,0,1,0,1,1,0,1,1,0,0,0,0,0,1,0,0,
    /* 23..34 PS3 official (0x7F37A8) */
    1,0,0,1,0,1,1,0,0,1,1,1
};

static uint8_t g_hq_flag_35[35] = {
    /* 00..22 copied verbatim from 0x74FB90 */
    1,0,1,1,0,1,1,0,1,0,1,1,0,1,1,1,1,0,0,1,1,0,1,
    /* 23..34 PS3 official (0x7F37D0) */
    1,0,0,1,1,1,0,0,1,1,0,0
};

static uint32_t g_dist_mode_35[35] = {
    /* 00..22 copied verbatim from 0x74FBA8 at install */
    1,3,1,1,3,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    /* 23..34 PS3 official (0x7F37F4) */
    1,2,0,3,3,1,2,3,3,0,1,2
};

/* M-T3: SkyGroup 0..34 (PC 0x49C2F0 + PS3 0x128788; S27 verified clear highland sky 0 from PS2 #1059 sec[4]) */
static const uint8_t __attribute__((used)) k_sky_group_35[35] = {
    /* 00..22 TW PC 0x49C2F0 */
    0, 2, 4, 1, 5, 1, 6, 5, 4, 3, 8, 7, 3, 7, 9, 0, 4, 5, 0, 1, 4, 5, 4,
    /* 23..34: 23=8, 24=7, 25=3(Rain), 26=5, 27=0(Clear/PS2 sec4), 28=9, 29=3, 30=5, 31=7, 32=10(Nanman), 33=8, 34=3 */
    8, 7, 3, 5, 0, 9, 3, 5, 7, 10, 8, 3
};

/* M-T3: Relocated stg_env.bin table (11 x 256B = 2,816B, replaces 0x74F148 10x256B) */
static uint8_t g_sky_group_tbl_11[11][256] __attribute__((aligned(16)));

/* M-T5: WeatherSlot 0..34 (PC 0x5992B0 + PS3 0x639240; -1 = 0xFFFFFFFF = none) */
static const uint32_t __attribute__((used)) k_weather_slot_35[35] = {
    /* 00..22 PC 0x5992B0 */
    7u, 3u, 6u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
    5u, 0u, 0xFFFFFFFFu, 0xFFFFFFFFu, 1u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
    5u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
    /* 23..34 PS3 official (§6.1): 25=1(Rain), 28=5, 29=0, 31=6, 34=0 */
    0xFFFFFFFFu, 0xFFFFFFFFu, 1u, 0xFFFFFFFFu, 0xFFFFFFFFu,
    5u, 0u, 0xFFFFFFFFu, 6u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0u
};

/* M-T5: Footstep (14/15/16) & Splash (0/1) 0..34 (PC 0x5928B0 + PS3 0x639240+140/+280) */
static const uint8_t __attribute__((used)) k_footstep_35[35] = {
    /* 00..22 PC 0x5928B0 */
    16, 16, 14, 14, 15, 14, 15, 16, 14, 14, 14, 14, 15, 15, 16, 14, 16, 14, 16, 14, 14, 16, 16,
    /* 23..34 PS3 official (§6.1) */
    14, 16, 14, 16, 16, 16, 14, 14, 14, 14, 14, 16
};

static const uint8_t __attribute__((used)) k_splash_35[35] = {
    /* 00..22 PC 0x5928B0 */
    1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 0,
    /* 23..34 PS3 official (§6.1): map 32 Nanman = 1 */
    0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0
};

/* M-T6: Billboard shadow alpha (relocated from flt_717C48, 35 x 0.6f) */
static float g_shadow_alpha_35[35];

/* M-T7: Externalized 35-map gimmickpac buffer (35 x 1720B = 60,200B) */
static uint8_t  __attribute__((used)) g_gimmickpac_ext[35][1720];
static uint32_t __attribute__((used)) g_gimmickpac_loaded = 0;

/* M-T8: Briefing 3D map width/height table (relocated from dword_755C38[18][2] -> 35 maps).
 * Maps 0..17 copied verbatim from 0x00755C38; 18..34 from PS3 Empire RAM 0x92CA98. */
static float g_brief_map_size_35[35][2] = {
    /* 00..17 (overwritten from 0x755C38 at install) */
    {640.0f,640.0f}, {800.0f,800.0f}, {640.0f,640.0f}, {800.0f,800.0f},
    {800.0f,960.0f}, {640.0f,800.0f}, {800.0f,800.0f}, {800.0f,800.0f},
    {800.0f,800.0f}, {800.0f,640.0f}, {800.0f,800.0f}, {800.0f,800.0f},
    {800.0f,640.0f}, {800.0f,960.0f}, {800.0f,800.0f}, {640.0f,640.0f},
    {800.0f,800.0f}, {960.0f,800.0f},
    /* 18..22 (non-briefing stock maps) */
    {640.0f,640.0f}, {640.0f,640.0f}, {640.0f,640.0f}, {640.0f,640.0f}, {640.0f,640.0f},
    /* 23..27 (Special 5 maps: Jiangdong, Hebei, Tongguan, Ruxukou, Jieting 80kx80k) */
    {800.0f,640.0f}, {640.0f,640.0f}, {800.0f,640.0f}, {640.0f,800.0f}, {800.0f,800.0f},
    /* 28..34 (PS3 Empire exclusive 7 maps) */
    {640.0f,640.0f}, {640.0f,800.0f}, {640.0f,640.0f}, {640.0f,640.0f},
    {640.0f,640.0f}, {640.0f,640.0f}, {800.0f,640.0f}
};

/* M-T9: CSun 35-map (azimuth_deg, elevation_deg) offset table (replaces 23-map stack array
 * in RG_CSun_Factory_BuildSunPosition_R98 @ 0x54A1E2 / 0x54A366; verified from PS3 0x619494). */
static const float __attribute__((used)) k_sun_angle_35[35][2] = {
    /* 00..04 */ { 0.0f,  0.0f}, { 0.0f,  0.0f}, { 0.0f,  0.0f}, { 0.0f,  6.5f}, { 1.5f,  3.6f},
    /* 05..09 */ { 0.0f,  8.2f}, { 3.0f,  0.6f}, { 2.8f,  3.7f}, { 0.0f,  0.0f}, { 0.0f,  0.0f},
    /* 10..14 */ { 0.5f, 10.3f}, {-2.2f,  2.0f}, { 0.0f,  0.0f}, {-0.7f,  2.6f}, { 1.0f,  0.2f},
    /* 15..19 */ { 0.0f,  0.0f}, { 0.0f,  0.0f}, { 2.0f,  3.8f}, { 0.0f,  0.0f}, { 0.0f,  0.0f},
    /* 20..22 */ { 0.0f,  0.0f}, { 2.8f,  3.7f}, { 0.0f,  0.0f},
    /* 23..34 (PS3 Empire official 0x619494: all 0.0, 0.0) */
    {0.0f,0.0f}, {0.0f,0.0f}, {0.0f,0.0f}, {0.0f,0.0f}, {0.0f,0.0f}, {0.0f,0.0f},
    {0.0f,0.0f}, {0.0f,0.0f}, {0.0f,0.0f}, {0.0f,0.0f}, {0.0f,0.0f}, {0.0f,0.0f}
};

/* M-T10: Variable-height water map flags for RG_Water_SampleSurfaceHeight_S209 @ 0x485392
 * 0 = flat scene water height (0x4853A6);
 * 1 = stock Opl2w AABB max_y spatial tile hierarchy (0x4853BA; stock 6, 8, 11, 16; extended 23, 30);
 * 2 = WPRF v1 1D Z-profile in Opl2w CFervr tail (*(RVG_CFervrPtr+4) @ 0x75D4AC), fallback to 1 (27 Jieting). */
static const uint8_t __attribute__((used)) k_var_water_35[35] = {
    /* 00..22 */ 0,0,0,0,0,0,1,0,1,0,0,1,0,0,0,0,1,0,0,0,0,0,0,
    /* 23..34 */ 1,0,0,0,2,0,0,1,0,0,0,0
};

#define PORT_WATER_PROFILE_MAGIC  0x46525057u /* 'WPRF' */
#define PORT_WATER_PROFILE_VER    1u

#pragma pack(push, 1)
typedef struct port_water_profile_z_s {
    uint32_t magic;      /* 0x46525057 ('WPRF') */
    uint32_t version;    /* 1 */
    float    z_origin;   /* world Z at index 0 */
    float    inv_z_step; /* 1.0f / z_step (e.g. 1/250) */
    uint32_t count;      /* number of float samples in y[] */
    float    y[1];       /* flexible tail: float y[count] */
} port_water_profile_z_t;
#pragma pack(pop)
typedef char assert_wprf_hdr_sz[(sizeof(port_water_profile_z_t) == 24u) ? 1 : -1];

/* M-T19: CastleGate (StageCtx+0x687A8, 3 slots/map) default positions & HUD trigger rects.
 * Relocates stock 23-map tables 0x007183C0 (float[23][3][3]) & 0x00718700 (uint16_t[23][3][4]).
 * Without M-T19, map 25 (Tongguan) reads OOB .rdata @ 0x718958 -> g0=(0,0)-(25600,25700)
 * which hijacks the NW sluice gate as "潼關西門", while leaving real Tongguan West/East gates
 * (16500,40081) & (23500,40081) with no HUD name or friendly HP ring! */
static float    g_castle_gate_pos_35[35][3][3];
static uint16_t g_castle_gate_rects_35[35][3][4];
typedef char assert_cg_pos_sz  [(sizeof(g_castle_gate_pos_35)   == 35u * 36u) ? 1 : -1];
typedef char assert_cg_rects_sz[(sizeof(g_castle_gate_rects_35) == 35u * 24u) ? 1 : -1];

/* M-H14: Relocated MiniMap tables (0x754BA8, 0x716070, 0x766668)
 * 272 stock entries (maps 0..22) + 12 map base frames (23..34) + 119 base/castle fill masks
 * (maps 23..26 from PS2 areaNN.bin seg3 + PS3 RAM; map 27 Jieting 13 bases from PS2 area27/MMAP27;
 * maps 28..34 from PS3 seg3; every map has nB <= 13 <= 20, strictly safe for a_marker_prims[20]!). */
#define MM_STOCK_UV_COUNT 272u
#define MM_EXT_BASE_COUNT 119u
#define MM_EXT_GATE_COUNT 2u   /* S25 Tongguan: bit0 dummy + bit1 SE river ship fleet */
#define MM_EXT_UV_COUNT   (MM_STOCK_UV_COUNT + 12u + MM_EXT_BASE_COUNT + MM_EXT_GATE_COUNT) /* 405 */

#pragma pack(push, 1)
typedef struct mm_stage_layout_s {
    uint32_t nA;
    uint32_t nB;
    uint32_t idx0;
    uint32_t idxA;
    uint32_t idxB;
    float    f_w;
    float    f_h;
} mm_stage_layout_t;

typedef struct mm_uv_rect_s {
    uint16_t tex_idx;
    uint16_t pad0;
    uint16_t x;
    uint16_t y;
    uint16_t w;
    uint16_t h;
    uint16_t tex_w;
    uint16_t tex_h;
} mm_uv_rect_t;

typedef struct mm_offset_xy_s {
    float x;
    float y;
} mm_offset_xy_t;

typedef struct mm_ext_base_desc_s {
    uint8_t  map_id;
    uint16_t ux, uy, uw, uh;
    uint16_t ox, oy;
} mm_ext_base_desc_t;
#pragma pack(pop)

typedef char assert_mm_layout_sz[(sizeof(mm_stage_layout_t) == 28) ? 1 : -1];
typedef char assert_mm_uv_sz[(sizeof(mm_uv_rect_t) == 16) ? 1 : -1];
typedef char assert_mm_off_sz[(sizeof(mm_offset_xy_t) == 8) ? 1 : -1];

static mm_stage_layout_t g_mm_layout_35[35];
static mm_uv_rect_t      g_mm_uv_ext[MM_EXT_UV_COUNT];
static mm_offset_xy_t    g_mm_off_ext[MM_EXT_UV_COUNT];
static volatile LONG     __attribute__((used)) g_mm_off_copied = 0;

/* Exact PS3 minimap dimensions (W, H, TexW, TexH) for maps 23..34 (verified from G1T + cell) */
static const uint16_t k_mm_dims_23_34[12][4] = {
    /* 23 Jiangdong */ { 320, 256, 512, 512 },
    /* 24 Hebei     */ { 256, 256, 512, 256 },
    /* 25 Tongguan  */ { 320, 256, 512, 512 },
    /* 26 Ruxukou   */ { 256, 320, 512, 512 },
    /* 27 Jieting   */ { 320, 320, 512, 512 },
    /* 28 Emp 1     */ { 256, 256, 512, 256 },
    /* 29 Emp 2     */ { 256, 320, 512, 512 },
    /* 30 Emp 3     */ { 256, 256, 512, 256 },
    /* 31 Emp 4     */ { 256, 256, 512, 256 },
    /* 32 Emp 5 NM  */ { 256, 256, 512, 256 },
    /* 33 Emp 6     */ { 256, 256, 512, 256 },
    /* 34 Emp 7     */ { 320, 256, 512, 256 },
};

/* Official Koei HD minimap base/castle fill masks (pure-white RGBA masks inside mmNN.lzp),
 * indexed 1:1 to StageCtx->base_table[0..nB-1] via areaNN.bin seg3 (node_id - 1) in PS3 RAM
 * 0x619F34 (AtlasUV) & 0x926FF8 (OffsetXY). Natively tinted per-faction (Blue/Red/Yellow) by
 * RG_MiniMapCluster_BuildOwnerEntries_R142 (0x562370) & BuildEntryColors_R142 (0x5626D0)! */
static const mm_ext_base_desc_t k_mm_ext_bases[MM_EXT_BASE_COUNT] = {
    /* Map 23 (Jiangdong): 9 bases */
    { 23,  76, 256, 20, 20, 176,  32 }, /* base[ 0] */
    { 23, 176, 256, 20, 20, 252,  80 }, /* base[ 1] */
    { 23, 116, 256, 20, 20, 196,  92 }, /* base[ 2] */
    { 23, 136, 256, 20, 20, 160, 108 }, /* base[ 3] */
    { 23, 156, 256, 20, 20,  80, 128 }, /* base[ 4] */
    { 23, 320, 136, 32, 44, 252, 148 }, /* base[ 5] Liu Yao Main Camp */
    { 23, 216, 256, 20, 20, 188, 156 }, /* base[ 6] */
    { 23, 236, 256, 20, 20,  92, 176 }, /* base[ 7] */
    { 23,  96, 256, 20, 20, 152, 204 }, /* base[ 8] */
    /* Map 24 (Hebei): 12 bases (3-faction Blue/Red/Yellow natively supported!) */
    { 24, 284,  68, 24, 32,  36,  32 }, /* base[ 0] Ye Castle Inner Keep */
    { 24, 416, 104, 20, 20, 144,  92 }, /* base[ 1] */
    { 24, 308, 124, 20, 20, 196,  92 }, /* base[ 2] */
    { 24, 360, 116, 20, 20,  56, 112 }, /* base[ 3] */
    { 24, 328, 124, 20, 20, 108, 112 }, /* base[ 4] */
    { 24, 396, 104, 20, 20,  32, 156 }, /* base[ 5] */
    { 24, 476, 120, 20, 20, 160, 160 }, /* base[ 6] */
    { 24, 396, 124, 20, 20, 196, 168 }, /* base[ 7] */
    { 24, 368,  24, 32, 32, 112, 192 }, /* base[ 8] Cao Cao Main Camp */
    { 24, 380, 132, 12,  4,  60, 148 }, /* base[ 9] Gate */
    { 24, 492, 140,  4, 12, 100, 160 }, /* base[10] Gate */
    { 24, 348, 132, 12,  4,  60, 180 }, /* base[11] Gate */
    /* Map 25 (Tongguan): 9 bases */
    { 25, 480,   0, 32, 32, 256,  32 }, /* base[ 0] NE Main Camp */
    { 25, 392, 232, 20, 20, 204,  64 }, /* base[ 1] */
    { 25, 340, 236, 20, 20, 248,  80 }, /* base[ 2] */
    { 25, 320, 228, 20, 20,  56, 104 }, /* base[ 3] */
    { 25, 372, 220, 20, 20, 220, 104 }, /* base[ 4] */
    { 25, 484, 228, 20, 20,  88, 112 }, /* base[ 5] */
    { 25, 404, 104, 32, 32,  64, 188 }, /* base[ 6] Tongguan Fortress Inner Court */
    { 25, 380, 148,  4, 12, 208,  32 }, /* base[ 7] Gate */
    { 25, 500, 104, 12,  4, 276,  84 }, /* base[ 8] Gate */
    /* Map 26 (Ruxukou): 9 bases */
    { 26, 340,  44, 32, 32,  88,  48 }, /* base[ 0] Wei Main Camp */
    { 26, 464, 164, 20, 20, 164,  72 }, /* base[ 1] */
    { 26, 484, 164, 20, 20,  32,  80 }, /* base[ 2] */
    { 26, 444, 164, 20, 20, 176, 128 }, /* base[ 3] */
    { 26, 276, 156, 20, 20,  44, 164 }, /* base[ 4] */
    { 26, 380, 172, 20, 20, 136, 184 }, /* base[ 5] */
    { 26, 256, 156, 20, 20,  84, 188 }, /* base[ 6] */
    { 26, 328, 160, 20, 20, 112, 236 }, /* base[ 7] */
    { 26, 256,  36, 32, 32,  56, 256 }, /* base[ 8] Wu Main Camp */
    /* Map 27 (Jieting): 13 bases (P5.1 solid white masks matching PS2 area27 & MMAP[27]) */
    { 27, 324,   4, 32, 32, 240,  44 }, /* base[ 0] NE Main Camp (Wei) */
    { 27, 324,  40, 20, 20, 160,  48 }, /* base[ 1] North Center */
    { 27, 348,  40, 20, 20,  68,  64 }, /* base[ 2] NW Valley */
    { 27, 360,   4, 32, 32, 212,  96 }, /* base[ 3] East Fortress */
    { 27, 372,  40, 20, 20, 140, 108 }, /* base[ 4] Central North */
    { 27, 396,  40, 20, 20,  64, 160 }, /* base[ 5] West River Bank */
    { 27, 420,  40, 20, 20, 192, 160 }, /* base[ 6] East Valley */
    { 27, 444,  40, 20, 20, 132, 184 }, /* base[ 7] Central South */
    { 27, 324,  64, 20, 20,  76, 200 }, /* base[ 8] SW Mid-Slope */
    { 27, 348,  64, 20, 20, 148, 232 }, /* base[ 9] South Center */
    { 27, 372,  64, 20, 20, 232, 232 }, /* base[10] SE Base */
    { 27, 396,   4, 32, 32,  32, 256 }, /* base[11] SW Hilltop (Ma Su / Shu Main Camp) */
    { 27, 396,  64, 20, 20, 108, 256 }, /* base[12] South Open Supply Base */
    /* Map 28 (Emp1): 9 bases */
    { 28, 288,  56, 32, 32,  32,  32 }, { 28, 492, 100, 20, 20, 108,  32 },
    { 28, 400,  32, 32, 32, 192,  32 }, { 28, 256, 104, 20, 20, 124, 108 },
    { 28, 332,  44, 32, 32,  32, 192 }, { 28, 276, 104, 20, 20, 112, 204 },
    { 28, 364, 108, 20, 20, 204, 204 }, { 28, 344, 108, 20, 20,  44, 104 },
    { 28, 460, 104, 20, 20, 168, 108 },
    /* Map 29 (Emp2): 12 bases */
    { 29, 492, 196, 20, 20,  32,  32 }, { 29, 388, 216, 20, 20,  60,  96 },
    { 29, 432, 120, 32, 32, 128,  64 }, { 29, 276, 220, 20, 20, 204,  48 },
    { 29, 452, 216, 20, 20,  48, 156 }, { 29, 288,  44, 20, 20, 124, 172 },
    { 29, 408, 212, 20, 20, 172, 128 }, { 29, 256,  84, 32, 32, 192, 256 },
    { 29, 492, 216, 20, 20, 204, 192 }, { 29, 256, 220, 20, 20,  92, 208 },
    { 29, 328, 208, 20, 20, 148, 232 }, { 29, 432,  88, 32, 32,  32, 256 },
    /* Map 30 (Emp3): 8 bases */
    { 30, 456, 132, 20, 20,  48,  48 }, { 30, 476,   0, 32, 32, 192,  32 },
    { 30, 364, 132, 20, 20, 140,  80 }, { 30, 316, 136, 20, 20,  64, 128 },
    { 30, 476,  32, 32, 32, 160, 128 }, { 30, 412,  36, 32, 32,  32, 192 },
    { 30, 384, 136, 20, 20, 112, 204 }, { 30, 436, 132, 20, 20, 192, 188 },
    /* Map 31 (Emp4): 9 bases */
    { 31, 276, 156, 20, 20,  40,  52 }, { 31, 256, 148, 20, 20,  96,  48 },
    { 31, 328,  96, 32, 32, 184,  44 }, { 31, 348, 156, 20, 20,  48, 140 },
    { 31, 256,  72, 32, 32, 112, 112 }, { 31, 300, 152, 20, 20, 160, 108 },
    { 31, 296,  68, 32, 32,  32, 192 }, { 31, 456, 144, 20, 20, 128, 204 },
    { 31, 396, 152, 20, 20, 204, 172 },
    /* Map 32 (Emp5_NM): 9 bases */
    { 32, 256, 156, 20, 20,  80,  32 }, { 32, 492, 144, 20, 20, 176,  32 },
    { 32, 412, 144, 20, 20,  32,  76 }, { 32, 432, 144, 20, 20, 140,  92 },
    { 32, 300, 152, 20, 20, 204, 108 }, { 32, 452, 148, 20, 20,  32, 160 },
    { 32, 384, 148, 20, 20, 108, 144 }, { 32, 472, 144, 20, 20,  76, 204 },
    { 32, 364, 144, 20, 20, 156, 204 },
    /* Map 33 (Emp6): 10 bases */
    { 33, 472, 156, 20, 20,  32,  32 }, { 33, 420, 160, 20, 20, 128,  32 },
    { 33, 336,  80, 32, 32, 192,  32 }, { 33, 308, 156, 20, 20,  32, 124 },
    { 33, 284,  88, 20, 20,  92, 108 }, { 33, 368, 164, 20, 20, 128, 112 },
    { 33, 348, 164, 20, 20, 204, 108 }, { 33, 452, 156, 20, 20, 188, 156 },
    { 33, 468,  76, 32, 32,  32, 192 }, { 33, 328, 156, 20, 20, 112, 204 },
    /* Map 34 (Emp7): 10 bases */
    { 34, 452, 128, 20, 20,  44,  44 }, { 34, 400, 124, 20, 20, 116,  72 },
    { 34, 472, 128, 20, 20, 172,  32 }, { 34, 396,  32, 32, 32, 256,  32 },
    { 34, 360, 132, 20, 20,  76, 120 }, { 34, 340, 132, 20, 20, 156, 124 },
    { 34, 380, 124, 20, 20, 220, 140 }, { 34, 492, 128, 20, 20, 264, 144 },
    { 34, 428,  32, 32, 32,  32, 192 }, { 34, 380, 144, 20, 20, 148, 200 },
};

/* ============================================================================
 * Helper: Patch a 32-bit absolute address immediate inside a verified insn
 * ============================================================================ */

static int patch_imm32(uintptr_t insn_va, const uint8_t *expected, size_t len,
                       size_t imm_off, uint32_t new_val) {
    return cnt_patch_imm32_ex(insn_va, expected, len, imm_off, new_val, "map");
}

static int patch_jmp_rel32_masked(uintptr_t va, const uint8_t *expected, const uint8_t *mask,
                                  size_t patch_len, void *target) {
    if (patch_len < 5) return 0;
    if (!cnt_verify_masked(va, expected, mask, patch_len)) {
        SM5_LOGE("map", "byte mismatch at 0x%08X", (unsigned)va);
        return 0;
    }
    uint8_t buf[16];
    if (patch_len > sizeof(buf)) return 0;
    int32_t rel = (int32_t)((uintptr_t)target - (va + 5));
    buf[0] = 0xE9;
    memcpy(buf + 1, &rel, 4);
    for (size_t i = 5; i < patch_len; i++) buf[i] = 0x90;
    return cnt_write_bytes(va, buf, patch_len, "map");
}

static int patch_jmp_rel32(uintptr_t va, const uint8_t *expected, size_t patch_len, void *target) {
    return patch_jmp_rel32_masked(va, expected, NULL, patch_len, target);
}

/* ============================================================================
 * Naked x86 Inline-Call Remapper Generators (M-H2..M-H15)
 * ============================================================================ */

#define DEF_ADD_REMAP(NAME, REG, STOCK_BASE, VIRT_BASE) \
    static void __attribute__((naked)) NAME(void) { \
        __asm__ __volatile__ ( \
            "cmp " #REG ", 23\n\t" \
            "jb 1f\n\t" \
            "add " #REG ", %c0\n\t" \
            "ret\n\t" \
            "1:\n\t" \
            "add " #REG ", %c1\n\t" \
            "add " #REG ", dword ptr [_g_map_link_id_delta]\n\t" \
            "ret\n\t" \
            :: "i"(VIRT_BASE), "i"(STOCK_BASE) \
        ); \
    }

/* Precondition: DST != SRC (all 14 instantiations satisfy DST != SRC). */
#define DEF_LEA_REMAP(NAME, DST, SRC, STOCK_BASE, VIRT_BASE) \
    static void __attribute__((naked)) NAME(void) { \
        __asm__ __volatile__ ( \
            "cmp " #SRC ", 23\n\t" \
            "jb 1f\n\t" \
            "lea " #DST ", [" #SRC " + %c0]\n\t" \
            "ret\n\t" \
            "1:\n\t" \
            "mov " #DST ", dword ptr [_g_map_link_id_delta]\n\t" \
            "lea " #DST ", [" #SRC " + " #DST " + %c1]\n\t" \
            "ret\n\t" \
            :: "i"(VIRT_BASE), "i"(STOCK_BASE) \
        ); \
    }

/* Inline archive size read: mov DST, [eax + ecx*4 + DISP + g_map_arch_disp_delta], ecx = 5 * map_id.
 * Precondition: DST != eax (all 3 instantiations use edi/esi/edx). */
#define DEF_ARCH_SIZE_REMAP(NAME, DST, STOCK_DISP, VIRT_DISP) \
    static void __attribute__((naked)) NAME(void) { \
        __asm__ __volatile__ ( \
            "cmp ecx, 115\n\t" \
            "jb 1f\n\t" \
            "mov " #DST ", dword ptr [eax + ecx*4 + %c0]\n\t" \
            "ret\n\t" \
            "1:\n\t" \
            "push eax\n\t" \
            "add eax, dword ptr [_g_map_arch_disp_delta]\n\t" \
            "mov " #DST ", dword ptr [eax + ecx*4 + %c1]\n\t" \
            "pop eax\n\t" \
            "ret\n\t" \
            :: "i"(VIRT_DISP), "i"(STOCK_DISP) \
        ); \
    }

/* M-H2: area (ecx + 177 -> 2200) */
DEF_ADD_REMAP(stub_mh2_area, ecx, 177, VID_AREA_BASE)
/* M-H3: alg (eax + 251 -> 2320) */
DEF_ADD_REMAP(stub_mh3_alg, eax, 251, VID_ALG_BASE)
/* M-H4: cell 5 families (edi -> eax/ecx/edx) */
DEF_LEA_REMAP(stub_mh4_noenter, eax, edi, 640, VID_CELL_NOENTER_BASE)
DEF_LEA_REMAP(stub_mh4_souka,   ecx, edi, 686, VID_CELL_SOUKA_BASE)
DEF_LEA_REMAP(stub_mh4_burned,  edx, edi, 709, VID_CELL_BURNED_BASE)
DEF_LEA_REMAP(stub_mh4_slope,   eax, edi, 734, VID_CELL_SLOPE_BASE)
DEF_LEA_REMAP(stub_mh4_step,    ecx, edi, 759, VID_CELL_STEP_BASE)
/* M-H5: Opl2 / Opl2w */
DEF_ADD_REMAP(stub_mh5_opl2,  eax, 456, VID_OPL2_BASE)
DEF_ADD_REMAP(stub_mh5_opl2w, eax, 479, VID_OPL2W_BASE)
/* M-H6: Coll */
DEF_ADD_REMAP(stub_mh6_coll, eax, 502, VID_COLL_BASE)
/* M-H7: ModelH/M/L/C/R */
DEF_ADD_REMAP(stub_mh7_modH, esi, 318, VID_MODEL_H_BASE)
DEF_ADD_REMAP(stub_mh7_modM, esi, 341, VID_MODEL_M_BASE)
DEF_ADD_REMAP(stub_mh7_modL, esi, 364, VID_MODEL_L_BASE)
DEF_ADD_REMAP(stub_mh7_modC, esi, 387, VID_MODEL_C_BASE)
DEF_ADD_REMAP(stub_mh7_modR, esi, 410, VID_MODEL_R_BASE)
/* M-H8: Model.g1t / gnd.g1t / low.g1t */
DEF_LEA_REMAP(stub_mh8_modg1t, ecx, edi, 433, VID_MODEL_G1T_BASE)
DEF_LEA_REMAP(stub_mh8_gndg1t, ecx, edi, 571, VID_GND_G1T_BASE)
DEF_LEA_REMAP(stub_mh8_lowg1t, ecx, edi, 594, VID_LOW_G1T_BASE)
/* M-H9: stage.sdf + inline size */
DEF_ARCH_SIZE_REMAP(stub_mh9_gnd_sz, edi, 0x2B44, 0xD9E0)
DEF_ADD_REMAP(stub_mh9_gnd_id, esi, 525, VID_GND_SDF_BASE)
/* M-H10: far.g1t + far.sdf + inline size */
DEF_ARCH_SIZE_REMAP(stub_mh10_farg1t_sz, esi, 0x3274, 0xE660)
DEF_ADD_REMAP(stub_mh10_farg1t_id, ecx, 617, VID_FAR_G1T_BASE)
DEF_ADD_REMAP(stub_mh10_farsdf_id, esi, 548, VID_FAR_SDF_BASE)
/* M-H11: Act + inline size */
DEF_LEA_REMAP(stub_mh11_act_id, eax, esi, 877, VID_ACT_BASE)
DEF_ARCH_SIZE_REMAP(stub_mh11_act_sz, edx, 0x46C4, 0x108C0)
/* M-H12: WinCamera */
DEF_ADD_REMAP(stub_mh12_wincam, eax, 1540, VID_WINCAM_BASE)
/* M-H13: Briefing 5 families */
DEF_LEA_REMAP(stub_mh13_gndg1t,  ecx, esi, 841, VID_BRIEF_GND_G1T)
DEF_LEA_REMAP(stub_mh13_baseg1t, ecx, esi, 823, VID_BRIEF_BASE_G1T)
DEF_LEA_REMAP(stub_mh13_gndbin,  ecx, esi, 805, VID_BRIEF_GND_BIN)
DEF_LEA_REMAP(stub_mh13_basebin, ecx, esi, 787, VID_BRIEF_BASE_BIN)
DEF_ADD_REMAP(stub_mh13_height,  eax, 859, VID_BRIEF_HEIGHT)
/* M-H15: sndstg */
DEF_LEA_REMAP(stub_mh15_sndstg, esi, eax, 900, VID_SNDSTG_BASE)

/* ---- M-H13: Briefing gates (valid iff map <= 17 || (map >= 23 && map <= 34)) ---- */

/* Replaces 0x48BA13 (9B): cmp esi, 11h; mov [edi+4340h], esi; followed by ja 0x48BA00 */
static void __attribute__((naked)) stub_mh13_gate_init(void) {
    __asm__ __volatile__ (
        "mov dword ptr [edi + 0x4340], esi\n\t"
        "cmp esi, 17\n\t"
        "jbe 1f\n\t"
        "cmp esi, 23\n\t"
        "jb 2f\n\t"
        "cmp esi, 34\n\t"
        "jbe 1f\n\t"
        "2:\n\t"
        /* Invalid (18..22 or >=35): set CF=0, ZF=0 so caller `ja` is taken */
        "cmp esi, 17\n\t"
        "ret\n\t"
        "1:\n\t"
        /* Valid: set ZF=1, CF=0 so caller `ja` is NOT taken */
        "cmp esp, esp\n\t"
        "ret\n\t"
    );
}

/* Replaces 0x48CFB1 (5B): cmp esi, 11h; ja 0x48CFEF (valid -> 0x48CFB6, invalid -> 0x48CFEF) */
static void __attribute__((naked)) stub_mh13_gate_models(void) {
    __asm__ __volatile__ (
        "cmp esi, 17\n\t"
        "jbe 1f\n\t"
        "cmp esi, 23\n\t"
        "jb 2f\n\t"
        "cmp esi, 34\n\t"
        "jbe 1f\n\t"
        "2:\n\t"
        "jmp dword ptr [_g_map_va_mh13_gate2_skp]\n\t"
        "1:\n\t"
        "jmp dword ptr [_g_map_va_mh13_gate2_ok]\n\t"
    );
}

/* Replaces 0x48BF6E (9B): cmp eax, 7; jnz 0x48CA59 inside RG_BriefingMap_SubmitSceneModels_S214.
 * Adds S25 (map 25, Tongguan) dynamic ship fleet sub-model [1] gated by n_state_3C0 bit 1
 * (ACT 9 sets bit 1 -> show ships; ACT 8 clears bit 1 -> hide ships; matches PS2 sub_18E830). */
static void __attribute__((naked)) stub_mh13_s25_brief_ships(void) {
    __asm__ __volatile__ (
        "cmp eax, 7\n\t"
        "je 1f\n\t"
        "cmp eax, 25\n\t"
        "jne 2f\n\t"
        "cmp dword ptr [ebp+0x4330], 2\n\t"
        "jb 2f\n\t"
        "mov edx, dword ptr [_g_map_dat_gimmick_ptr]\n\t"
        "mov edx, dword ptr [edx]\n\t"
        "test edx, edx\n\t"
        "jz 2f\n\t"
        "add edx, dword ptr [_g_map_sluice_flag_off]\n\t"
        "test byte ptr [edx], 2\n\t"
        "jz 2f\n\t"
        "jmp dword ptr [_g_map_va_mh13_s25_ship]\n\t"
        "1:\n\t"
        "jmp dword ptr [_g_map_va_mh13_s25_ok]\n\t"
        "2:\n\t"
        "jmp dword ptr [_g_map_va_mh13_s25_skp]\n\t"
    );
}

/* ---- M-H14: MiniMap lazy offset copy (post-CRT init!) + mmNN.lzp remap ---- */

static void __cdecl __attribute__((used)) port_mm_copy_offsets_once(void) {
    if (InterlockedCompareExchange(&g_mm_off_copied, 1, 0) == 0) {
        /* 0x766668 is populated by CRT static init 0x6DB373 well before first battle.
         * Only copy stock [0..271]; extended [272..389] are pre-populated by content_map_install. */
        memcpy(g_mm_off_ext, (const void *)g_va.map.dat_mm_off_stock, MM_STOCK_UV_COUNT * sizeof(mm_offset_xy_t));
        SM5_LOGD("map",  "map: MiniMap offset table (0x766668 -> %p) latched (%u stock + %u ext)",
                  (void *)g_mm_off_ext, (unsigned)MM_STOCK_UV_COUNT, (unsigned)(MM_EXT_UV_COUNT - MM_STOCK_UV_COUNT));
    }
}

/* Replaces 0x561CFC (5B): add eax, 9Ah */
static void __attribute__((naked)) stub_mh14_minimap(void) {
    __asm__ __volatile__ (
        "cmp dword ptr [_g_mm_off_copied], 0\n\t"
        "jne 1f\n\t"
        "pushad\n\t"
        "call _port_mm_copy_offsets_once\n\t"
        "popad\n\t"
        "1:\n\t"
        "cmp eax, 23\n\t"
        "jb 2f\n\t"
        "add eax, %c0\n\t"
        "ret\n\t"
        "2:\n\t"
        "add eax, 154\n\t"
        "add eax, dword ptr [_g_map_link_id_delta]\n\t"
        "ret\n\t"
        :: "i"(VID_MINIMAP_BASE)
    );
}

/* ---- M-T3: SkyGroup 0x49C2F0 replacement (__usercall @<eax>(int map_id@<eax>)) ---- */

static void __attribute__((naked)) stub_mt3_sky_group(void) {
    __asm__ __volatile__ (
        "mov dword ptr [_g_stat_last_sky_query], eax\n\t" /* map_last_sky_query */
        "cmp eax, 35\n\t"
        "jae 1f\n\t"
        "movzx eax, byte ptr [_k_sky_group_35 + eax]\n\t"
        "ret\n\t"
        "1:\n\t"
        "xor eax, eax\n\t"
        "ret\n\t"
    );
}

/* ---- M-T5: WeatherSlot (0x59938D, 10B) & Footstep/Splash (0x5928E0, 9B) ---- */

/* Replaces 0x59938D..0x599396: cmp eax, 16h; pop esi; ja 0x5993A6; mov eax, [esp+eax*4+4] */
static void __attribute__((naked)) stub_mt5_weather_slot(void) {
    __asm__ __volatile__ (
        "pop esi\n\t"
        "cmp eax, 35\n\t"
        "jae 1f\n\t"
        "mov eax, dword ptr [_k_weather_slot_35 + eax*4]\n\t"
        "jmp dword ptr [_g_map_va_mt5_w_ok]\n\t"
        "1:\n\t"
        "jmp dword ptr [_g_map_va_mt5_w_oob]\n\t"
    );
}

/* Replaces 0x5928E0..0x5928E8: cmp eax, 16h; ja 0x592A3A */
static void __attribute__((naked)) stub_mt5_footstep_splash(void) {
    __asm__ __volatile__ (
        "cmp eax, 23\n\t"
        "jb 1f\n\t"                  /* stock 0..22 -> vanilla path @ 0x5928E9 */
        "cmp eax, 35\n\t"
        "jae 2f\n\t"                 /* >= 35 -> skip remap @ 0x592A3A */
        /* Extended map 23..34: ebx = n_effect_id */
        "cmp ebx, 14\n\t"
        "jl 2f\n\t"
        "cmp ebx, 16\n\t"
        "jle 3f\n\t"                 /* footstep 14..16 */
        "cmp ebx, 25\n\t"
        "jne 2f\n\t"
        /* Splash (effect 25): check k_splash_35[eax] */
        "cmp byte ptr [_k_splash_35 + eax], 0\n\t"
        "jne 4f\n\t"                 /* allowed -> LABEL_9 @ 0x592A43 */
        "xor al, al\n\t"             /* blocked -> return 0 @ epilogue 0x592D43 */
        "jmp dword ptr [_g_map_va_mt5_fs_ret0]\n\t"
        "3:\n\t"
        "movzx ebx, byte ptr [_k_footstep_35 + eax]\n\t"
        "2:\n\t"
        "jmp dword ptr [_g_map_va_mt5_fs_ret]\n\t"
        "4:\n\t"
        "jmp dword ptr [_g_map_va_mt5_fs_ok]\n\t"
        "1:\n\t"
        "jmp dword ptr [_g_map_va_mt5_fs_next]\n\t"
    );
}

/* ---- M-T7: Externalized 35-map gimmickpac.bin (0x5411F0 & 0x5412B4) ---- */

typedef void *(__thiscall *fn_load_entry_t)(void *arch, uint32_t id, void *dst, uint32_t off, uint32_t max_b);
typedef void  (__cdecl *fn_free_global_t)(void *ptr);

static void __stdcall port_gimmickpac_load_all_35(uint8_t *p_dst_vanilla) {
    if (!g_va.vfs.dat_linkdata_arch_ptr || !g_va.vfs.fn_load_entry) {
        SM5_LOGE("map", "gimmickpac (#16): missing VFS archive/LoadEntry VAs");
        return;
    }
    void *arch = *(void *volatile *)g_va.vfs.dat_linkdata_arch_ptr;
    if (!arch) arch = (void *)g_va.vfs.dat_linkdata_arch_stat;
    if (!arch) {
        SM5_LOGE("map", "gimmickpac (#16): archive pointer is NULL");
        return;
    }

    uint32_t gim_id = sm5_exe_remap_tw_entry_id(16u);
    fn_load_entry_t fn_load = (fn_load_entry_t)g_va.vfs.fn_load_entry;
    uint8_t *buf = (uint8_t *)fn_load(arch, gim_id, NULL, 0u, 0u);
    if (!buf) {
        SM5_LOGE("map", "gimmickpac (#%u) LoadEntry returned NULL", gim_id);
        return;
    }

    uint32_t n = *(const uint32_t *)buf;
    if (n > 35u) n = 35u;
    memset(g_gimmickpac_ext, 0, sizeof(g_gimmickpac_ext));

    const uint32_t *tbl = (const uint32_t *)(buf + 4);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t off = tbl[i * 2];
        uint32_t sz  = tbl[i * 2 + 1];
        if (sz > 1720u) sz = 1720u;
        memcpy(g_gimmickpac_ext[i], buf + off, sz);
        if (i < 23u && p_dst_vanilla) {
            memcpy(p_dst_vanilla + i * 1720u, buf + off, sz);
        }
    }

    /* Populate unused vanilla gimmickpac slots needed by upgraded PS2 Special scenarios
     * (zero impact on stock PC scenarios which never reference Map 7[31..34] or Map 14[5]):
     *   - Map 7 (Chibi) [31..33] -> S07-Act[0, 2, 4] (Group 0/1/2 Fire OFF for 16sn EV[90])
     *   - Map 7 (Chibi) [34]     -> NO-OP (0xFF, for PS2 A570[19] duplicate docked Cao Cao ship)
     *   - Map 14 (Hanzhong) [5]  -> S14-Act[0] (Hide rockslide barrier at EV[0] for 35/36/37sn) */
    if (n > 7u) {
        static const uint8_t k_m7_off_acts[3] = { 0u, 2u, 4u };
        for (uint32_t k = 0; k < 3u; k++) {
            uint8_t *rec = g_gimmickpac_ext[7] + (31u + k) * 43u;
            memset(rec, 0xFF, 43u);
            rec[0] = k_m7_off_acts[k];
        }
        memset(g_gimmickpac_ext[7] + 34u * 43u, 0xFF, 43u);
    }
    if (n > 14u) {
        uint8_t *rec = g_gimmickpac_ext[14] + 5u * 43u;
        memset(rec, 0xFF, 43u);
        rec[0] = 0u; /* S14-Act[0]: 'H' slot=0 mode=1 (hide rockslide blockage) */
    }

    g_gimmickpac_loaded = 1u;
    g_stat_gimmickpac_loaded = 1u;
    SM5_LOGD("map",  "map: gimmickpac (#16) loaded %u stages into g_gimmickpac_ext (23 mirrored to vanilla)",
              (unsigned)n);

    if (g_va.vfs.fn_blockheap_free) {
        ((fn_free_global_t)g_va.vfs.fn_blockheap_free)(buf);
    }
}

/* Replaces 0x5412B4 (5B): imul esi, 2Bh; add esi, edi */
static void __attribute__((naked)) stub_mt7_gimmick_addr(void) {
    __asm__ __volatile__ (
        "imul esi, esi, 43\n\t"
        "cmp dword ptr [_g_gimmickpac_loaded], 0\n\t"
        "jne 1f\n\t"
        "add esi, edi\n\t"
        "ret\n\t"
        "1:\n\t"
        "add esi, offset _g_gimmickpac_ext\n\t"
        "ret\n\t"
    );
}

/* M-T10 mode 2 helper: linear-interpolate exact sloped river surface height from WPRF v1
 * profile stored in Opl2w CFervr tail (*(RVG_CFervrPtr + 4) @ 0x0075D4AC).
 * Returns 1 and writes *p_out_height on success; returns 0 to fall back to 0x004853BA. */
uint8_t __cdecl __attribute__((used))
content_map_sample_water_profile(const float *p_pos, float *p_out_height) {
    uintptr_t fervr_va;
    uintptr_t prof_va;
    const port_water_profile_z_t *prof;
    float fz;
    uint32_t max_idx;
    uint32_t i0;
    float frac;

    if (!p_pos || !p_out_height || !g_va.map.dat_fervr_ptr) return 0u;
    fervr_va = *(const volatile uintptr_t *)(uintptr_t)g_va.map.dat_fervr_ptr;
    if (!sm5_is_valid_ptr((const void *)fervr_va)) return 0u;
    prof_va = *(const volatile uintptr_t *)(fervr_va + 4u);
    if (!sm5_is_valid_ptr((const void *)prof_va)) return 0u;

    prof = (const port_water_profile_z_t *)prof_va;
    if (prof->magic != PORT_WATER_PROFILE_MAGIC ||
        prof->version != PORT_WATER_PROFILE_VER ||
        prof->count < 2u || prof->count > 4096u ||
        !(prof->inv_z_step > 0.0f)) {
        return 0u;
    }

    fz = (p_pos[2] - prof->z_origin) * prof->inv_z_step;
    if (fz <= 0.0f) {
        *p_out_height = prof->y[0];
        return 1u;
    }
    max_idx = prof->count - 1u;
    if (fz >= (float)max_idx) {
        *p_out_height = prof->y[max_idx];
        return 1u;
    }
    i0 = (uint32_t)fz;
    if (i0 >= max_idx) {
        *p_out_height = prof->y[max_idx];
        return 1u;
    }
    frac = fz - (float)i0;
    *p_out_height = prof->y[i0] + frac * (prof->y[i0 + 1u] - prof->y[i0]);
    return 1u;
}

/* M-T10: Replaces 0x485392 (5B): cmp eax, 6; jz 0x4853BA (RG_Water_SampleSurfaceHeight_S209)
 * Register contract at 0x485392: eax=map_id, esi=p_pos, edi=p_out_height, [esp]=retaddr.
 * Note: vanilla 0x485360..0x4853D0 uses x87 only (0 XMM instructions, 15 direct callers), so
 * LTCG callers may hold live XMM across the call; preserve ecx/edx + xmm0..xmm7 on WPRF branch 3
 * while keeping vanilla paths 1/2 at 0 XMM overhead. */
static void __attribute__((naked)) stub_mt10_var_water(void) {
    __asm__ __volatile__ (
        "cmp eax, 35\n\t"
        "jae 1f\n\t"
        "movzx edx, byte ptr [_k_var_water_35 + eax]\n\t"
        "cmp dl, 1\n\t"
        "je 2f\n\t"
        "cmp dl, 2\n\t"
        "je 3f\n\t"
        "1:\n\t"
        "jmp dword ptr [_g_map_va_mt10_w_flat]\n\t"
        "2:\n\t"
        "jmp dword ptr [_g_map_va_mt10_w_hit]\n\t"
        "3:\n\t"
        "push ecx\n\t"
        "push edx\n\t"
        SM5_ASM_SAVE_XMM
        "push edi\n\t"
        "push esi\n\t"
        "call _content_map_sample_water_profile\n\t"
        "add esp, 8\n\t"
        SM5_ASM_RESTORE_XMM
        "pop edx\n\t"
        "pop ecx\n\t"
        "test al, al\n\t"
        "jz 2b\n\t"
        "ret\n\t"
    );
}

/* ---- Optional ForceMap debug hook at 0x409F63 (RG_Stage_StartInit_R169) ---- */

typedef void *(__cdecl *fn_get_stage_rt_t)(void);
typedef uint32_t *(__cdecl *fn_get_gamedata_t)(void);
static uintptr_t g_orig_get_stage_rt = 0;
static uintptr_t g_orig_init_unit_slots_a = 0;

static void *__cdecl port_force_map_hook(void) {
    uint32_t *gd = ((fn_get_gamedata_t)g_va.vfs.fn_gamedata_get)();
    if (gd) {
        if (g_cfg_force_scenario >= 0 && g_cfg_force_scenario < 63) {
            uint32_t old_map  = gd[427];
            uint32_t old_scen = gd[428];
            uint32_t new_map  = (g_cfg_force_map >= 0 && g_cfg_force_map < (int)CONTENT_MAP_COUNT_EXT)
                ? (uint32_t)g_cfg_force_map
                : (uint32_t)(g_scen_map_resolver ? g_scen_map_resolver(g_cfg_force_scenario) : 0);
            gd[428] = (uint32_t)g_cfg_force_scenario;
            gd[427] = new_map;
            InterlockedIncrement(&g_stat_force_overrides);
            SM5_LOGI("map",  "scen: ForceScenario override scen %u -> %d | map %u -> %u",
                      (unsigned)old_scen, g_cfg_force_scenario,
                      (unsigned)old_map, (unsigned)new_map);
        } else if (g_cfg_force_map >= 0 && g_cfg_force_map < (int)CONTENT_MAP_COUNT_EXT) {
            uint32_t old_map = gd[427];
            uint32_t scen    = gd[428];
            gd[427] = (uint32_t)g_cfg_force_map;
            InterlockedIncrement(&g_stat_force_overrides);
            SM5_LOGI("map",  "map: ForceMap override map_id %u -> %d (scenario=%u)",
                      (unsigned)old_map, g_cfg_force_map, (unsigned)scen);
        }
    }
    return ((fn_get_stage_rt_t)g_orig_get_stage_rt)();
}

/* ForceMap-only init-time spawn sanitizer (wraps 0x42A3CF -> 0x4299E0 RG_StageCtx_InitUnitSlotsA_maybe).
 * When testing a new HD map (e.g. ForceMap=25 Tongguan) under an unrelated donor scenario (e.g. Yellow Turban),
 * donor commander spawn coords may land inside walls/void (rows_9216x6.angle_1 == 0), causing player spawn
 * fallback to (0,0) outer corner cliff! Relocating unwalkable donor spawns to the nearest 3x3-open area cell
 * makes ALL 12 HD maps (23..34) cleanly playable in ForceMap mode with zero normal-play overhead. */
static int port_cell_is_open_3x3(const uint8_t *grid, int cx, int cz) {
    if (cx < 1 || cx > 94 || cz < 1 || cz > 94) return 0;
    for (int dx = -1; dx <= 1; dx++) {
        for (int dz = -1; dz <= 1; dz++) {
            const uint8_t *cell = grid + 6u * (uint32_t)(96 * (cx + dx) + (cz + dz));
            if (cell[1] == 0u) return 0;
        }
    }
    return 1;
}

static int __stdcall port_force_map_sanitize_spawns_hook(uint8_t *p_stage_ctx) {
    typedef int (__stdcall *fn_init_slots_a_t)(uint8_t *);
    if (p_stage_ctx && g_cfg_force_map >= 0) {
        const uint8_t *grid = p_stage_ctx + 0x57CD8u; /* rows_9216x6[96*cx + cz], 6B/cell, +1=area_id */
        int relocated = 0;
        for (int i = 0; i < 36; i++) {
            int32_t *rec = (int32_t *)(p_stage_ctx + 212020u + (uint32_t)i * 132u);
            if (rec[1] == -1) continue; /* unused slot */
            int32_t sx = rec[9];
            int32_t sz = rec[10];
            int cx = sx / 1000;
            int cz = sz / 1000;
            int walkable = (sx >= 0 && sz >= 0 && cx >= 0 && cx < 96 && cz >= 0 && cz < 96 &&
                            grid[6u * (uint32_t)(96 * cx + cz) + 1u] != 0u);
            if (!walkable) {
                if (cx < 1) cx = 1; else if (cx > 94) cx = 94;
                if (cz < 1) cz = 1; else if (cz > 94) cz = 94;
                int found = 0, best_x = cx, best_z = cz;
                /* Pass 1: nearest 3x3 wide-open walkable cell */
                for (int r = 1; r < 96 && !found; r++) {
                    for (int dx = -r; dx <= r && !found; dx++) {
                        int nx = cx + dx;
                        if (nx < 1 || nx > 94) continue;
                        int step = (dx == -r || dx == r) ? 1 : (2 * r);
                        for (int dz = -r; dz <= r; dz += step) {
                            int nz = cz + dz;
                            if (port_cell_is_open_3x3(grid, nx, nz)) {
                                best_x = nx; best_z = nz; found = 1; break;
                            }
                        }
                    }
                }
                /* Pass 2 fallback: any single walkable cell */
                if (!found) {
                    for (int r = 1; r < 96 && !found; r++) {
                        for (int dx = -r; dx <= r && !found; dx++) {
                            int nx = cx + dx;
                            if (nx < 0 || nx >= 96) continue;
                            for (int dz = -r; dz <= r; dz++) {
                                int nz = cz + dz;
                                if (nz < 0 || nz >= 96) continue;
                                if (grid[6u * (uint32_t)(96 * nx + nz) + 1u] != 0u) {
                                    best_x = nx; best_z = nz; found = 1; break;
                                }
                            }
                        }
                    }
                }
                if (found) {
                    int32_t nx_w = best_x * 1000 + 500;
                    int32_t nz_w = best_z * 1000 + 500;
                    uint8_t area = grid[6u * (uint32_t)(96 * best_x + best_z) + 1u];
                    rec[9]  = nx_w;
                    rec[10] = nz_w;
                    relocated++;
                    if (relocated <= 4 || i == 0) {
                        SM5_LOGD("map",  "map: ForceMap relocated cmd[%d] spawn (%d,%d) -> (%d,%d) area=%u",
                                  i, (int)sx, (int)sz, (int)nx_w, (int)nz_w, (unsigned)area);
                    }
                }
            }
        }
        if (relocated > 0) {
            SM5_LOGI("map",  "map: ForceMap sanitized %d unwalkable donor spawns for map=%d",
                      relocated, g_cfg_force_map);
        }

        /* Also sanitize active factions' main_base row24 index (a_factions[f].n_param_20)
         * so RG_Base_AssignPosition / RG_Base_SpawnArrivalUnit never index rows_1100[128] OOB
         * on maps with fewer rows_24x2 entries (e.g. S30 has 8 valid entries). */
        const uint8_t *rows_24x2 = p_stage_ctx + 414936u; /* 24 x 2B, [2*r] = node_id (<128 valid) */
        int first_valid_r24 = -1;
        for (int r = 0; r < 24; r++) {
            if (rows_24x2[2 * r] < 128u) {
                first_valid_r24 = r;
                break;
            }
        }
        if (first_valid_r24 >= 0) {
            for (int f = 0; f < 3; f++) {
                uint8_t *fac = p_stage_ctx + 12u + (uint32_t)f * 220u;
                int32_t fac_name = *(int32_t *)(fac + 8u);
                int32_t r24_idx  = *(int32_t *)(fac + 32u); /* n_param_20 */
                if (fac_name >= 0 && fac_name < 20 && r24_idx >= 0 && r24_idx < 24 &&
                    rows_24x2[2 * r24_idx] >= 128u) {
                    *(int32_t *)(fac + 32u) = first_valid_r24;
                    SM5_LOGD("map",  "map: ForceMap remapped faction[%d] main_base row24 %d -> %d (node=%u)",
                              f, (int)r24_idx, first_valid_r24, (unsigned)rows_24x2[2 * first_valid_r24]);
                }
            }
        }
    }
    return ((fn_init_slots_a_t)g_orig_init_unit_slots_a)(p_stage_ctx);
}

/* M-H16 (M8.3 C1): Shooting platform (base_type == 1) recapture respawn hook at 0x005271C8
 * inside RG_Base_SpawnArrivalUnit_S240 (0x00527150). When a shooting platform with arrow
 * towers (n_tower_count > 0) changes hands and respawns its garrison, vanilla PC passes
 * a ground arrival node (p_spawn_pos != NULL) to RG_Commander_SpawnFromBase_S240 (0x00524960),
 * overriding all 4 tower archer spawns onto the ground. Passing (n_base_index, NULL, 0, 0x80u)
 * — identical to opening init RG_Base_SpawnAll_S240 @ 0x0052850C — spawns both the ground
 * garrison and all 4 tower archer squads directly on their reconstructed arrow towers. */
typedef void *(__cdecl *fn_spawn_from_base_t)(
    uint32_t n_base_index, float *p_spawn_pos, int n_angle, uint32_t n_unit_slot_or_0x80);
static uintptr_t g_orig_spawn_from_base = 0;

static void *__cdecl port_base_spawn_arrival_hook(
    uint32_t n_base_index, float *p_spawn_pos, int n_angle, uint32_t n_unit_slot_or_0x80)
{
    if (n_base_index < 20u && p_spawn_pos != NULL && g_va.map.dat_map_gimmick_ptr != 0u) {
        uint8_t *p_stage_ctx = *(uint8_t *const *)g_va.map.dat_map_gimmick_ptr;
        if (sm5_is_valid_ptr(p_stage_ctx)) {
            const sm5_content_offsets_t *co = &cnt_exe_profile()->content_offs;
            uint32_t base_stride = co->base_stride ? co->base_stride : 0x288u;
            uint32_t towers_off  = co->base_towers_off ? co->base_towers_off : 0x27Cu;
            const uint8_t *p_base = p_stage_ctx + 0x65508u + n_base_index * base_stride;
            uint32_t base_type = *(const uint32_t *)(p_base + 0xC4u);     /* RSG_Base648_R.n_base_type */
            uint32_t n_towers  = *(const uint32_t *)(p_base + towers_off);/* RSG_Base648_R.n_tower_count */
            if (base_type == 1u && n_towers > 0u) {
                return ((fn_spawn_from_base_t)g_orig_spawn_from_base)(n_base_index, NULL, 0, 0x80u);
            }
        }
    }
    return ((fn_spawn_from_base_t)g_orig_spawn_from_base)(
        n_base_index, p_spawn_pos, n_angle, n_unit_slot_or_0x80);
}

/* ============================================================================
 * Public Init: Populate Tables & Install All P2 Hooks / Patches
 * ============================================================================ */

int content_map_install(void) {
    const sm5_exe_profile_t *prof = cnt_exe_profile();
    g_map_dat_gimmick_ptr   = (uint32_t)g_va.map.dat_map_gimmick_ptr;
    g_map_link_id_delta     = sm5_exe_remap_tw_entry_id(154u) - 154u;
    g_map_arch_disp_delta   = g_map_link_id_delta * 20u;
    g_map_sluice_flag_off   = (prof && prof->content_offs.stage_sluice_flag_off)
                                  ? prof->content_offs.stage_sluice_flag_off : 0x6BBB4u;
    g_map_va_mh13_gate2_ok  = (uint32_t)g_va.map.va_mh13_gate2_ok;
    g_map_va_mh13_gate2_skp = (uint32_t)g_va.map.va_mh13_gate2_skip;
    g_map_va_mh13_s25_ok    = (uint32_t)g_va.map.va_mh13_s25_ok;
    g_map_va_mh13_s25_ship  = (uint32_t)g_va.map.va_mh13_s25_ship_ok;
    g_map_va_mh13_s25_skp   = (uint32_t)g_va.map.va_mh13_s25_skip;
    g_map_va_mt5_w_ok       = (uint32_t)g_va.map.va_mt5_weather_ok;
    g_map_va_mt5_w_oob      = (uint32_t)g_va.map.va_mt5_weather_oob;
    g_map_va_mt5_fs_next    = (uint32_t)g_va.map.va_mt5_footstep_next;
    g_map_va_mt5_fs_ret     = (uint32_t)g_va.map.va_mt5_footstep_ret;
    g_map_va_mt5_fs_ok      = (uint32_t)g_va.map.va_mt5_footstep_ok;
    g_map_va_mt5_fs_ret0    = (uint32_t)g_va.map.va_mt5_footstep_ret0;
    g_map_va_mt10_w_hit     = (uint32_t)g_va.map.va_mt10_water_hit;
    g_map_va_mt10_w_flat    = (uint32_t)g_va.map.va_mt10_water_flat;
    if (!g_cfg_enable) {
        SM5_LOGI("map",  "map: disabled via config (EnableMapExt=0)");
        return 1;
    }

    if (!g_va.map.dat_oplw_flag_23 || !g_va.map.dat_far_flag_23 ||
        !g_va.map.dat_qual_flag_23 || !g_va.map.dat_hq_flag_23 ||
        !g_va.map.dat_dist_mode_23 || !g_va.map.dat_sky_group_10 ||
        !g_va.map.dat_shadow_alpha_23 || !g_va.map.dat_brief_map_sz_23 ||
        !g_va.map.dat_castle_gate_pos || !g_va.map.dat_castle_gate_rects ||
        !g_va.map.dat_mm_layout_23 || !g_va.map.dat_mm_uv_stock ||
        !g_va.map.dat_map_gimmick_ptr) {
        SM5_LOGW("map", "skipping 35-map expansion (incomplete EXE profile VAs)");
        return 1;
    }

    /* 1. Copy stock PC 0..22 values verbatim from PE .data/.rdata into 35-map tables */
    memcpy(g_oplw_flag_35, (const void *)g_va.map.dat_oplw_flag_23, 23);
    memcpy(g_far_flag_35,  (const void *)g_va.map.dat_far_flag_23, 23);
    memcpy(g_qual_flag_35, (const void *)g_va.map.dat_qual_flag_23, 23);
    memcpy(g_hq_flag_35,   (const void *)g_va.map.dat_hq_flag_23, 23);
    memcpy(g_dist_mode_35, (const void *)g_va.map.dat_dist_mode_23, 23 * sizeof(uint32_t));

    /* Copy stock stg_env 0..9 in case already loaded; 0x49B7B0 will overwrite with all 11 */
    memcpy(g_sky_group_tbl_11, (const void *)g_va.map.dat_sky_group_10, 10 * 256);

    for (uint32_t i = 0; i < 35u; i++) {
        g_shadow_alpha_35[i] = (i < 23u) ? ((const float *)g_va.map.dat_shadow_alpha_23)[i] : 0.6f;
    }

    /* Copy stock briefing map sizes 0..17 verbatim from 0x00755C38 */
    memcpy(g_brief_map_size_35, (const void *)g_va.map.dat_brief_map_sz_23, 18 * 2 * sizeof(float));

    /* M-T19: Copy stock 0..22 CastleGate default positions (0x7183C0) & HUD rects (0x718700)
     * and populate 23..34 from PS2 Special (0x3AC5D0 / 0x3AC9C0) & PS3 Empires (0x6242F8 / 0x6247E4). */
    memset(g_castle_gate_pos_35, 0, sizeof(g_castle_gate_pos_35));
    memcpy(g_castle_gate_pos_35, (const void *)g_va.map.dat_castle_gate_pos, 23u * 36u);
    /* Map 24 (Hebei / Ye Castle Main Gate): PS2 X/Z + PS3 HD ground Y */
    g_castle_gate_pos_35[24][0][0] = 19500.0f;
    g_castle_gate_pos_35[24][0][1] =  3550.0f;
    g_castle_gate_pos_35[24][0][2] = 19919.0f;
    /* Map 25 (Tongguan West & East Gates): PS2 X/Z + PS3 HD ground Y */
    g_castle_gate_pos_35[25][0][0] = 16500.0f;
    g_castle_gate_pos_35[25][0][1] =  4100.0f;
    g_castle_gate_pos_35[25][0][2] = 40081.0f;
    g_castle_gate_pos_35[25][1][0] = 23500.0f;
    g_castle_gate_pos_35[25][1][1] =  4100.0f;
    g_castle_gate_pos_35[25][1][2] = 40081.0f;

    memcpy(g_castle_gate_rects_35, (const void *)g_va.map.dat_castle_gate_rects, 23u * 24u);
    for (uint32_t m = 23u; m < 35u; m++) {
        for (uint32_t g = 0; g < 3u; g++) {
            g_castle_gate_rects_35[m][g][0] = 0u;
            g_castle_gate_rects_35[m][g][1] = 0u;
            g_castle_gate_rects_35[m][g][2] = 10u;
            g_castle_gate_rects_35[m][g][3] = 10u;
        }
    }
    /* Map 24 (Hebei): g0 = Ye Castle Main Gate (12000..28000, 19000..28000) */
    g_castle_gate_rects_35[24][0][0] = 120u;
    g_castle_gate_rects_35[24][0][1] = 190u;
    g_castle_gate_rects_35[24][0][2] = 280u;
    g_castle_gate_rects_35[24][0][3] = 280u;
    /* Map 25 (Tongguan): g0 = West Gate (8000..20000, 35000..41000), g1 = East Gate (20000..32000, 35000..41000) */
    g_castle_gate_rects_35[25][0][0] =  80u;
    g_castle_gate_rects_35[25][0][1] = 350u;
    g_castle_gate_rects_35[25][0][2] = 200u;
    g_castle_gate_rects_35[25][0][3] = 410u;
    g_castle_gate_rects_35[25][1][0] = 200u;
    g_castle_gate_rects_35[25][1][1] = 350u;
    g_castle_gate_rects_35[25][1][2] = 320u;
    g_castle_gate_rects_35[25][1][3] = 410u;

    /* Copy stock MiniMapStageLayoutTable[0..22] & AtlasUV[0..271], append 23..34 + 106 base fill masks */
    memcpy(g_mm_layout_35, (const void *)g_va.map.dat_mm_layout_23, 23 * sizeof(mm_stage_layout_t));
    memcpy(g_mm_uv_ext,    (const void *)g_va.map.dat_mm_uv_stock, MM_STOCK_UV_COUNT * sizeof(mm_uv_rect_t));
    memset(g_mm_off_ext,   0, sizeof(g_mm_off_ext));
    {
        uint32_t uv_cur = MM_STOCK_UV_COUNT;
        for (uint32_t i = 0; i < 12u; i++) {
            uint32_t map_id = 23u + i;
            uint16_t w  = k_mm_dims_23_34[i][0];
            uint16_t h  = k_mm_dims_23_34[i][1];
            uint16_t tw = k_mm_dims_23_34[i][2];
            uint16_t th = k_mm_dims_23_34[i][3];

            uint32_t idx0 = uv_cur++;
            g_mm_uv_ext[idx0].tex_idx = 0u;
            g_mm_uv_ext[idx0].pad0    = 0u;
            g_mm_uv_ext[idx0].x       = 0u;
            g_mm_uv_ext[idx0].y       = 0u;
            g_mm_uv_ext[idx0].w       = w;
            g_mm_uv_ext[idx0].h       = h;
            g_mm_uv_ext[idx0].tex_w   = tw;
            g_mm_uv_ext[idx0].tex_h   = th;
            g_mm_off_ext[idx0].x      = 0.0f;
            g_mm_off_ext[idx0].y      = 0.0f;

            uint32_t idxB = uv_cur;
            uint32_t nB = 0u;
            for (uint32_t k = 0; k < MM_EXT_BASE_COUNT; k++) {
                if (k_mm_ext_bases[k].map_id == map_id && nB < 20u && uv_cur < MM_EXT_UV_COUNT) {
                    g_mm_uv_ext[uv_cur].tex_idx = 0u;
                    g_mm_uv_ext[uv_cur].pad0    = (uint16_t)(nB + 1u);
                    g_mm_uv_ext[uv_cur].x       = k_mm_ext_bases[k].ux;
                    g_mm_uv_ext[uv_cur].y       = k_mm_ext_bases[k].uy;
                    g_mm_uv_ext[uv_cur].w       = k_mm_ext_bases[k].uw;
                    g_mm_uv_ext[uv_cur].h       = k_mm_ext_bases[k].uh;
                    g_mm_uv_ext[uv_cur].tex_w   = tw;
                    g_mm_uv_ext[uv_cur].tex_h   = th;
                    g_mm_off_ext[uv_cur].x      = (float)k_mm_ext_bases[k].ox;
                    g_mm_off_ext[uv_cur].y      = (float)k_mm_ext_bases[k].oy;
                    uv_cur++;
                    nB++;
                }
            }

            uint32_t idxA = idxB;
            uint32_t nA   = 0u;
            if (map_id == 25u && uv_cur + 2u <= MM_EXT_UV_COUNT) {
                /* S25 Tongguan dynamic minimap overlays driven natively by n_state_3C0 (0x5623E0):
                 *   gate[0] (bit 0, ACT 6/7): 4x4 transparent dummy at (104,300)
                 *   gate[1] (bit 1, ACT 8/9): extracted PS3 HD SE river ship fleet (0,300 104x40 -> 180,180) */
                idxA = uv_cur;
                nA   = 2u;
                g_mm_uv_ext[uv_cur].tex_idx = 0u;
                g_mm_uv_ext[uv_cur].pad0    = 1u;
                g_mm_uv_ext[uv_cur].x       = 104u;
                g_mm_uv_ext[uv_cur].y       = 300u;
                g_mm_uv_ext[uv_cur].w       = 4u;
                g_mm_uv_ext[uv_cur].h       = 4u;
                g_mm_uv_ext[uv_cur].tex_w   = tw;
                g_mm_uv_ext[uv_cur].tex_h   = th;
                g_mm_off_ext[uv_cur].x      = 0.0f;
                g_mm_off_ext[uv_cur].y      = 0.0f;
                uv_cur++;

                g_mm_uv_ext[uv_cur].tex_idx = 0u;
                g_mm_uv_ext[uv_cur].pad0    = 2u;
                g_mm_uv_ext[uv_cur].x       = 0u;
                g_mm_uv_ext[uv_cur].y       = 300u;
                g_mm_uv_ext[uv_cur].w       = 104u;
                g_mm_uv_ext[uv_cur].h       = 40u;
                g_mm_uv_ext[uv_cur].tex_w   = tw;
                g_mm_uv_ext[uv_cur].tex_h   = th;
                g_mm_off_ext[uv_cur].x      = 180.0f;
                g_mm_off_ext[uv_cur].y      = 180.0f;
                uv_cur++;
            }

            g_mm_layout_35[map_id].nA   = nA; /* safe for a_gate_prims[5] */
            g_mm_layout_35[map_id].nB   = nB; /* exact map base count (<= 13 <= 20 a_marker_prims[20]) */
            g_mm_layout_35[map_id].idx0 = idx0;
            g_mm_layout_35[map_id].idxA = idxA;
            g_mm_layout_35[map_id].idxB = idxB;
            g_mm_layout_35[map_id].f_w  = (float)w;
            g_mm_layout_35[map_id].f_h  = (float)h;
        }
    }

    /* 2. M-T2: Relocate 5 rendering flag tables (7 verified disp32 patches) */
    {
        static const uint8_t e_oplw[] = { 0x38,0x9E, 0x48,0xFB,0x74,0x00 };
        static const uint8_t e_qual[] = { 0x38,0x9E, 0x78,0xFB,0x74,0x00 };
        static const uint8_t e_hq[]   = { 0x38,0x9E, 0x90,0xFB,0x74,0x00 };
        static const uint8_t e_dist[] = { 0x8B,0x34,0xB5, 0xA8,0xFB,0x74,0x00 };
        static const uint8_t e_far1[] = { 0x80,0xB9, 0x60,0xFB,0x74,0x00, 0x00 };
        static const uint8_t e_far2[] = { 0x80,0xBD, 0x60,0xFB,0x74,0x00, 0x00 };
        static const uint8_t e_far3[] = { 0x80,0xB8, 0x60,0xFB,0x74,0x00, 0x00 };
        if (!patch_imm32(g_va.map.va_mt2_sites[0], e_oplw, 6, 2, (uint32_t)(uintptr_t)g_oplw_flag_35) ||
            !patch_imm32(g_va.map.va_mt2_sites[1], e_qual, 6, 2, (uint32_t)(uintptr_t)g_qual_flag_35) ||
            !patch_imm32(g_va.map.va_mt2_sites[2], e_hq,   6, 2, (uint32_t)(uintptr_t)g_hq_flag_35)   ||
            !patch_imm32(g_va.map.va_mt2_sites[3], e_dist, 7, 3, (uint32_t)(uintptr_t)g_dist_mode_35) ||
            !patch_imm32(g_va.map.va_mt2_sites[4], e_far1, 7, 2, (uint32_t)(uintptr_t)g_far_flag_35)  ||
            !patch_imm32(g_va.map.va_mt2_sites[5], e_far2, 7, 2, (uint32_t)(uintptr_t)g_far_flag_35)  ||
            !patch_imm32(g_va.map.va_mt2_sites[6], e_far3, 7, 2, (uint32_t)(uintptr_t)g_far_flag_35))
            return 0;
    }

    /* 3. M-T3: SkyGroup 0x49C2F0 & stg_env 11-group table (0x49B87A + 4 refs) */
    {
        static const uint8_t e_skyfn[] = { 0x83,0xF8,0x16, 0x77,0x3D };
        static const uint8_t e_cmp10[] = { 0x83,0xF8,0x0A };
        static const uint8_t p_cmp11[] = { 0x83,0xF8,0x0B };
        static const uint8_t e_s0[]    = { 0xBE, 0x48,0xF1,0x74,0x00 };
        static const uint8_t e_s1[]    = { 0xBE, 0x48,0xF1,0x74,0x00 };
        static const uint8_t e_s2[]    = { 0xBF, 0x48,0xF1,0x74,0x00 };
        static const uint8_t e_s3[]    = { 0x81,0xC6, 0x48,0xF1,0x74,0x00 };
        uint32_t sky_va = (uint32_t)(uintptr_t)g_sky_group_tbl_11;
        if (!patch_jmp_rel32(g_va.map.va_mt3_sky_fn, e_skyfn, 5, (void *)stub_mt3_sky_group)) return 0;
        if (!cnt_verify_bytes(g_va.map.va_mt3_cmp10, e_cmp10, 3) || !cnt_write_bytes(g_va.map.va_mt3_cmp10, p_cmp11, 3, "map")) {
            SM5_LOGE("map", "M-T3 cmp10 patch failed at 0x%08X", (unsigned)g_va.map.va_mt3_cmp10);
            return 0;
        }
        if (!patch_imm32(g_va.map.va_mt3_refs[0], e_s0, 5, 1, sky_va) ||
            !patch_imm32(g_va.map.va_mt3_refs[1], e_s1, 5, 1, sky_va) ||
            !patch_imm32(g_va.map.va_mt3_refs[2], e_s2, 5, 1, sky_va) ||
            !patch_imm32(g_va.map.va_mt3_refs[3], e_s3, 6, 2, sky_va))
            return 0;
    }

    /* 4. M-T5: WeatherSlot & Footstep/Splash */
    {
        static const uint8_t e_wx[] = { 0x83,0xF8,0x16, 0x5E, 0x77,0x13, 0x8B,0x44,0x84,0x04 };
        static const uint8_t e_ft[] = { 0x83,0xF8,0x16, 0x0F,0x87,0x00,0x00,0x00,0x00 };
        static const uint8_t m_ft[] = { 0xFF,0xFF,0xFF, 0xFF,0xFF,0x00,0x00,0x00,0x00 };
        if (!patch_jmp_rel32(g_va.map.va_mt5_weather_slot, e_wx, 10, (void *)stub_mt5_weather_slot)) return 0;
        if (!patch_jmp_rel32_masked(g_va.map.va_mt5_footstep, e_ft, m_ft, 9, (void *)stub_mt5_footstep_splash)) return 0;
    }

    /* 5. M-T6: ShadowAlpha table relocation */
    {
        static const uint8_t e_sh[] = { 0xD9,0x04,0x85, 0x48,0x7C,0x71,0x00 };
        if (!patch_imm32(g_va.map.va_mt6_shadow_alpha, e_sh, 7, 3, (uint32_t)(uintptr_t)g_shadow_alpha_35))
            return 0;
    }

    /* 6. M-T7: Externalized gimmickpac[35][1720] (loader, live op 570, and deferred flush) */
    {
        static const uint8_t e_gload[] = { 0x6A,0xFF, 0x68,0x00,0x00,0x00,0x00 };
        static const uint8_t m_gload[] = { 0xFF,0xFF, 0xFF,0x00,0x00,0x00,0x00 };
        static const uint8_t e_gexec[] = { 0x6B,0xF6,0x2B, 0x03,0xF7 };
        if (!patch_jmp_rel32_masked(g_va.map.va_mt7_gimmick_load, e_gload, m_gload, 7, (void *)port_gimmickpac_load_all_35)) return 0;
        if (!cnt_verify_bytes(g_va.map.va_mt7_gimmick_exec1, e_gexec, 5) ||
            !cnt_install_inline_call(g_va.map.va_mt7_gimmick_exec1, 5, (void *)stub_mt7_gimmick_addr, "map") ||
            !cnt_verify_bytes(g_va.map.va_mt7_gimmick_exec2, e_gexec, 5) ||
            !cnt_install_inline_call(g_va.map.va_mt7_gimmick_exec2, 5, (void *)stub_mt7_gimmick_addr, "map"))
            return 0;
    }

    /* 7. M-H14: MiniMap table relocations (16 disp32 patches) + mmNN.lzp redirect */
    {
        uint32_t lay_va = (uint32_t)(uintptr_t)g_mm_layout_35;
        uint32_t uv0_va = (uint32_t)(uintptr_t)g_mm_uv_ext;
        uint32_t uv6_va = uv0_va + 6u;
        uint32_t ox_va  = (uint32_t)(uintptr_t)&g_mm_off_ext[0].x;
        uint32_t oy_va  = (uint32_t)(uintptr_t)&g_mm_off_ext[0].y;

        static const uint8_t e_lay[]   = { 0x8D,0x14,0x8D, 0xA8,0x4B,0x75,0x00 };
        static const uint8_t e_uv1[]   = { 0x81,0xC7, 0x70,0x60,0x71,0x00 };
        static const uint8_t e_uv2[]   = { 0x8D,0x80, 0x70,0x60,0x71,0x00 };
        static const uint8_t e_uv6[]   = { 0x81,0xC1, 0x76,0x60,0x71,0x00 };
        static const uint8_t e_ox1[]   = { 0x8B,0x04,0xDD, 0x68,0x66,0x76,0x00 };
        static const uint8_t e_ox2[]   = { 0xF3,0x0F,0x10,0x14,0xDD, 0x68,0x66,0x76,0x00 };
        static const uint8_t e_ox3[]   = { 0x8D,0x14,0xCD, 0x68,0x66,0x76,0x00 };
        static const uint8_t e_ox5[]   = { 0x8D,0x1C,0xC5, 0x68,0x66,0x76,0x00 };
        static const uint8_t e_ox6[]   = { 0x8B,0x0C,0xC5, 0x68,0x66,0x76,0x00 };
        static const uint8_t e_ox7[]   = { 0x8B,0x14,0xCD, 0x68,0x66,0x76,0x00 };
        static const uint8_t e_oy1[]   = { 0x8B,0x14,0xDD, 0x6C,0x66,0x76,0x00 };
        static const uint8_t e_oy2[]   = { 0xF3,0x0F,0x10,0x04,0xDD, 0x6C,0x66,0x76,0x00 };
        static const uint8_t e_oy3[]   = { 0x8B,0x14,0xC5, 0x6C,0x66,0x76,0x00 };
        static const uint8_t e_oy4[]   = { 0x8B,0x0C,0xCD, 0x6C,0x66,0x76,0x00 };
        uint8_t e_mmid[5] = { 0x05, 0, 0, 0, 0 };
        uint32_t mmid_base = 154u + g_map_link_id_delta;
        memcpy(e_mmid + 1, &mmid_base, 4u);

        if (!patch_imm32(g_va.map.va_mh14_relocs[0], e_lay, 7, 3, lay_va) ||
            !patch_imm32(g_va.map.va_mh14_relocs[1], e_uv1, 6, 2, uv0_va) ||
            !patch_imm32(g_va.map.va_mh14_relocs[2], e_uv2, 6, 2, uv0_va) ||
            !patch_imm32(g_va.map.va_mh14_relocs[3], e_uv6, 6, 2, uv6_va) ||
            !patch_imm32(g_va.map.va_mh14_relocs[4], e_uv6, 6, 2, uv6_va) ||
            !patch_imm32(g_va.map.va_mh14_relocs[5], e_ox1, 7, 3, ox_va)  ||
            !patch_imm32(g_va.map.va_mh14_relocs[6], e_ox2, 9, 5, ox_va)  ||
            !patch_imm32(g_va.map.va_mh14_relocs[7], e_ox3, 7, 3, ox_va)  ||
            !patch_imm32(g_va.map.va_mh14_relocs[8], e_ox3, 7, 3, ox_va)  ||
            !patch_imm32(g_va.map.va_mh14_relocs[9], e_ox5, 7, 3, ox_va)  ||
            !patch_imm32(g_va.map.va_mh14_relocs[10], e_ox6, 7, 3, ox_va)  ||
            !patch_imm32(g_va.map.va_mh14_relocs[11], e_ox7, 7, 3, ox_va)  ||
            !patch_imm32(g_va.map.va_mh14_relocs[12], e_oy1, 7, 3, oy_va)  ||
            !patch_imm32(g_va.map.va_mh14_relocs[13], e_oy2, 9, 5, oy_va)  ||
            !patch_imm32(g_va.map.va_mh14_relocs[14], e_oy3, 7, 3, oy_va)  ||
            !patch_imm32(g_va.map.va_mh14_relocs[15], e_oy4, 7, 3, oy_va))
            return 0;

        if (!cnt_verify_bytes(g_va.map.va_mh14_mmid, e_mmid, 5) ||
            !cnt_install_inline_call(g_va.map.va_mh14_mmid, 5, (void *)stub_mh14_minimap, "map"))
            return 0;
    }

    /* 8. M-H2..M-H13 & M-H15: Resource base ID redirects + gates */
    struct {
        uintptr_t va;
        uint8_t   len;
        uint8_t   exp[9];
        void     *stub;
        const char *tag;
    } inline_patches[] = {
        /* M-H2 area */
        { g_va.map.va_mh_inline[0], 6, { 0x81,0xC1,0xB1,0x00,0x00,0x00 }, (void *)stub_mh2_area, "M-H2 area" },
        /* M-H3 alg */
        { g_va.map.va_mh_inline[1], 5, { 0x05,0xFB,0x00,0x00,0x00 },      (void *)stub_mh3_alg,  "M-H3 algB" },
        { g_va.map.va_mh_inline[2], 5, { 0x05,0xFB,0x00,0x00,0x00 },      (void *)stub_mh3_alg,  "M-H3 alg" },
        /* M-H4 cell 5 families */
        { g_va.map.va_mh_inline[3], 6, { 0x8D,0x87,0x80,0x02,0x00,0x00 }, (void *)stub_mh4_noenter, "M-H4 NoEnter" },
        { g_va.map.va_mh_inline[4], 6, { 0x8D,0x8F,0xAE,0x02,0x00,0x00 }, (void *)stub_mh4_souka,   "M-H4 Souka" },
        { g_va.map.va_mh_inline[5], 6, { 0x8D,0x97,0xC5,0x02,0x00,0x00 }, (void *)stub_mh4_burned,  "M-H4 Burned" },
        { g_va.map.va_mh_inline[6], 6, { 0x8D,0x87,0xDE,0x02,0x00,0x00 }, (void *)stub_mh4_slope,   "M-H4 Slope" },
        { g_va.map.va_mh_inline[7], 6, { 0x8D,0x8F,0xF7,0x02,0x00,0x00 }, (void *)stub_mh4_step,    "M-H4 Step" },
        /* M-H5 Opl2 / Opl2w */
        { g_va.map.va_mh_inline[8], 5, { 0x05,0xC8,0x01,0x00,0x00 },      (void *)stub_mh5_opl2,  "M-H5 Opl2" },
        { g_va.map.va_mh_inline[9], 5, { 0x05,0xDF,0x01,0x00,0x00 },      (void *)stub_mh5_opl2w, "M-H5 Opl2w" },
        /* M-H6 Coll */
        { g_va.map.va_mh_inline[10], 5, { 0x05,0xF6,0x01,0x00,0x00 },      (void *)stub_mh6_coll,  "M-H6 Coll" },
        /* M-H7 ModelH/M/L/C/R */
        { g_va.map.va_mh_inline[11], 6, { 0x81,0xC6,0x3E,0x01,0x00,0x00 }, (void *)stub_mh7_modH, "M-H7 ModelH" },
        { g_va.map.va_mh_inline[12], 6, { 0x81,0xC6,0x55,0x01,0x00,0x00 }, (void *)stub_mh7_modM, "M-H7 ModelM" },
        { g_va.map.va_mh_inline[13], 6, { 0x81,0xC6,0x6C,0x01,0x00,0x00 }, (void *)stub_mh7_modL, "M-H7 ModelL" },
        { g_va.map.va_mh_inline[14], 6, { 0x81,0xC6,0x83,0x01,0x00,0x00 }, (void *)stub_mh7_modC, "M-H7 ModelC" },
        { g_va.map.va_mh_inline[15], 6, { 0x81,0xC6,0x9A,0x01,0x00,0x00 }, (void *)stub_mh7_modR, "M-H7 ModelR" },
        /* M-H8 Model/gnd/low .g1t */
        { g_va.map.va_mh_inline[16], 6, { 0x8D,0x8F,0xB1,0x01,0x00,0x00 }, (void *)stub_mh8_modg1t, "M-H8 ModG1T" },
        { g_va.map.va_mh_inline[17], 6, { 0x8D,0x8F,0x3B,0x02,0x00,0x00 }, (void *)stub_mh8_gndg1t, "M-H8 GndG1T" },
        { g_va.map.va_mh_inline[18], 6, { 0x8D,0x8F,0x52,0x02,0x00,0x00 }, (void *)stub_mh8_lowg1t, "M-H8 LowG1T" },
        /* M-H9 stage.sdf + inline size */
        { g_va.map.va_mh_inline[19], 7, { 0x8B,0xBC,0x88,0x44,0x2B,0x00,0x00 }, (void *)stub_mh9_gnd_sz, "M-H9 GndSDF sz" },
        { g_va.map.va_mh_inline[20], 6, { 0x81,0xC6,0x0D,0x02,0x00,0x00 },      (void *)stub_mh9_gnd_id, "M-H9 GndSDF id" },
        /* M-H10 far.g1t + far.sdf + inline size */
        { g_va.map.va_mh_inline[21], 7, { 0x8B,0xB4,0x88,0x74,0x32,0x00,0x00 }, (void *)stub_mh10_farg1t_sz, "M-H10 FarG1T sz" },
        { g_va.map.va_mh_inline[22], 6, { 0x81,0xC1,0x69,0x02,0x00,0x00 },      (void *)stub_mh10_farg1t_id, "M-H10 FarG1T id" },
        { g_va.map.va_mh_inline[23], 6, { 0x81,0xC6,0x24,0x02,0x00,0x00 },      (void *)stub_mh10_farsdf_id, "M-H10 FarSDF id" },
        /* M-H11 Act + inline size */
        { g_va.map.va_mh_inline[24], 6, { 0x8D,0x86,0x6D,0x03,0x00,0x00 },      (void *)stub_mh11_act_id, "M-H11 Act id" },
        { g_va.map.va_mh_inline[25], 7, { 0x8B,0x94,0x88,0xC4,0x46,0x00,0x00 }, (void *)stub_mh11_act_sz, "M-H11 Act sz" },
        /* M-H12 WinCamera */
        { g_va.map.va_mh_inline[26], 5, { 0x05,0x04,0x06,0x00,0x00 },           (void *)stub_mh12_wincam, "M-H12 WinCam" },
        /* M-H13 Briefing gate 1 + 5 families */
        { g_va.map.va_mh_inline[27], 9, { 0x83,0xFE,0x11, 0x89,0xB7,0x40,0x43,0x00,0x00 }, (void *)stub_mh13_gate_init, "M-H13 GateInit" },
        { g_va.map.va_mh_inline[28], 6, { 0x8D,0x8E,0x49,0x03,0x00,0x00 }, (void *)stub_mh13_gndg1t,  "M-H13 BriefGndG1T" },
        { g_va.map.va_mh_inline[29], 6, { 0x8D,0x8E,0x37,0x03,0x00,0x00 }, (void *)stub_mh13_baseg1t, "M-H13 BriefBaseG1T" },
        { g_va.map.va_mh_inline[30], 6, { 0x8D,0x8E,0x25,0x03,0x00,0x00 }, (void *)stub_mh13_gndbin,  "M-H13 BriefGndBin" },
        { g_va.map.va_mh_inline[31], 6, { 0x8D,0x8E,0x13,0x03,0x00,0x00 }, (void *)stub_mh13_basebin, "M-H13 BriefBaseBin" },
        { g_va.map.va_mh_inline[32], 5, { 0x05,0x5B,0x03,0x00,0x00 },      (void *)stub_mh13_height,  "M-H13 BriefHeight" },
        /* M-H15 sndstg */
        { g_va.map.va_mh_inline[33], 6, { 0x8D,0xB0,0x84,0x03,0x00,0x00 }, (void *)stub_mh15_sndstg,  "M-H15 sndstg" },
    };

    for (size_t i = 0; i < sizeof(inline_patches) / sizeof(inline_patches[0]); i++) {
        uint8_t exp_adj[9];
        memcpy(exp_adj, inline_patches[i].exp, inline_patches[i].len);
        /* Adjust stock TW LINKDATA base ID (+1 on EN) or archive size disp (+0x14 on EN) */
        if (i != 27u && inline_patches[i].len >= 5u) {
            uint32_t delta = (i == 19u || i == 21u || i == 25u)
                                 ? g_map_arch_disp_delta : g_map_link_id_delta;
            if (delta != 0u) {
                uint32_t v = 0u;
                memcpy(&v, exp_adj + inline_patches[i].len - 4u, 4u);
                v += delta;
                memcpy(exp_adj + inline_patches[i].len - 4u, &v, 4u);
            }
        }
        if (!cnt_verify_bytes(inline_patches[i].va, exp_adj, inline_patches[i].len)) {
            SM5_LOGE("map", "byte mismatch on %s @ 0x%08X",
                      inline_patches[i].tag, (unsigned)inline_patches[i].va);
            return 0;
        }
        if (!cnt_install_inline_call(inline_patches[i].va, inline_patches[i].len, inline_patches[i].stub, "map")) {
            SM5_LOGE("map", "inline call failed on %s @ 0x%08X",
                      inline_patches[i].tag, (unsigned)inline_patches[i].va);
            return 0;
        }
    }

    /* M-H13 Briefing gate 2, S25 diorama ship sync & M-H15 Sound gate */
    {
        static const uint8_t e_brg2[]  = { 0x83,0xFE,0x11, 0x77,0x39 };
        static const uint8_t e_s25br[] = { 0x83,0xF8,0x07, 0x0F,0x85,0x00,0x00,0x00,0x00 };
        static const uint8_t m_s25br[] = { 0xFF,0xFF,0xFF, 0xFF,0xFF,0x00,0x00,0x00,0x00 };
        static const uint8_t e_snd22[] = { 0x83,0xF8,0x16 };
        static const uint8_t p_snd34[] = { 0x83,0xF8,0x22 };
        if (!patch_jmp_rel32(g_va.map.va_mh13_gate2, e_brg2, 5, (void *)stub_mh13_gate_models)) return 0;
        if (!patch_jmp_rel32_masked(g_va.map.va_mh13_s25_ships, e_s25br, m_s25br, 9, (void *)stub_mh13_s25_brief_ships)) return 0;
        if (!cnt_verify_bytes(g_va.map.va_mh15_snd_gate, e_snd22, 3) || !cnt_write_bytes(g_va.map.va_mh15_snd_gate, p_snd34, 3, "map")) {
            SM5_LOGE("map", "M-H15 sound gate patch failed at 0x%08X", (unsigned)g_va.map.va_mh15_snd_gate);
            return 0;
        }
    }

    /* 8b. M-T8 (Briefing map size 0x5F4B30/0x5F4B3D), M-T9 (CSun 0x54A1E2/0x54A366), M-T10 (Water 0x485392) */
    {
        static const uint8_t e_brw[] = { 0x8B,0x0C,0xC5, 0x38,0x5C,0x75,0x00 };
        static const uint8_t e_brh[] = { 0x8B,0x14,0xC5, 0x3C,0x5C,0x75,0x00 };
        static const uint8_t e_saz[] = { 0xD9,0x84,0xDC, 0x9C,0x00,0x00,0x00 };
        static const uint8_t e_sel[] = { 0xD9,0x84,0xDC, 0xA0,0x00,0x00,0x00 };
        static const uint8_t e_wat[] = { 0x83,0xF8,0x06, 0x74,0x23 };

        uint32_t brw_va = (uint32_t)(uintptr_t)&g_brief_map_size_35[0][0];
        uint32_t brh_va = (uint32_t)(uintptr_t)&g_brief_map_size_35[0][1];
        uint32_t saz_va = (uint32_t)(uintptr_t)&k_sun_angle_35[0][0];
        uint32_t sel_va = (uint32_t)(uintptr_t)&k_sun_angle_35[0][1];
        uint8_t  p_saz[7] = { 0xD9, 0x04, 0xDD, 0, 0, 0, 0 };
        uint8_t  p_sel[7] = { 0xD9, 0x04, 0xDD, 0, 0, 0, 0 };
        memcpy(p_saz + 3, &saz_va, 4);
        memcpy(p_sel + 3, &sel_va, 4);

        if (!patch_imm32(g_va.map.va_mt8_brief_w, e_brw, 7, 3, brw_va) ||
            !patch_imm32(g_va.map.va_mt8_brief_h, e_brh, 7, 3, brh_va))
            return 0;

        if (!cnt_verify_bytes(g_va.map.va_mt9_sun_az, e_saz, 7) || !cnt_write_bytes(g_va.map.va_mt9_sun_az, p_saz, 7, "map") ||
            !cnt_verify_bytes(g_va.map.va_mt9_sun_el, e_sel, 7) || !cnt_write_bytes(g_va.map.va_mt9_sun_el, p_sel, 7, "map")) {
            SM5_LOGE("map", "M-T9 CSun angle table patch failed at 0x%08X/0x%08X",
                     (unsigned)g_va.map.va_mt9_sun_az, (unsigned)g_va.map.va_mt9_sun_el);
            return 0;
        }

        if (!patch_jmp_rel32(g_va.map.va_mt10_var_water, e_wat, 5, (void *)stub_mt10_var_water))
            return 0;
    }

    /* 8c. M-T19: CastleGate default positions (0x7183C0, 3 refs) & HUD trigger rects (0x718700, 4 refs) */
    {
        static const uint8_t e_cg_px[9] = { 0xF3,0x0F,0x10,0x84,0x00, 0xC0,0x83,0x71,0x00 };
        static const uint8_t e_cg_py[8] = { 0xF3,0x0F,0x10,0x80,      0xC4,0x83,0x71,0x00 };
        static const uint8_t e_cg_pz[8] = { 0xF3,0x0F,0x10,0x80,      0xC8,0x83,0x71,0x00 };
        static const uint8_t e_cg_r0[8] = { 0x0F,0xB7,0x94,0x00,      0x00,0x87,0x71,0x00 };
        static const uint8_t e_cg_r1[7] = { 0x0F,0xB7,0x90,           0x02,0x87,0x71,0x00 };
        static const uint8_t e_cg_r2[7] = { 0x0F,0xB7,0x90,           0x04,0x87,0x71,0x00 };
        static const uint8_t e_cg_r3[7] = { 0x0F,0xB7,0x80,           0x06,0x87,0x71,0x00 };

        uint32_t cgp_va = (uint32_t)(uintptr_t)&g_castle_gate_pos_35[0][0][0];
        uint32_t cgr_va = (uint32_t)(uintptr_t)&g_castle_gate_rects_35[0][0][0];

        if (!patch_imm32(g_va.map.va_mt19_sites[0], e_cg_px, 9, 5, cgp_va)      ||
            !patch_imm32(g_va.map.va_mt19_sites[1], e_cg_py, 8, 4, cgp_va + 4u) ||
            !patch_imm32(g_va.map.va_mt19_sites[2], e_cg_pz, 8, 4, cgp_va + 8u) ||
            !patch_imm32(g_va.map.va_mt19_sites[3], e_cg_r0, 8, 4, cgr_va)      ||
            !patch_imm32(g_va.map.va_mt19_sites[4], e_cg_r1, 7, 3, cgr_va + 2u) ||
            !patch_imm32(g_va.map.va_mt19_sites[5], e_cg_r2, 7, 3, cgr_va + 4u) ||
            !patch_imm32(g_va.map.va_mt19_sites[6], e_cg_r3, 7, 3, cgr_va + 6u)) {
            return 0;
        }
    }

    /* 8d. M-T13: Battlefield opening flyover camera (viewdata.bin #19, battle_group 0..28)
     *   - 0x00420904: cmp eax, 12h; jbe +0Ch -> cmp eax, 1Ch; jbe +0Ch (allow bg 0..28;
     *     challenge bg 19..23 have zero-duration entries in #19 so they still skip cleanly)
     *   - 0x00420B90: fix vanilla PC 2-segment fade-out bug (original hardcodes edi==2,
     *     causing 2-segment maps like Tongguan bg=26 & Jieting bg=28 to skip the 95%
     *     frame-513 0.25s fade-out; check cumulative end frame ebp==540 && frame==513
     *     matching PS2 Special's active_seg_count-1 behavior). */
    {
        static const uint8_t e_vd_lim[5] = { 0x83, 0xF8, 0x12, 0x76, 0x0C };
        static const uint8_t p_vd_lim[5] = { 0x83, 0xF8, 0x1C, 0x76, 0x0C };
        static const uint8_t e_vd_fade[27] = {
            0x83, 0xFF, 0x02,                   /* cmp edi, 2 */
            0x8B, 0x74, 0x24, 0x6C,             /* mov esi, [esp+6Ch] */
            0x75, 0x00,                         /* jnz short target (masked rel8) */
            0x6B, 0xED, 0x5F,                   /* imul ebp, 5Fh */
            0xB8, 0x1F, 0x85, 0xEB, 0x51,       /* mov eax, 51EB851Fh */
            0xF7, 0xE5,                         /* mul ebp */
            0xC1, 0xEA, 0x05,                   /* shr edx, 5 */
            0x39, 0x56, 0x04,                   /* cmp [esi+4], edx */
            0x75, 0x00                          /* jnz short target (masked rel8) */
        };
        static const uint8_t m_vd_fade[27] = {
            0xFF, 0xFF, 0xFF,
            0xFF, 0xFF, 0xFF, 0xFF,
            0xFF, 0x00,
            0xFF, 0xFF, 0xFF,
            0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
            0xFF, 0xFF,
            0xFF, 0xFF, 0xFF,
            0xFF, 0xFF, 0xFF,
            0xFF, 0x00
        };

        if (!cnt_verify_bytes(g_va.map.va_mt13_vd_lim, e_vd_lim, 5) ||
            !cnt_write_bytes(g_va.map.va_mt13_vd_lim, p_vd_lim, 5, "map")) {
            SM5_LOGE("map", "M-T13 viewdata bg limit patch failed at 0x%08X", (unsigned)g_va.map.va_mt13_vd_lim);
            return 0;
        }
        if (!cnt_verify_masked(g_va.map.va_mt13_vd_fade, e_vd_fade, m_vd_fade, 27)) {
            SM5_LOGE("map", "M-T13 viewdata fade-out byte mismatch at 0x%08X", (unsigned)g_va.map.va_mt13_vd_fade);
            return 0;
        }
        {
            uintptr_t fva = g_va.map.va_mt13_vd_fade;
            const uint8_t *orig = (const uint8_t *)fva;
            intptr_t tgt1 = (intptr_t)(fva + 9u)  + (intptr_t)(int8_t)orig[8];
            intptr_t tgt2 = (intptr_t)(fva + 27u) + (intptr_t)(int8_t)orig[26];
            intptr_t rel1 = tgt1 - (intptr_t)(fva + 12u);
            intptr_t rel2 = tgt1 - (intptr_t)(fva + 21u);
            if (tgt1 != tgt2 || rel1 < -128 || rel1 > 127 || rel2 < -128 || rel2 > 127) {
                SM5_LOGE("map", "M-T13 viewdata fade-out jnz rel8 out of range at 0x%08X", (unsigned)fva);
                return 0;
            }
            uint8_t p_vd_fade[27] = {
                0x8B, 0x74, 0x24, 0x6C,                   /* mov esi, [esp+6Ch] */
                0x81, 0xFD, 0x1C, 0x02, 0x00, 0x00,       /* cmp ebp, 21Ch (540) */
                0x75, (uint8_t)(int8_t)rel1,              /* jnz short tgt1 */
                0x81, 0x7E, 0x04, 0x01, 0x02, 0x00, 0x00, /* cmp dword ptr [esi+4], 201h (513) */
                0x75, (uint8_t)(int8_t)rel2,              /* jnz short tgt1 */
                0x90, 0x90, 0x90, 0x90, 0x90, 0x90        /* nop x6 */
            };
            if (!cnt_write_bytes(fva, p_vd_fade, 27, "map")) {
                SM5_LOGE("map", "M-T13 viewdata fade-out write failed at 0x%08X", (unsigned)fva);
                return 0;
            }
        }
    }

    /* 8e. M-H16 (M8.3 C1): Shooting platform (base_type == 1) recapture tower-archer respawn */
    {
        if (!cnt_verify_rel_call(g_va.map.va_mh16_base_spawn) ||
            !cnt_patch_rel_call(g_va.map.va_mh16_base_spawn, (void *)port_base_spawn_arrival_hook, &g_orig_spawn_from_base, "map")) {
            SM5_LOGE("map", "M-H16 shooting-platform respawn hook failed at 0x%08X", (unsigned)g_va.map.va_mh16_base_spawn);
            return 0;
        }
    }

    /* 9. Optional ForceScenario / ForceMap debug hooks */
    if (g_cfg_force_map >= 0 || g_cfg_force_scenario >= 0) {
        if (!cnt_verify_rel_call(g_va.map.va_forcemap_call) ||
            !cnt_patch_rel_call(g_va.map.va_forcemap_call, (void *)port_force_map_hook, &g_orig_get_stage_rt, "map")) {
            SM5_LOGE("map", "ForceMap/ForceScenario hook failed at 0x%08X", (unsigned)g_va.map.va_forcemap_call);
            return 0;
        }
        if (g_cfg_force_map >= 0 && g_cfg_force_scenario < 0) {
            if (!cnt_verify_rel_call(g_va.map.va_forcemap_spawn) ||
                !cnt_patch_rel_call(g_va.map.va_forcemap_spawn, (void *)port_force_map_sanitize_spawns_hook, &g_orig_init_unit_slots_a, "map")) {
                SM5_LOGE("map", "ForceMap spawn sanitizer hook failed at 0x%08X", (unsigned)g_va.map.va_forcemap_spawn);
                return 0;
            }
            SM5_LOGI("map",  "map: ForceMap debug hooks ACTIVE at 0x%08X + 0x%08X (target map=%d)",
                      (unsigned)g_va.map.va_forcemap_call, (unsigned)g_va.map.va_forcemap_spawn, g_cfg_force_map);
        } else {
            SM5_LOGI("map",  "scen: ForceScenario debug hook ACTIVE at 0x%08X (target scen=%d, force_map=%d)",
                      (unsigned)g_va.map.va_forcemap_call, g_cfg_force_scenario, g_cfg_force_map);
        }
    }

    g_installed = 1;
    fix_engine_register_wprf_sampler(content_map_sample_water_profile);
    SM5_LOGI("map",  "map: P2 35-map HD expansion ACTIVE (M-H2..M-H16 + M-T2/T3/T5..T10/T13/T19 = 80 byte-verified sites)");
    return 1;
}

void content_map_log_stats(void) {
    SM5_LOGI("map",  "map stats: active=%u gimmickpac=%u force_overrides=%ld last_sky_map=%ld",
              (unsigned)g_installed,
              (unsigned)g_stat_gimmickpac_loaded,
              (long)g_stat_force_overrides,
              (long)g_stat_last_sky_query);
}
