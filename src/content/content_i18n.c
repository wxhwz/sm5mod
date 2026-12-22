/* ============================================================================
 * content_i18n.c - Multi-Language String Tables for Special Content Port
 * ============================================================================ */
#include "content_i18n.h"
#include "content_common.h"
#include <string.h>

/* Official PS2 Special Traditional Chinese (Big5) movie titles for id 192..255 */
static const char *const k_movie_titles_tw[CONTENT_I18N_MOVIE_EXT_COUNT] = {
    "\xA5\xFA\xBA\x61\xB9\x43\xC0\xB8\xB9\x77\xC4\xFD",             /* [192] 光榮遊戲預覽 */
    "\xAA\x65\xA5\x5F\xA7\xAF\xBD\xBA",                             /* [193] 河北妖蝶 */
    "\xBB\xA4\xA4\x48\xAA\xBA\xAA\xE2\xAA\xDA",                     /* [194] 誘人的芬芳 */
    "\xB7\x73\xA4\xD1\xA6\x61",                                     /* [195] 新天地 */
    "\xBB\x50\xAC\xFC\xB1\x4E\xA6\x40\xBE\xD4",                     /* [196] 與美將共戰 */
    "\xAE\x69\xB6\x7D\xC2\xF9\xC1\x6C",                             /* [197] 展開雙翼 */
    "\xB7\x73\xA5\x40\xA5\x4E\xAA\xBA\xA6\xE2\xB1\x6D",             /* [198] 新世代的色彩 */
    "\xA8\x4D\xBE\xD4\xAB\x65\xA4\x69",                             /* [199] 決戰前夕 */
    "\xBC\x72\xB1\xFE\xB9\x4C\xAB\xE1",                             /* [200] 廝殺過後 */
    "\xB4\xC2\xA9\xFA\xA4\xEB\xAD\xB8\xBB\x52",                     /* [201] 朝明月飛舞 */
    "\xAC\xFC\xAA\xBA\xB7\xA5\xAD\x50",                             /* [202] 美的極致 */
    "\xC5\x51\xB9\x44\xAA\xBA\xB7\x4E\xB8\x71",                     /* [203] 霸道的意義 */
    "\xA6\xDB\xAD\x74\xAA\xBA\xC4\x7E\xA9\xD3\xAA\xCC",             /* [204] 自負的繼承者 */
    "\xA6\x57\xAA\xF9\xA8\x53\xB8\xA8",                             /* [205] 名門沒落 */
    "\xB3\x71\xA9\xB9\xB7\x73\xA5\x40\xA5\x4E\xA4\xA7\xB9\x44",     /* [206] 通往新世代之道 */
    "\xA8\x4D\xA4\xDF",                                             /* [207] 決心 */
    "\xB7\x73\xAA\xBA\xA4\x40\xA8\x42",                             /* [208] 新的一步 */
    "\xA8\x73\xB7\xA5\xAA\xBA\xA4\xD1\xA4\x55",                     /* [209] 究極的天下 */
    "\xB5\xC2\xB2\x4D\xC2\xC2\xBA\x41",                             /* [210] 肅清舊態 */
    "\xA4\xCF\xAB\x71\xAA\xBA\xB7\x4E\xB9\xCF",                     /* [211] 反叛的意圖 */
    "\xA4\xF7\xA4\x6C\xA4\xA7\xB9\x44",                             /* [212] 父子之道 */
    "\xA6\x4C\xB6\x48\xB2\x60\xA8\xE8\xAA\xBA\xC1\xDB\xB0\x6D",     /* [213] 印象深刻的邂逅 */
    "\xA5\x48\xBC\xC4\xA4\x48\xA8\xAD\xA4\xC0\xA6\x41\xB7\x7C",     /* [214] 以敵人身分再會 */
    "\xBC\xF6\xA6\xE5\xC6\x46\xBB\xEE\xAA\xBA\xA6\x40\xBB\xEF",     /* [215] 熱血靈魂的共鳴 */
    "\xA5\xDF\xBB\x7D",                                             /* [216] 立誓 */
    "\xB9\xDA\xB7\x51\xAA\xF1\xA6\x62\xB2\xB4\xAB\x65",             /* [217] 夢想近在眼前 */
    "\xB9\xDA\xA4\xA7\xAF\x7D\xB7\xC0",                             /* [218] 夢之破滅 */
    "\xB5\xB4\xA4\xA3\xB9\x48\xAD\x49\xAA\xBA\xBB\x7D\xA8\xA5",     /* [219] 絕不違背的誓言 */
    "\xB9\xF1\xB7\x73\xAA\xBA\xB9\x44\xB8\xF4",                     /* [220] 嶄新的道路 */
    "\xB3\xF8\xB5\xAA\xA4\x60\xA5\x44\xA4\xA7\xAE\xA6",             /* [221] 報答亡主之恩 */
    "\xB9\xE7\xC0\x52\xAA\xBA\xB1\xD2\xB5\x7B",                     /* [222] 寧靜的啟程 */
    "\xBB\x50\xA4\xB3\xA4\x48\xA6\x40\xB6\x69",                     /* [223] 與仇人共進 */
    "\xBE\xA4\xA9\xFA\xAA\xBA\xAD\xB1\xBB\xAA",                     /* [224] 黎明的面貌 */
    "\xC3\xF8\xA5\x48\xA7\xD1\xC3\x68\xAA\xBA\xC2\xC2\xAB\xEB",     /* [225] 難以忘懷的舊恨 */
    "\xA5\xFD\xBE\x57\xA4\xA7\xAA\xA7",                             /* [226] 先鋒之爭 */
    "\xB5\x4A\xAB\xE6",                                             /* [227] 焦急 */
    "\xAE\x49\xB8\xAE\xAD\x78\xAF\xAB\xA4\xA7\xAB\x65",             /* [228] 埋葬軍神之前 */
    "\xA4\xD1\xA4\xA7\xB2\x5C",                                     /* [229] 天之淚 */
    "\xA9\x4D\xB8\xD1\xAA\xBA\xB4\xA3\xC4\xB3",                     /* [230] 和解的提議 */
    "\xB8\xF3\xB6\x56\xAB\xE8\xAB\xEB",                             /* [231] 跨越怨恨 */
    "\xBB\x7D\xA8\xA5",                                             /* [232] 誓言 */
    "\xBB\x7D\xB3\xB7\xAE\xA2\xA9\xF3\xBC\xE0\xC3\xF6",             /* [233] 誓雪恥於潼關 */
    "\xAE\x69\xB6\x7D\xAC\x79\xAE\xF6\xA4\xA7\xAE\xC8",             /* [234] 展開流浪之旅 */
    "\xA4\xAC\xA4\xA3\xAC\xDB\xAE\x65\xAA\xBA\xA5\x44\xB1\x71",     /* [235] 互不相容的主從 */
    "\xB3\xB4\xA8\xC0",                                             /* [236] 陷阱 */
    "\xA8\xFC\xA4\x6A\xBC\x77\xA4\xA7\xA4\xDE\xBE\xC9",             /* [237] 受大德之引導 */
    "\xBB\x50\xA4\xAF\xAA\xCC\xAA\xBA\xB1\xB5\xC4\xB2",             /* [238] 與仁者的接觸 */
    "\xA7\xE1\xA6\xB1",                                             /* [239] 扭曲 */
    "\xB2\xB4\xAB\x65\xAA\xBA\xA4\xB3\xBC\xC4",                     /* [240] 眼前的仇敵 */
    "\xB3\xCC\xAB\xE1\xA4\x40\xBC\x43",                             /* [241] 最後一劍 */
    "\xBB\xB4\xAD\xB7\xA7\x6A\xA9\xD8\xA4\xA7\xAC\x47\xB6\x6D",     /* [242] 輕風吹拂之故鄉 */
    "\xA7\xEB\xA8\xAD\xA9\xF3\xB6\xC3\xA5\x40\xBA\x78\xB4\xF5",     /* [243] 投身於亂世漩渦 */
    "\xB5\xDE\xAA\xDE",                                             /* [244] 萌芽 */
    "\xBC\xB7\xB6\x7D\xAF\x51\xB6\xB3\xA4\xA7\xAD\xB7",             /* [245] 撥開烏雲之風 */
    "\xBA\xF2\xBA\xF2\xAC\xDB\xC3\xB4\xAA\xBA\xAC\xF5\xBD\x75",     /* [246] 緊緊相繫的紅線 */
    "\xB2\x6F\xB2\xCC",                                             /* [247] 牽絆 */
    "\xA6\x62\xA5\xFA\xA8\x7E\xA4\xA7\xA4\xA4",                     /* [248] 在光芒之中 */
    "\xB3\x51\xA4\xEB\xA5\xFA\xA9\xD2\xC5\xA2\xB8\x6E\xA4\xA7\xC0\x73", /* [249] 被月光所籠罩之龍 */
    "\xB7\x4C\xAE\x7A\xAA\xBA\xA4\xF5\xB5\x4B",                     /* [250] 微弱的火焰 */
    "\xA8\xAD\xAC\xB0\xC0\x73\xA4\xA7\xA9\x64",                     /* [251] 身為龍之妻 */
    "\xA4\xD1\xA4\x48\xA6\x58\xA4\x40",                             /* [252] 天人合一 */
    "\xC2\xF9\xAC\x50\xA5\xE6\xBE\x57",                             /* [253] 雙星交鋒 */
    "\xA9\x62\xAC\x79",                                             /* [254] 奔流 */
    "\xB7\xD3\xAB\x47\xBE\xA4\xA9\xFA\xA4\xA7\xA4\xF5\xB5\x4B",     /* [255] 照亮黎明之火焰 */
};

