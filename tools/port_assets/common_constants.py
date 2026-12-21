#!/usr/bin/env python3
"""
common_constants.py - Single Source of Truth for _sm5mod PortMod offline asset pipelines.

Zero local module imports (pure constants & default read-only path locators).
Breaks all circular dependencies between Layer 1 (neutral) and Layer 2 (tw/en/...) builders.
"""

from __future__ import annotations

from pathlib import Path
from typing import Dict, List, Optional, Tuple

# ============================================================================
# Repository & Read-Only External Source Paths
# ============================================================================

TOOLS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TOOLS_DIR.parent.parent  # _sm5mod/

DEFAULT_PC_TW_DIR = Path(r"F:\Games\Shin Sangoku Musou 5")
DEFAULT_PC_EN_DIR = Path(r"F:\Games\Dynasty Warriors 6")
DEFAULT_PS2_TW_DIR = Path(r"F:\Games\Shin.Sangoku.Musou.5.Special.CHT.PS2")
DEFAULT_PS2_EN_DIR = Path(r"F:\Games\Dynasty.Warriors.6.Special.EN.PS2")
DEFAULT_PS3_TW_DIR = Path(r"F:\Games\Shin.Sangoku.Musou.5.Empire.CHT.PS3\PS3_GAME\USRDIR")
DEFAULT_PS3_EU_DIR = Path(r"F:\Games\Dynasty.Warriors.6.Empires.EU.PS3\PS3_GAME\USRDIR")
DEFAULT_PSP_TW_DIR = Path(r"F:\Games\Shin.Sangoku.Musou.5.Special.CHT.PSP\PSP_GAME\USRDIR")

DEFAULT_HD_UI_PAK = DEFAULT_PC_TW_DIR / "_hdmod" / "packs" / "00_core_ui_font.sm5pak"
DEFAULT_TEXCONV = DEFAULT_PC_TW_DIR / "_hdmod" / "tools" / "bin" / "texconv.exe"
DEFAULT_AI_PYTHON = Path(r"F:\CondaEnvs\sm5hd_ai\python.exe")
DEFAULT_AI_UI_MODEL = (
    DEFAULT_PC_TW_DIR
    / "_hdmod"
    / "work"
    / "ai_models"
    / "IllustrationJaNai"
    / "4x_IllustrationJaNai_V1_DAT2_190k.pth"
)
DEFAULT_FFMPEG = Path(r"F:\App_share\msys64\mingw64\bin\ffmpeg.exe")
DEFAULT_FFPROBE = Path(r"F:\App_share\msys64\mingw64\bin\ffprobe.exe")

DEFAULT_PACKS_DIR = REPO_ROOT / "packs"
DEFAULT_PACKS_TW_DIR = REPO_ROOT / "packs_tw"
DEFAULT_PACKS_EN_DIR = REPO_ROOT / "packs_en"
DEFAULT_WORK_DIR = REPO_ROOT / "work"
DEFAULT_SHARED_ART_DIR = DEFAULT_WORK_DIR / "shared_art"


def find_default_ref_ld_dir(pc_dir: Path = DEFAULT_PC_TW_DIR) -> Path:
    """Locate optional read-only _ref/SM5_Special_PC_v*/special_mod/linkdata directory."""
    ref_root = pc_dir / "_ref"
    if ref_root.exists():
        cands = sorted(
            (
                p / "special_mod" / "linkdata"
                for p in ref_root.glob("SM5_Special_PC_v*")
                if (p / "special_mod" / "linkdata").is_dir()
            ),
            reverse=True,
        )
        if cands:
            return cands[0]
    return ref_root / "SM5_Special_PC_v0.2.3" / "special_mod" / "linkdata"


DEFAULT_REF_LD_DIR = find_default_ref_ld_dir(DEFAULT_PC_TW_DIR)

# ============================================================================
# Archive Entry Counts
# ============================================================================

PC_TW_ENTRY_COUNT = 1571
PC_EN_ENTRY_COUNT = 1572
PS3_TW_ENTRY_COUNT = 5073
PS3_EU_ENTRY_COUNT = 5521

# ============================================================================
# Layer 1 Shared Neutral Pack Whitelist (matches src/vfs/vfs_portpak.c)
# ============================================================================

L1_NEUTRAL_PACK_NAMES: Tuple[str, ...] = (
    "audio_sfx.portpak",
    "maps_hd.portpak",
    "movesets_hd.portpak",
    "menghuo_hd.portpak",
)

# ============================================================================
# Audio SFX Virtual IDs (3500..3599, matches src/audio/audio_combat_mix.c)
# ============================================================================

VID_PS3_BANK3_HDR = 3500
VID_PS3_BANK5_HDR = 3501
VID_PS3_BANK5_DAT = 3502
VID_PS3_BANK10_HDR = 3503
VID_PS3_BANK3_DAT = 3504

VID_PS2_BANK3_HDR = 3520
VID_PS2_BANK3_DAT = 3521
VID_PS2_BANK5_HDR = 3522
VID_PS2_BANK5_DAT = 3523  # Reserved; runtime shares VID_PS3_BANK5_DAT (3502)
VID_PS2_BANK10_HDR = 3524
VID_PS2_BANK10_DAT = 3525

# ============================================================================
# Map Virtual & Stock IDs (2200..3479, matches src/content/content_map.c)
# ============================================================================

ALL_PORTED_MAP_IDS: Tuple[int, ...] = (23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34)

VID_AREA_BASE = 2200
VID_ALG_BASE = 2320
VID_MINIMAP_BASE = 2360

VID_MODEL_H_BASE = 2400
VID_MODEL_M_BASE = 2440
VID_MODEL_L_BASE = 2480
VID_MODEL_C_BASE = 2520
VID_MODEL_R_BASE = 2560
VID_MODEL_G1T_BASE = 2600
VID_OPL2_BASE = 2640
VID_OPL2W_BASE = 2680
VID_COLL_BASE = 2720

VID_GND_SDF_BASE = 2760
VID_FAR_SDF_BASE = 2800
VID_GND_G1T_BASE = 2840
VID_LOW_G1T_BASE = 2880
VID_FAR_G1T_BASE = 2920

VID_CELL_NOENTER_BASE = 2960
VID_CELL_SOUKA_BASE = 3000
VID_CELL_BURNED_BASE = 3040
VID_CELL_SLOPE_BASE = 3080
VID_CELL_STEP_BASE = 3120

VID_BRIEF_BASE_BIN = 3160
VID_BRIEF_GND_BIN = 3200
VID_BRIEF_BASE_G1T = 3240
VID_BRIEF_GND_G1T = 3280
VID_BRIEF_HEIGHT = 3320

VID_ACT_BASE = 3360
VID_SNDSTG_BASE = 3400
VID_WINCAM_BASE = 3440

VID_STOCK_GIMMICKPAC = 16
VID_STOCK_VIEWDATA = 19
VID_STOCK_STG_ENV = 274
VID_STOCK_BRIEF_LIGHT = 786

# ============================================================================
# SP Officers, Movesets, Weapons, G1FX & BulletData (299-row Native Clean)
# ============================================================================

# Order strictly matches VID 2000..2017 / 2050..2067 / 2100..2105 / camp tex[46..51]
SP_OFFICERS: List[Tuple] = [
    # (cid, name, ps3_moveset_id, ps3_t0_g1m, ps3_t0_g1t, ref_t1_g1m, ref_t2_g1m, ref_t1_g1t, ref_t2_g1t,
    #  weapon_data_row_base, model_ids, grip, dual_wield)
    (20, "ZhangHe",  4507, 4750, 4918, 1850, 1851, 1862, 1863,  60, (63, 64, 65),    3, True),
    (22, "CaoPi",    4509, 4756, 4924, 1852, 1853, 1864, 1865,  66, (69, 70, 71),    1, False),
    (23, "TaishiCi", 4510, 4759, 4927, 1854, 1855, 1866, 1867,  69, (72, 73, 74),    3, True),
    (27, "LingTong", 4514, 4771, 4939, 1856, 1857, 1868, 1869,  81, (84, 85, 86),    4, False),
    (30, "MaChao",   4517, 4780, 4948, 1858, 1859, 1870, 1871,  90, (93, 94, 95),    1, False),
    (40, "Yueying",  4527, 4810, 4978, 1860, 1861, 1872, 1873, 120, (123, 124, 125), 1, False),
]

VID_WEAPON_G1M_BASE = 2000  # 2000..2017
VID_WEAPON_G1T_BASE = 2050  # 2050..2067
VID_CHARA_UI_BASE = 2100    # 2100..2105 (owned by Layer 2 ui_<lang>.portpak)

CAMP_STOCK_TEX_IDS: List[int] = [23, 25, 26, 30, 33, 43]
CAMP_SP_TEX_BASE = 46       # tex[46..51] = 6 SP cards, tex[52] = Meng Huo card

PC_MOVESET_BASE = 1190      # #1190 + cid (TW LINKDATA_T ID)
PC_PREVIEW_BASE = 1255      # #1255 + cid
PC_BODY_G1M_BASE = 933      # #933 + cid
PS3_MOVESET_BASE = 4487     # #4487 + cid