/* Official PS2 Special English (SLUS_217.74 @ 0x00379380) movie titles for id 192..255 */
static const char *const k_movie_titles_en[CONTENT_I18N_MOVIE_EXT_COUNT] = {
    "KOEI Game Previews",                /* [192] */
    "The Enchanter of He Bei",           /* [193] */
    "Enticed by the Scent of Battle",    /* [194] */
    "From New Grounds",                  /* [195] */
    "In the Eye of the Beholder",        /* [196] */
    "An Unlikely Pairing",               /* [197] */
    "A Dazzling Future",                 /* [198] */
    "Before the Battle",                 /* [199] */
    "After the Heat of Battle",          /* [200] */
    "In the Moonlight",                  /* [201] */
    "The Never-Ending Quest",            /* [202] */
    "The Meaning of Conquest",           /* [203] */
    "Taming the Wild Beast",             /* [204] */
    "Former Glory",                      /* [205] */
    "The Path Forward",                  /* [206] */
    "A Decision is Made",                /* [207] */
    "A New Step Forward",                /* [208] */
    "A Declaration of War",              /* [209] */
    "Starting from Scratch",             /* [210] */
    "The Beginnings of a Rebellion",     /* [211] */
    "The Fate of Father and Son",        /* [212] */
    "A New Encounter",                   /* [213] */
    "Friends become Enemies",            /* [214] */
    "Kindred Spirits",                   /* [215] */
    "A Promise Made on Horseback",       /* [216] */
    "Riding Toward Destiny",             /* [217] */
    "The Death of a Dream",              /* [218] */
    "An Unbreakable Vow",                /* [219] */
    "A New Direction",                   /* [220] */
    "To Repay a Debt",                   /* [221] */
    "A Peaceful Farewell",               /* [222] */
    "Side-by-side with the Enemy",       /* [223] */
    "A Grudging Truce",                  /* [224] */
    "Past Transgressions",               /* [225] */
    "Champing at the Bit",               /* [226] */
    "Appreciation and Annoyance",        /* [227] */
    "The End in Sight",                  /* [228] */
    "Tears from Heaven",                 /* [229] */
    "The Olive Branch",                  /* [230] */
    "The Past Forgiven",                 /* [231] */
    "Moving On",                         /* [232] */
    "A Vow of Revenge",                  /* [233] */
    "Faith Lost",                        /* [234] */
    "A Troubling Order",                 /* [235] */
    "Double-crossed",                    /* [236] */
    "The Path of Virtue",                /* [237] */
    "In the Presence of Greatness",      /* [238] */
    "A Corrupt Justice",                 /* [239] */
    "The Final Duel in Sight",           /* [240] */
    "Resolution",                        /* [241] */
    "A New Life, a New Path",            /* [242] */
    "Into the Fray",                     /* [243] */
    "In the Warmth of the Setting Sun",  /* [244] */
    "Southeast Wind",                    /* [245] */
    "Two Souls Intertwine",              /* [246] */
    "A Deepening Bond",                  /* [247] */
    "In the Soft Glow",                  /* [248] */
    "Hand in Hand",                      /* [249] */
    "A Weakening Flame",                 /* [250] */
    "A Doting Wife",                     /* [251] */
    "Peach Blossoms",                    /* [252] */
    "Clash of Titans",                   /* [253] */
    "The Flood",                         /* [254] */
    "Arrows Burning Bright",             /* [255] */
};