# M2 + M8.1 zero-collision PS3 G1FX -> PC unused effg1e slots (leaves PC 209/210 untouched for DiaoChan)
SP_G1FX_SLOTS: List[Tuple[int, int, Tuple[int, int], int, str]] = [
    (270, 232, (2, 0),  146, "ZhangHe_ButterflyWhirlwind"),
    (271, 274, (20, 0), 147, "Yueying_BladebowBolts"),
    (272, 289, (2, 4),  148, "MaChao_ShockwaveBurst"),
    (273, 199, (5, 0),  149, "TaishiCi_MaChao_FireShockwave"),
    (274, 200, (5, 0),  150, "TaishiCi_MaChao_Yueying_Explosion"),
    (230, 271, (20, 0), 106, "Yueying_BladebowBolts_Fire"),
    (231, 275, (20, 0), 107, "Yueying_BladebowBolts_Ice"),
    (106, 272, (20, 0), 167, "Yueying_BladebowBolts_Lightning"),
]

# M2 19 SP BulletData rows -> target PC byte[81] (eff_slot - 124)
SP_BULLET_EFF_MAP: Dict[int, int] = {
    12: 147, 42: 147, 48: 147, 58: 147, 70: 147, 90: 147, 134: 147, 139: 147, 216: 147,  # -> slot 271
    179: 146, 180: 146,                                                                   # -> slot 270
    82: 148,                                                                              # -> slot 272
    75: 149,                                                                              # -> slot 273
    76: 150, 77: 150, 135: 150, 217: 150,                                                 # -> slot 274
    63: 68,                                                                               # -> stock slot 192
    181: 99,                                                                              # -> stock slot 223
}

# M8.1 9 Yueying elemental bladebow BulletData rows appended at 257..265 (skips 256=0x100 sentinel)
YUEYING_ELEM_BULLET_COUNT = 266
YUEYING_ELEM_BULLET_SLOTS: List[Tuple[int, int, int, str]] = [
    (257, 114, 106, "Yueying_B58_Fire"),
    (258, 115, 107, "Yueying_B58_Ice"),
    (259, 116, 167, "Yueying_B58_Lightning"),
    (260, 119, 106, "Yueying_B70_Fire"),
    (261, 120, 107, "Yueying_B70_Ice"),
    (262, 121, 167, "Yueying_B70_Lightning"),
    (263, 202, 106, "Yueying_B90_Fire"),
    (264, 203, 107, "Yueying_B90_Ice"),
    (265, 204, 167, "Yueying_B90_Lightning"),
]

# Phase 9G Native Zero-Collision 299-row BulletData layout (matches src/content/content_moveset.c 1:1!)
BULLET_ROW_BYTES = 96
BULLET_STOCK_ROWS = 256
BULLET_LEGACY_MOD_ROWS = 266
BULLET_MH_RELOC_BASE = 266
BULLET_MH_COUNT = 33
BULLET_MH_SLOT7_IDX = 6
BULLET_MH_RELOC_SLOT7 = BULLET_MH_RELOC_BASE + BULLET_MH_SLOT7_IDX  # 272 (PS3[258], f40=0x111, dur=0xFF)
BULLET_NATIVE_ROWS = BULLET_MH_RELOC_BASE + BULLET_MH_COUNT         # 299 (28,704 B)

# ============================================================================
# Meng Huo (cid=41) Zero-Collision IDs, VIDs, G1FX, Bullets, Voices & UI Rects
# ============================================================================

MENGHUO_CID = 41
MENGHUO_NAME_ID = 41
MENGHUO_VOICE_GROUP = 54            # -> Virtual SE Bank 67 (13 + 54)
MENGHUO_MODEL_ID = 73               # Avoids 0..71 & 72 (hidden sentinel)
MENGHUO_MOTION_ID = 65              # Matches PS3 65Moukaku.bin; avoids 0..64
MENGHUO_WEAPON_GROUP = 48           # Unused in stock unittype.bin -> weapon_ids 144, 145, 146
MENGHUO_WEAPON_IDS = (144, 145, 146)
MENGHUO_OVERRIDE_WEAPON_IDS = (177, 180)    # 177=Mushroom (149, ov=4), 180=Palm Tree (148, ov=5)
MENGHUO_WEAPON_MODEL_IDS = (147, 148, 149)  # 147=Pillar, 148=Palm, 149=Mushroom
MENGHUO_COCONUT_MODEL_ID = 190              # Unused slot in PC #1539 (< 193)
MENGHUO_PS3_SE_BANK = 88                    # PS3 Bank 47..87 == PC 13..53; Bank 88 == Meng Huo

YIJI_OLD_UNITTYPE_ROW = 41
YIJI_NEW_UNITTYPE_ROW = 331
YIJI_NEW_NAME_ID = 331

# Virtual IDs (2110..2125): 2110..2120 & 2123..2124 in Layer 1; 2121/2122/2125 in Layer 2
VID_MH_BODY_G1M = 2110
VID_MH_BODY_G1T_A = 2111
VID_MH_BODY_G1T_B = 2112
VID_MH_MOVESET = 2113
VID_MH_PREVIEW = 2114
VID_MH_WPN_G1M_BASE = 2115          # 2115..2117 (T0, T1, T2)
VID_MH_WPN_G1T_BASE = 2118          # 2118..2120 (T0, T1, T2)
VID_MH_SE_HBW = 2121                # Layer 2: Virtual SE Bank 67 _HBW0000
VID_MH_SE_DBW = 2122                # Layer 2: Virtual SE Bank 67 _DBW0000
VID_MH_COCONUT_G1M = 2123           # W205_Coconut0.g1m
VID_MH_COCONUT_G1T = 2124           # W205_Coconut0.g1t
VID_MH_CHARA_UI = 2125              # Layer 2: 2048x2048 chara41_<lang>.lzp

# PS3 Empires (CHT) LINKDATA indices for Meng Huo
PS3_MH_BODY_G1M = 1734
PS3_MH_BODY_G1T_A = 2987
PS3_MH_BODY_G1T_B = 2988
PS3_MH_MOVESET = 4528
PS3_MH_WPN_G1M = (4813, 4814, 4815)
PS3_MH_WPN_G1T = (4981, 4982, 4983)
PS3_MH_COCONUT_G1M = 4849
PS3_MH_COCONUT_G1T = 5017
PS3_MH_CHARA_UI = 148
PS3_MH_WPN_CARD_T0 = 199
PS3_STATION_LZP = 6

# 19 verified PC pool_cnt==0 dead effg1e slots (in 124..290)
MENGHUO_G1FX_SLOTS: List[Tuple[int, int, str]] = [
    (164, 197, "MH_GroundDust_197"),
    (162, 198, "MH_DashSlam_198"),
    (174, 233, "MH_DashEarthBurst_233"),
    (201, 234, "MH_ImpactRing_234"),
    (232, 235, "MH_HeavyQuake_235"),
    (233, 276, "MH_RockShatter_276"),
    (267, 277, "MH_EarthBurst_277"),
    (275, 278, "MH_PillarSmash_278"),
    (280, 279, "MH_DebrisSpray_279"),
    (141, 280, "MH_CoconutBlast_280"),
    (142, 292, "MH_MusouQuake_292"),
    (143, 293, "MH_MusouBurst_293"),
    (176, 319, "MH_RoarWaveA_319"),
    (144, 320, "MH_RoarWaveB_320"),
    (146, 321, "MH_RoarWaveC_321"),
    (148, 322, "MH_RoarWaveD_322"),
    (150, 323, "MH_RoarWaveE_323"),
    (151, 324, "MH_RoarWaveF_324"),
    (152, 325, "MH_RoarWaveG_325"),
]

MENGHUO_PS3_TO_PC_EFF: Dict[int, int] = {
    199: 273,
    200: 274,
    **{ps3_s: pc_s for pc_s, ps3_s, _ in MENGHUO_G1FX_SLOTS},
}

# 33 Meng Huo PS3 bullets:
#   - VID 2113 (65Moukaku.bin) ATK fields are uint8_t, so ATK stores MENGHUO_PC_DEAD_BULLETS[i]
#   - #1564 BulletData.bin (native 299 rows) stores row i at BULLET_MH_RELOC_BASE + i (266..298),
#     leaving all 33 stock slots in 0..255 (incl. #7/#8/#10/#18/#20/#81) 100% unmodified!
#   - Runtime W-H20 maps motion_id==65 bullet MENGHUO_PC_DEAD_BULLETS[i] -> 266 + i in O(1).
MENGHUO_PS3_BULLETS: List[int] = [
    51, 53, 71, 75, 77, 255,
    258, 260, 261, 262, 263, 265, 266, 267, 268, 269,
    270, 271, 272, 273, 274, 275, 276, 277, 278, 279,
    280, 281, 282, 283, 295, 296, 297,
]
MENGHUO_PC_DEAD_BULLETS: List[int] = [
    204, 208, 228, 229, 231, 234,
    7, 8, 10, 11, 18, 20, 28, 57, 81, 84,
    115, 116, 119, 120, 121, 131, 140, 149, 156, 168,
    173, 174, 178, 198, 199, 200, 202,
]
assert len(MENGHUO_PS3_BULLETS) == len(MENGHUO_PC_DEAD_BULLETS) == BULLET_MH_COUNT
assert MENGHUO_PC_DEAD_BULLETS[BULLET_MH_SLOT7_IDX] == 7
assert MENGHUO_PS3_BULLETS[BULLET_MH_SLOT7_IDX] == 258
assert set(MENGHUO_PC_DEAD_BULLETS).isdisjoint(SP_BULLET_EFF_MAP.keys())