static const content_sp_weapon_name_t k_sp_weapons_tw[CONTENT_I18N_SP_WEAPON_COUNT] = {
    {  60u, "\xA6\xB6\xB3\xB6\xA4\xF6" },         /* ZhangHe T0 */
    {  61u, "\xAB\x43\xC0\x73\xA4\xF6" },         /* ZhangHe T1 */
    {  62u, "\xA5\xD5\xAA\xEA\xA4\xF6" },         /* ZhangHe T2 */
    {  66u, "\xA4\xD1\xB3\x65\xBC\x43" },         /* CaoPi T0   */
    {  67u, "\xA6\x61\xB7\x6E\xBC\x43" },         /* CaoPi T1   */
    {  68u, "\xA4\x48\xBE\xDE\xBC\x43" },         /* CaoPi T2   */
    {  69u, "\xAA\xEA\xBC\xB3\xBC\xDE\xAF\x54" }, /* TaishiCi T0 */
    {  70u, "\xAA\xEA\xAD\xCB\xBC\xEC\xAF\x54" }, /* TaishiCi T1 */
    {  71u, "\xAA\xEA\xB1\xD9\xB8\x48\xAF\x54" }, /* TaishiCi T2 */
    {  81u, "\xB1\xDB\xAD\xB7" },                 /* LingTong T0 */
    {  82u, "\xAF\x50\xAD\xB7" },                 /* LingTong T1 */
    {  83u, "\xAF\x65\xAD\xB7" },                 /* LingTong T2 */
    {  90u, "\xAF\x7D\xAD\x78" },                 /* MaChao T0   */
    {  91u, "\xAF\x7D\xA4\x73" },                 /* MaChao T1   */
    {  92u, "\xAF\x7D\xB4\x50" },                 /* MaChao T2   */
    { 120u, "\xBB\x41\xA4\xEB" },                 /* Yueying T0  */
    { 121u, "\xAC\xF5\xA4\xEB" },                 /* Yueying T1  */
    { 122u, "\xBB\x61\xA4\xEB" },                 /* Yueying T2  */
};