MENGHUO_BULLET_REMAP: Dict[int, int] = dict(zip(MENGHUO_PS3_BULLETS, MENGHUO_PC_DEAD_BULLETS))
MENGHUO_NATIVE_BULLET_SLOTS: List[Tuple[int, int, int]] = [
    (BULLET_MH_RELOC_BASE + i, ps3_b, legacy_b)
    for i, (ps3_b, legacy_b) in enumerate(zip(MENGHUO_PS3_BULLETS, MENGHUO_PC_DEAD_BULLETS))
]

MENGHUO_PROP_BREAK_PS3_BULLETS = frozenset({
    51, 53, 71, 75, 77,
    270, 271, 272, 273, 274, 277, 278, 282,
})

PS3_BULLET_MODEL_TO_PC: Dict[int, int] = {
    0xFF: 0xFF,
    165: 162,                       # W162_Arrow0
    177: 174,                       # W174_Rock_Small0
    198: 186,                       # W186_Rock_Middle0
    201: 189,                       # W189_Rock_Big0
    204: MENGHUO_COCONUT_MODEL_ID,  # W205_Coconut0 -> PC 190 (VID 2123/2124)
}

# Meng Huo voices (53 entries -> PC 4601..4653)
MENGHUO_PC_VOICE_BASE = 4601
MENGHUO_PSP_DIALOGUE_VOICE_IDS: List[int] = (
    list(range(1230, 1260))
    + list(range(2434, 2448))
    + list(range(3015, 3022))
)
MENGHUO_PSP_SHOUT_VOICE_IDS: List[int] = [4330, 4331]
MENGHUO_PC_SHOUT_VOICE_BASE = MENGHUO_PC_VOICE_BASE + len(MENGHUO_PSP_DIALOGUE_VOICE_IDS)  # 4652
MENGHUO_PSP_VOICE_IDS: List[int] = MENGHUO_PSP_DIALOGUE_VOICE_IDS + MENGHUO_PSP_SHOUT_VOICE_IDS
assert len(MENGHUO_PSP_DIALOGUE_VOICE_IDS) == 51
assert len(MENGHUO_PSP_VOICE_IDS) == 53
MENGHUO_PSP_TO_PC_VOICE: Dict[int, int] = {
    psp_v: MENGHUO_PC_VOICE_BASE + i for i, psp_v in enumerate(MENGHUO_PSP_DIALOGUE_VOICE_IDS)
}

# Meng Huo UI layout geometry
STATION_MH_W = 1024
STATION_MH_H = 512
STATION_MH_DIAMOND_RECT = (0, 0, 256, 256)
STATION_MH_DIALOG_RECT = (256, 0, 512, 256)
STATION_MH_NAMEPLATE_RECT = (0, 256, 512, 176)
STATION_MH_STRIP_RECT = (768, 0, 128, 368)

CHARASEL_TEX9_W = 2048
CHARASEL_TEX9_H = 1024
CHARASEL_TEX9_RECT = (0, 0, 1360, 1024)
CHARASEL_MH_ANCHOR_X = 0.4664

CHALLENGE_TEX2_W = 512
CHALLENGE_TEX2_H = 128
CHALLENGE_TEX2_RECT = (0, 0, 400, 80)

DICT_TEX30_W = 1024
DICT_TEX30_H = 512
DICT_TEX30_PORTRAIT_RECT = (0, 0, 528, 448)
DICT_TEX31_W = 2048
DICT_TEX31_H = 256
DICT_TEX31_THUMB_W = 384
DICT_TEX31_THUMB_H = 224

# 5 Special battles in PSP1[51] DICB: (dicb_idx, b80_thumb_id, tw_name, ps3_loadbg_eid or None for Jieting)
DICT_SP_BATTLES: List[Tuple[int, int, str, Optional[int]]] = [
    (5,  24, "江東之戰",   105),
    (7,  25, "河北掃蕩戰",  83),
    (11, 26, "潼關之戰",    91),
    (15, 27, "濡須口之戰",  96),
    (21, 28, "街亭之戰",  None),
]

# ============================================================================
# TW Extended Big5 Glyph Table (110 codes; must match src/content/content_ui_save.c)
# ============================================================================

EXTRA_BIG5_CODES: List[int] = [
    0xA57D, 0xA5FB, 0xA671, 0xA744, 0xA762, 0xA7C4, 0xA7D5, 0xA95A,
    0xA963, 0xA9B1, 0xA9D8, 0xA9E7, 0xAA7B, 0xAAE2, 0xAAE3, 0xAB57,
    0xAB5D, 0xAB79, 0xABF8, 0xAC5D, 0xAC6E, 0xAC76, 0xAC77, 0xACAA,
    0xACE1, 0xADD5, 0xADD9, 0xADDE, 0xADF1, 0xADF5, 0xADF6, 0xAEC2,
    0xAEE5, 0xAFCD, 0xAFD5, 0xB0F4, 0xB17D, 0xB1A7, 0xB1D4, 0xB377,
    0xB3B6, 0xB3DB, 0xB441, 0xB443, 0xB450, 0xB472, 0xB4B0, 0xB4E4,
    0xB5B5, 0xB5BA, 0xB5E6, 0xB6CF, 0xB7B8, 0xB8A6, 0xB97C, 0xB9A1,
    0xB9C2, 0xB9D4, 0xB9E0, 0xBB77, 0xBBD9, 0xBC61, 0xBC72, 0xBCA2,
    0xBCB0, 0xBCDA, 0xBCDE, 0xBCE9, 0xBDA1, 0xBDAA, 0xBDB9, 0xBDBA,
    0xBEA4, 0xBEB3, 0xBEC8, 0xBFC2, 0xBFCD, 0xC0CB, 0xC1AE, 0xC360,
    0xC3D4, 0xC3EA, 0xC469, 0xC4B4, 0xC543, 0xC548, 0xC55B, 0xC55F,
    0xC572, 0xC579, 0xC5A1, 0xC5A4, 0xC5A6, 0xC5B3, 0xC5C0, 0xC5C4,
    0xC5C7, 0xC5C8, 0xC5D1, 0xC5DE, 0xC5E0, 0xC5E6, 0xC5F0, 0xC676,
    0xC9AB, 0xCDA1, 0xD4A3, 0xEDBB, 0xF1BE, 0xF67D,
]
assert len(EXTRA_BIG5_CODES) == 110
assert EXTRA_BIG5_CODES == sorted(set(EXTRA_BIG5_CODES))

MENGHUO_EXTRA_BIG5_CODES: List[int] = [0xB9A1, 0xBFC2]
DICT_EXTRA_BIG5_CODES: List[int] = [0xAC77, 0xB1D4, 0xB377, 0xBB77, 0xC469, 0xEDBB]

# ============================================================================
# Lossless Intermediate Shared-Art Contract (work/shared_art/)
# Produced by Layer 1 builders (build_common_movesets, build_common_menghuo)
# and consumed by Layer 2 language builders (tw, en, ...) for single-encode DXT5!
# ============================================================================

SHARED_ART_SP_WPNCARDS = "sp_wpncards_6.bin"        # PC GT1G container: 6x 512x1024 DXT5 weapon cards
SHARED_ART_SP_CHARA_T0_FMT = "sp_chara_{idx}_t0.png"  # 2048x2048 lossless RGBA PNG (TW card order, y>=1440 cleared)
SHARED_ART_SP_CHARA_T1_FMT = "sp_chara_{idx}_t1.bin"  # 512x512 lossless BGRA8 GT1G tex record (1,048,584 B)

SHARED_ART_MH_WPNCARD = "mh_wpncard.bin"            # 512x1024 DXT5 GT1G tex record (524,296 B)
SHARED_ART_MH_CHARA41_T0 = "mh_chara41_t0.png"      # 2048x2048 lossless RGBA PNG (TW card order, y>=1440 cleared)
SHARED_ART_MH_CHARA41_T1 = "mh_chara41_t1.bin"      # 512x512 lossless BGRA8 GT1G tex record (1,048,584 B)
SHARED_ART_MH_CHARASEL_T9 = "mh_charasel_t9.bin"    # 2048x1024 DXT5 GT1G tex record (2,097,160 B)
SHARED_ART_MH_DICT_T30 = "mh_dict_t30.bin"          # 1024x512 BGRA8 GT1G tex record (2,097,160 B)
SHARED_ART_MH_DICT_T31 = "mh_dict_t31.bin"          # 2048x256 BGRA8 GT1G tex record (2,097,160 B)
SHARED_ART_MH_RANK_T2 = "mh_rank_t2.bin"            # 512x128 DXT1 GT1G tex record (32,776 B)
SHARED_ART_MH_STATION_ART = "mh_station_art.rgba"   # 1024x512 RGBA8 raw pixels (regions 0/1/3; nameplate cleared)
SHARED_ART_MH_DICT_COORDS = "mh_dict_map_coords_175.bin"  # 5,076 B (175 x 29B + 1B align)