/* Official PS2 Special English (SLUS_217.74 @ file 0x27A220) SP weapon names */
static const content_sp_weapon_name_t k_sp_weapons_en[CONTENT_I18N_SP_WEAPON_COUNT] = {
    {  60u, "Phoenix Talons" },   {  61u, "Dragon's Claws" },    {  62u, "White Tiger" },
    {  66u, "Heaven's Blade" },   {  67u, "Kingdom's Pride" },   {  68u, "Leader of Men" },
    {  69u, "Wolf Slayer" },      {  70u, "Tiger Slayer" },      {  71u, "Apollyon" },
    {  81u, "Cyclone" },          {  82u, "Typhoon" },           {  83u, "Hurricane" },
    {  90u, "Ruination" },        {  91u, "Storm Breaker" },     {  92u, "Mountain Mover" },
    { 120u, "Jade Crescent" },    { 121u, "Sapphire Crescent" }, { 122u, "Opal Crescent" },
};

static const char *const k_factions_tw[CONTENT_I18N_FACTION_EXT_COUNT] = {
    "\xB1\xE4\xA5\x41\xAD\x78", /* 曹丕軍 */
    "\xB0\x4B\xC3\xD3\xAD\x78", /* 袁譚軍 */
    "\xBC\x42\xED\xD9\xAD\x78", /* 劉繇軍 */
};
/* Official PS2 Special English (SLUS_217.74 @ 0x00378DA0 [17..19]) */
static const char *const k_factions_en[CONTENT_I18N_FACTION_EXT_COUNT] = {
    "Cao Pi's Forces",
    "Yuan Tan's Forces",
    "Liu Yong's Forces",
};