# ============================================================================
# Minimap Base Mask Specs (all 12 ported maps S23..S34; matches src/content/content_map.c)
# Format: map_id -> (map_w, map_h, [(ux, uy, uw, uh, ox, oy, fill_solid), ...])
# ============================================================================

MINIMAP_BASE_MASK_SPECS: Dict[int, Tuple[int, int, List[Tuple[int, int, int, int, int, int, bool]]]] = {
    23: (320, 256, [
        ( 76, 256, 20, 20, 176,  32, True),
        (176, 256, 20, 20, 252,  80, True),
        (116, 256, 20, 20, 196,  92, True),
        (136, 256, 20, 20, 160, 108, True),
        (156, 256, 20, 20,  80, 128, True),
        (320, 136, 32, 44, 252, 148, False),
        (216, 256, 20, 20, 188, 156, True),
        (236, 256, 20, 20,  92, 176, True),
        ( 96, 256, 20, 20, 152, 204, True),
    ]),
    24: (256, 256, [
        (284,  68, 24, 32,  36,  32, False),
        (416, 104, 20, 20, 144,  92, True),
        (308, 124, 20, 20, 196,  92, True),
        (360, 116, 20, 20,  56, 112, True),
        (328, 124, 20, 20, 108, 112, True),
        (396, 104, 20, 20,  32, 156, True),
        (476, 120, 20, 20, 160, 160, True),
        (396, 124, 20, 20, 196, 168, True),
        (368,  24, 32, 32, 112, 192, True),
        (380, 132, 12,  4,  60, 148, True),
        (492, 140,  4, 12, 100, 160, True),
        (348, 132, 12,  4,  60, 180, True),
    ]),
    25: (320, 256, [
        (480,   0, 32, 32, 256,  32, True),
        (392, 232, 20, 20, 204,  64, True),
        (340, 236, 20, 20, 248,  80, True),
        (320, 228, 20, 20,  56, 104, True),
        (372, 220, 20, 20, 220, 104, True),
        (484, 228, 20, 20,  88, 112, True),
        (404, 104, 32, 32,  64, 188, True),
        (380, 148,  4, 12, 208,  32, True),
        (500, 104, 12,  4, 276,  84, True),
    ]),
    26: (256, 320, [
        (340,  44, 32, 32,  88,  48, True),
        (464, 164, 20, 20, 164,  72, True),
        (484, 164, 20, 20,  32,  80, True),
        (444, 164, 20, 20, 176, 128, True),
        (276, 156, 20, 20,  44, 164, True),
        (380, 172, 20, 20, 136, 184, True),
        (256, 156, 20, 20,  84, 188, True),
        (328, 160, 20, 20, 112, 236, True),
        (256,  36, 32, 32,  56, 256, True),
    ]),
    27: (320, 320, [
        (324,   4, 32, 32, 240,  44, True),
        (324,  40, 20, 20, 160,  48, True),
        (348,  40, 20, 20,  68,  64, True),
        (360,   4, 32, 32, 212,  96, True),
        (372,  40, 20, 20, 140, 108, True),
        (396,  40, 20, 20,  64, 160, True),
        (420,  40, 20, 20, 192, 160, True),
        (444,  40, 20, 20, 132, 184, True),
        (324,  64, 20, 20,  76, 200, True),
        (348,  64, 20, 20, 148, 232, True),
        (372,  64, 20, 20, 232, 232, True),
        (396,   4, 32, 32,  32, 256, True),
        (396,  64, 20, 20, 108, 256, True),
    ]),
    28: (256, 256, [
        (288,  56, 32, 32,  32,  32, True), (492, 100, 20, 20, 108,  32, True),
        (400,  32, 32, 32, 192,  32, True), (256, 104, 20, 20, 124, 108, True),
        (332,  44, 32, 32,  32, 192, True), (276, 104, 20, 20, 112, 204, True),
        (364, 108, 20, 20, 204, 204, True), (344, 108, 20, 20,  44, 104, True),
        (460, 104, 20, 20, 168, 108, True),
    ]),
    29: (256, 320, [
        (492, 196, 20, 20,  32,  32, True), (388, 216, 20, 20,  60,  96, True),
        (432, 120, 32, 32, 128,  64, True), (276, 220, 20, 20, 204,  48, True),
        (452, 216, 20, 20,  48, 156, True), (288,  44, 20, 20, 124, 172, True),
        (408, 212, 20, 20, 172, 128, True), (256,  84, 32, 32, 192, 256, True),
        (492, 216, 20, 20, 204, 192, True), (256, 220, 20, 20,  92, 208, True),
        (328, 208, 20, 20, 148, 232, True), (432,  88, 32, 32,  32, 256, True),
    ]),
    30: (256, 256, [
        (456, 132, 20, 20,  48,  48, True), (476,   0, 32, 32, 192,  32, True),
        (364, 132, 20, 20, 140,  80, True), (316, 136, 20, 20,  64, 128, True),
        (476,  32, 32, 32, 160, 128, True), (412,  36, 32, 32,  32, 192, True),
        (384, 136, 20, 20, 112, 204, True),
        (436, 132, 20, 20, 192, 188, True),
    ]),
    31: (256, 256, [
        (276, 156, 20, 20,  40,  52, True), (256, 148, 20, 20,  96,  48, True),
        (328,  96, 32, 32, 184,  44, True), (348, 156, 20, 20,  48, 140, True),
        (256,  72, 32, 32, 112, 112, True), (300, 152, 20, 20, 160, 108, True),
        (296,  68, 32, 32,  32, 192, True), (456, 144, 20, 20, 128, 204, True),
        (396, 152, 20, 20, 204, 172, True),
    ]),
    32: (256, 256, [
        (256, 156, 20, 20,  80,  32, True), (492, 144, 20, 20, 176,  32, True),
        (412, 144, 20, 20,  32,  76, True), (432, 144, 20, 20, 140,  92, True),
        (300, 152, 20, 20, 204, 108, True), (452, 148, 20, 20,  32, 160, True),
        (384, 148, 20, 20, 108, 144, True), (472, 144, 20, 20,  76, 204, True),
        (364, 144, 20, 20, 156, 204, True),
    ]),
    33: (256, 256, [
        (472, 156, 20, 20,  32,  32, True), (420, 160, 20, 20, 128,  32, True),
        (336,  80, 32, 32, 192,  32, True), (308, 156, 20, 20,  32, 124, True),
        (284,  88, 20, 20,  92, 108, True), (368, 164, 20, 20, 128, 112, True),
        (348, 164, 20, 20, 204, 108, True), (452, 156, 20, 20, 188, 156, True),
        (468,  76, 32, 32,  32, 192, True), (328, 156, 20, 20, 112, 204, True),
    ]),
    34: (320, 256, [
        (452, 128, 20, 20,  44,  44, True), (400, 124, 20, 20, 116,  72, True),
        (472, 128, 20, 20, 172,  32, True), (396,  32, 32, 32, 256,  32, True),
        (360, 132, 20, 20,  76, 120, True), (340, 132, 20, 20, 156, 124, True),
        (380, 124, 20, 20, 220, 140, True), (492, 128, 20, 20, 264, 144, True),
        (428,  32, 32, 32,  32, 192, True), (380, 144, 20, 20, 148, 200, True),
    ]),
}