static const char *const k_stages_tw[CONTENT_I18N_STAGE_EXT_COUNT] = {
    "\xA6\xBF\xAA\x46\xA4\xA7\xBE\xD4",         /* 江東之戰 */
    "\xAA\x65\xA5\x5F\xB1\xBD\xBF\xBA\xBE\xD4", /* 河北掃蕩戰 */
    "\xBC\xE0\xC3\xF6\xA4\xA7\xBE\xD4",         /* 潼關之戰 */
    "\xC0\xE1\xB6\xB7\xA4\x66\xA4\xA7\xBE\xD4", /* 濡須口之戰 */
    "\xB5\xF3\xAB\x46\xA4\xA7\xBE\xD4",         /* 街亭之戰 */
};
/* Official PS2 Special English (SLUS_217.74 @ 0x00378DF0 [24..28]) */
static const char *const k_stages_en[CONTENT_I18N_STAGE_EXT_COUNT] = {
    "Battle of Jiang Dong",
    "Struggle at He Bei",
    "Battle of Tong Gate",
    "Battle of Ru Xu Kou",
    "Battle of Jie Ting",
};

static const char *const k_officers_tw[CONTENT_I18N_OFFICER_EXT_COUNT] = {
    "\xAB\x4A\xBF\xEF", /* 侯選 */
    "\xA6\xA8\xA9\x79", /* 成宜 */
    "\xB5\x7B\xBB\xC8", /* 程銀 */
    "\xB7\xA8\xAC\xEE", /* 楊秋 */
    "\xB1\xE7\xBF\xB3", /* 梁興 */
};
/* Official PS2 Special English (SLUS_217.74 @ 0x2B1580..0x2B15C0) */
static const char *const k_officers_en[CONTENT_I18N_OFFICER_EXT_COUNT] = {
    "Hou Xuan", "Cheng Yi", "Cheng Yin", "Yang Qiu", "Liang Xing",
};

static const char *const k_mh_weapons_tw[3] = {
    "\xBF\x45\xBE\x5F", /* 激震 */
    "\xBC\xEC\xA4\x73", /* 潰山 */
    "\xBB\xEF\xB0\xCA", /* 鳴動 */
};
/* T0 "Earth Shaker" verbatim from PS3 Empires EU LINKDATA[41]; T1/T2 PSP Special tiers */
static const char *const k_mh_weapons_en[3] = {
    "Earth Shaker", "Mountain Crusher", "Thunder Roar",
};