MAP_FAMILY_VID_BASES: Tuple[int, ...] = (
    VID_AREA_BASE, VID_ALG_BASE, VID_MINIMAP_BASE,
    VID_MODEL_H_BASE, VID_MODEL_M_BASE, VID_MODEL_L_BASE, VID_MODEL_C_BASE,
    VID_MODEL_R_BASE, VID_MODEL_G1T_BASE, VID_OPL2_BASE, VID_OPL2W_BASE,
    VID_COLL_BASE, VID_GND_SDF_BASE, VID_FAR_SDF_BASE, VID_GND_G1T_BASE,
    VID_LOW_G1T_BASE, VID_FAR_G1T_BASE, VID_CELL_NOENTER_BASE, VID_CELL_SOUKA_BASE,
    VID_CELL_BURNED_BASE, VID_CELL_SLOPE_BASE, VID_CELL_STEP_BASE,
    VID_BRIEF_BASE_BIN, VID_BRIEF_GND_BIN, VID_BRIEF_BASE_G1T,
    VID_BRIEF_GND_G1T, VID_BRIEF_HEIGHT, VID_ACT_BASE, VID_SNDSTG_BASE,
    VID_WINCAM_BASE,
)

S27_MAP_VIDS = frozenset(base + 27 for base in MAP_FAMILY_VID_BASES)