static const char *const k_bgm_scen_tw[CONTENT_I18N_BGM_EXT_COUNT] = {
    "\xBC\xE0\xC3\xF6\xA4\xA7\xBE\xD4",             /* 潼關之戰 */
    "\xC0\xE1\xB6\xB7\xA4\x66\xA4\xA7\xBE\xD4",     /* 濡須口之戰 */
    "\xB5\xF3\xAB\x46\xA4\xA7\xBE\xD4",             /* 街亭之戰 */
};

/* Official PS2 Special English (SLUS_217.74 @ file 0x279710) */
static const char *const k_bgm_scen_en[CONTENT_I18N_BGM_EXT_COUNT] = {
    "Battle of Tong Gate",
    "Battle of Ru Xu Kou",
    "Battle of Jie Ting",
};

static const content_bgm_label_t k_bgm_label_ext[CONTENT_I18N_BGM_EXT_COUNT] = {
    { "ANGER AND",  "GRUDGE"    },
    { "NIGHT RAID", ""          },
    { "THE CREST",  "OF THIRST" },
};

static int i18n_is_tw(void)
{
    const sm5_exe_profile_t *prof = cnt_exe_profile();
    return (prof && prof->lang_tag && _stricmp(prof->lang_tag, "tw") == 0);
}

const char *content_i18n_movie_title_ext(uint32_t ext_idx)
{
    if (ext_idx >= CONTENT_I18N_MOVIE_EXT_COUNT) return "";
    return i18n_is_tw() ? k_movie_titles_tw[ext_idx] : k_movie_titles_en[ext_idx];
}

const char *content_i18n_bgm_scen_ext(uint32_t ext_idx)
{
    if (ext_idx >= CONTENT_I18N_BGM_EXT_COUNT) return "";
    return i18n_is_tw() ? k_bgm_scen_tw[ext_idx] : k_bgm_scen_en[ext_idx];
}

const content_bgm_label_t *content_i18n_bgm_label_ext(uint32_t ext_idx)
{
    if (ext_idx >= CONTENT_I18N_BGM_EXT_COUNT) return &k_bgm_label_ext[0];
    return &k_bgm_label_ext[ext_idx];
}

const content_sp_weapon_name_t *content_i18n_sp_weapon_entry(uint32_t idx)
{
    if (idx >= CONTENT_I18N_SP_WEAPON_COUNT) idx = 0u;
    return i18n_is_tw() ? &k_sp_weapons_tw[idx] : &k_sp_weapons_en[idx];
}

const char *content_i18n_faction_ext(uint32_t ext_idx)
{
    if (ext_idx >= CONTENT_I18N_FACTION_EXT_COUNT) return "";
    return i18n_is_tw() ? k_factions_tw[ext_idx] : k_factions_en[ext_idx];
}

const char *content_i18n_stage_ext(uint32_t ext_idx)
{
    if (ext_idx >= CONTENT_I18N_STAGE_EXT_COUNT) return "";
    return i18n_is_tw() ? k_stages_tw[ext_idx] : k_stages_en[ext_idx];
}

const char *content_i18n_gate25_name(void)
{
    /* Official PS2 Special English (SLUS_217.74 gate table [25][0]) */
    return i18n_is_tw() ? "\xA4\xF4\xAA\xF9" : "Floodgates";
}

const char *content_i18n_officer_ext(uint32_t ext_idx)
{
    if (ext_idx >= CONTENT_I18N_OFFICER_EXT_COUNT) return "";
    return i18n_is_tw() ? k_officers_tw[ext_idx] : k_officers_en[ext_idx];
}

const char *content_i18n_menghuo_name(void)
{
    return i18n_is_tw() ? "\xA9\x73\xC0\xF2" : "Meng Huo";
}

const char *content_i18n_yiji_name(void)
{
    return i18n_is_tw() ? "\xA5\xEC\xC4\x79" : "Yi Ji";
}

const char *content_i18n_menghuo_weapon_name(uint32_t tier)
{
    if (tier >= 3u) tier = 0u;
    return i18n_is_tw() ? k_mh_weapons_tw[tier] : k_mh_weapons_en[tier];
}
