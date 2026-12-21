/* ============================================================================
 * stage_profile.c - Per-Weather-Group & Per-Stage (35-Map) Render Profile Router
 *
 * 3-tier inheritance:
 *   Stage Override (35 maps)  -->  Weather Group (11 groups)  -->  Global INI
 *
 * Hot-path cost: 1 L1 dword load (stage map ID) + 1 compare; 2-level record
 * resolution runs only when the active stage ID changes or table edits
 * invalidate the cache. Zero binary patches, zero per-frame allocations,
 * zero background threads.
 * ============================================================================ */
#include "stage_profile.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_io.h"
#include "sm5_va.h"
#include "sm5_offsets.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SP_SUNNY_GROUP_MAX 1 /* G0 clear noon, G1 clear day */

/* Engine sky group per map_id: 0..22 from RG_StageEnv_MapTypeToSkyGroup_R98
 * (TW: 0x49C2F0); 23..34 matching content_map.c PS3 Empires / PS2 Special table. */
static const uint8_t k_stage_group[GFX_STAGE_COUNT] = {
    /* 00 HuangJin      clear        */ 0,
    /* 01 HuLaoGuan     snow/haze    */ 2,
    /* 02 XiaPi         overcast     */ 4,
    /* 03 WuJun         clear+clouds */ 1,
    /* 04 GuanDu        night        */ 5,
    /* 05 XuDu          clear+clouds */ 1,
    /* 06 ChangBan      sunset       */ 6,
    /* 07 ChiBi         night        */ 5,
    /* 08 ChengDu       overcast     */ 4,
    /* 09 JingZhou      rain/storm   */ 3,
    /* 0A HeFei         deep blue    */ 8,
    /* 0B DingJunShan   dawn         */ 7,
    /* 0C FanCheng      rain         */ 3,
    /* 0D YiLing        dawn         */ 7,
    /* 0E HanZhong      sunset+cloud */ 9,
    /* 0F ShiTing       clear        */ 0,
    /* 10 HeFeiXinCheng overcast     */ 4,
    /* 11 WuZhangYuan   night        */ 5,
    /* 12 Map0x12       clear        */ 0,
    /* 13 Map0x13       clear+clouds */ 1,
    /* 14 Map0x14       overcast     */ 4,
    /* 15 Map0x15       night        */ 5,
    /* 16 Map0x16       overcast     */ 4,
    /* 17 JiangDong     blue         */ 8,
    /* 18 HeBei         dawn         */ 7,
    /* 19 TongGuan      rain         */ 3,
    /* 1A RuXuKou       night        */ 5,
    /* 1B JieTing       clear(PS2)   */ 0,
    /* 1C Emp28         reddusk      */ 9,
    /* 1D Emp29         rain         */ 3,
    /* 1E Emp30         night        */ 5,
    /* 1F Emp31         dawn         */ 7,
    /* 20 NanMan32      nanman(G10)  */ 10,
    /* 21 Emp33         blue         */ 8,
    /* 22 Emp34         rain         */ 3
};

static const char *const k_stage_names[GFX_STAGE_COUNT] = {
    "HuangJin",  "HuLaoGuan", "XiaPi",     "WuJun",     "GuanDu",  "XuDu",
    "ChangBan",  "ChiBi",     "ChengDu",   "JingZhou",  "HeFei",   "DingJunShan",
    "FanCheng",  "YiLing",    "HanZhong",  "ShiTing",   "HeFeiXC", "WuZhangYuan",
    "Map0x12",   "Map0x13",   "Map0x14",   "Map0x15",   "Map0x16",
    "JiangDong", "HeBei",     "TongGuan",  "RuXuKou",   "JieTing",
    "Emp28",     "Emp29",     "Emp30",     "Emp31",     "NanMan32","Emp33", "Emp34"
};

static const char *const k_group_names[GFX_STAGE_GROUP_MAX] = {
    "G0-clear", "G1-day", "G2-haze", "G3-fog", "G4-overcast",
    "G5-night", "G6-dusk", "G7-dawn", "G8-blue", "G9-reddusk", "G10-nanman"
};

/* ---- Runtime Configuration & Table State ---- */
static struct {
    int   enable;
    float water_sunny_default;
    float water_other_default;
} g_sp_cfg = { 1, 2.00f, 6.00f };

static gfx_stage_rec_t g_group_rows[GFX_STAGE_GROUP_MAX];
static gfx_stage_rec_t g_stage_rows[GFX_STAGE_MAX];

static int             g_sp_installed = 0;
static int             g_sp_sid_cache = -2;
static uint32_t        g_sp_gen_cache = 0u;
static int             g_sp_has_cache = 0;
static gfx_stage_rec_t g_sp_resolved_cache;
static uint32_t        g_sp_gen       = 1u;
static uint32_t        g_stat_switches = 0u;
static uint32_t        g_stat_unknown  = 0u;

static inline int sp_opt_float_eq(float a, float b)
{
    if (a < 0.0f && b < 0.0f)
        return 1;
    if (a < 0.0f || b < 0.0f)
        return 0;
    return fabsf(a - b) < 0.001f;
}

static inline float sp_clamp_water_def(float v)
{
    if (!(v >= 0.05f)) return 0.05f;
    if (v > 20.0f)     return 20.0f;
    return v;
}

void gfx_stage_prof_get_group_defaults(int group_id, gfx_stage_rec_t *out)
{
    int sunny;

    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    sunny = (group_id >= 0 && group_id <= SP_SUNNY_GROUP_MAX);

    out->fog_mode          = sunny ? 1 : 0;      /* sunny: custom fog; others: vanilla */
    out->clarity_preset    = -1;                 /* inherit global Fog.ClarityPreset */
    out->water_clarity     = -1.0f;              /* inherit WaterSunnyDefault / WaterOtherDefault */
    out->pbr_stage_fill    = -1.0f;              /* inherit global PBR.StageFillStr */
    out->pbr_hemi_strength = -1.0f;              /* inherit global PBR.HemiStrength */

    /* User-tuned weather-group defaults:
     *   G2 (haze):  disable PBR backlight fill & hemisphere ambient (0.0 / 0.0)
     *   G5 (night): boost PBR hemisphere ambient to 1.5 */
    if (group_id == 2) {
        out->pbr_stage_fill    = 0.0f;
        out->pbr_hemi_strength = 0.0f;
    } else if (group_id == 5) {
        out->pbr_hemi_strength = 1.5f;
    }
}

void gfx_stage_prof_get_stage_defaults(int stage_id, gfx_stage_rec_t *out)
{
    (void)stage_id;
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    /* Every stage defaults to inheriting its weather group across all fields */
    out->fog_mode          = -1;
    out->clarity_preset    = -1;
    out->water_clarity     = -1.0f;
    out->pbr_stage_fill    = -1.0f;
    out->pbr_hemi_strength = -1.0f;
}

static int sp_rec_equal(const gfx_stage_rec_t *a, const gfx_stage_rec_t *b)
{
    if (!a || !b)
        return 0;
    if (a->fog_mode != b->fog_mode || a->clarity_preset != b->clarity_preset)
        return 0;
    if (!sp_opt_float_eq(a->water_clarity, b->water_clarity))
        return 0;
    if (!sp_opt_float_eq(a->pbr_stage_fill, b->pbr_stage_fill))
        return 0;
    if (!sp_opt_float_eq(a->pbr_hemi_strength, b->pbr_hemi_strength))
        return 0;
    return 1;
}

int gfx_stage_prof_group_is_default(int group_id, const gfx_stage_rec_t *r)
{
    gfx_stage_rec_t def;
    if (!r || group_id < 0 || group_id >= GFX_STAGE_GROUP_MAX)
        return 1;
    gfx_stage_prof_get_group_defaults(group_id, &def);
    return sp_rec_equal(r, &def);
}

int gfx_stage_prof_stage_is_default(int stage_id, const gfx_stage_rec_t *r)
{
    gfx_stage_rec_t def;
    if (!r || stage_id < 0 || stage_id >= GFX_STAGE_COUNT)
        return 1;
    gfx_stage_prof_get_stage_defaults(stage_id, &def);
    return sp_rec_equal(r, &def);
}

void gfx_stage_prof_resolve_stage(int stage_id, gfx_stage_rec_t *out)
{
    int grp;
    const gfx_stage_rec_t *st;
    const gfx_stage_rec_t *gr;
    float grp_water;

    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    if (stage_id < 0 || stage_id >= GFX_STAGE_COUNT) {
        gfx_stage_prof_get_stage_defaults(stage_id, out);
        return;
    }

    grp = (int)k_stage_group[stage_id];
    if (grp < 0 || grp >= GFX_STAGE_GROUP_MAX)
        grp = 0;
    st = &g_stage_rows[stage_id];
    gr = &g_group_rows[grp];

    grp_water = (gr->water_clarity >= 0.0f)
                ? gr->water_clarity
                : ((grp <= SP_SUNNY_GROUP_MAX)
                   ? sp_clamp_water_def(g_sp_cfg.water_sunny_default)
                   : sp_clamp_water_def(g_sp_cfg.water_other_default));

    out->fog_mode          = (st->fog_mode >= 0) ? st->fog_mode : gr->fog_mode;
    out->clarity_preset    = (st->clarity_preset >= 0) ? st->clarity_preset : gr->clarity_preset;
    out->water_clarity     = (st->water_clarity >= 0.0f) ? st->water_clarity : grp_water;
    out->pbr_stage_fill    = (st->pbr_stage_fill >= 0.0f) ? st->pbr_stage_fill : gr->pbr_stage_fill;
    out->pbr_hemi_strength = (st->pbr_hemi_strength >= 0.0f) ? st->pbr_hemi_strength : gr->pbr_hemi_strength;
}

static void sp_populate_defaults(int preserve_custom_water)
{
    int i;
    if (!preserve_custom_water) {
        for (i = 0; i < GFX_STAGE_GROUP_MAX; i++)
            gfx_stage_prof_get_group_defaults(i, &g_group_rows[i]);
        for (i = 0; i < GFX_STAGE_MAX; i++)
            gfx_stage_prof_get_stage_defaults(i, &g_stage_rows[i]);
    }
    gfx_stage_prof_invalidate_cache();
}

int gfx_stage_prof_reset_defaults(void)
{
    int i, changed = 0;

    for (i = 0; i < GFX_STAGE_GROUP_MAX; i++) {
        if (!gfx_stage_prof_group_is_default(i, &g_group_rows[i])) {
            changed = 1;
            break;
        }
    }
    if (!changed) {
        for (i = 0; i < GFX_STAGE_COUNT; i++) {
            if (!gfx_stage_prof_stage_is_default(i, &g_stage_rows[i])) {
                changed = 1;
                break;
            }
        }
    }
    if (changed)
        sp_populate_defaults(0);
    return changed;
}

static void on_sp_enable_changed(const sm5_param_t *p)
{
    (void)p;
    gfx_stage_prof_invalidate_cache();
}

static void on_sp_water_default_changed(const sm5_param_t *p)
{
    (void)p;
    if (g_sp_installed)
        sp_populate_defaults(1);
}

static gfx_stage_table_view_t g_stage_table_view = {
    2u,
    GFX_STAGE_COUNT,
    g_stage_rows,
    k_stage_group,
    k_stage_names,
    k_group_names,
    gfx_stage_prof_invalidate_cache,
    GFX_STAGE_GROUP_MAX,
    g_group_rows
};

static const sm5_param_t k_stage_prof_params[] = {
    { "StageProfile", "Enable", "SM5GFX_STAGE_PROF", "Per-Stage Render Profile",
      "Route Fog, Water clarity, PBR backlight fill & hemisphere ambient by weather group (G0..G10) and per-stage overrides",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE, SM5_PF_NONE, &g_sp_cfg.enable,
      0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, on_sp_enable_changed },
    { "StageProfile", "WaterSunnyDefault", "SM5GFX_STAGE_WATER_SUNNY", "Sunny Stage Water Clarity",
      "Default Beer-Lambert absorption density on G0/G1 sunny weather groups (lower = clearer)",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_sp_cfg.water_sunny_default,
      0, 2.00, 0.05, 20.0, 0.25, NULL, NULL, 0, "StageProfile.Enable", NULL,
      on_sp_water_default_changed },
    { "StageProfile", "WaterOtherDefault", "SM5GFX_STAGE_WATER_OTHER", "Non-Sunny Stage Water Clarity",
      "Default Beer-Lambert absorption density on G2..G10 non-sunny weather groups",
      SM5_PARAM_FLOAT, SM5_APPLY_LIVE, SM5_PF_NONE, &g_sp_cfg.water_other_default,
      0, 6.00, 0.05, 20.0, 0.25, NULL, NULL, 0, "StageProfile.Enable", NULL,
      on_sp_water_default_changed },
    { "StageProfile", "StageTable", NULL, "Weather Group & 35-Stage Override Table",
      "Structured 11 weather-group + 35-stage editor for Fog, Water, PBR Backlight Fill & Hemisphere Ambient",
      SM5_PARAM_TABLE, SM5_APPLY_LIVE, SM5_PF_NO_SAVE, &g_stage_table_view,
      GFX_STAGE_COUNT, 0, 0, 0, 0, NULL, NULL, 0, "StageProfile.Enable", NULL, NULL },
};

void gfx_stage_prof_register_params(void)
{
    sm5_param_register_list(k_stage_prof_params, SM5_ARRAY_LEN(k_stage_prof_params));
}

void gfx_stage_prof_invalidate_cache(void)
{
    /* Only bump the atomic generation; render-thread cache fields are owned by gfx_stage_prof_cur() */
    __atomic_add_fetch(&g_sp_gen, 1u, __ATOMIC_RELEASE);
}

uint32_t gfx_stage_prof_gen(void)
{
    return __atomic_load_n(&g_sp_gen, __ATOMIC_ACQUIRE);
}

int gfx_stage_prof_is_active(void)
{
    return (g_sp_installed && g_sp_cfg.enable) ? 1 : 0;
}

int gfx_stage_prof_id(void)
{
    int sid = GFX_STAGE_ID_UNKNOWN;

    if (!g_sp_installed || !g_sp_cfg.enable)
        return GFX_STAGE_ID_UNKNOWN;

    if (g_va.gfx.dat_stage_map_id) {
        int primary = *(const volatile int32_t *)g_va.gfx.dat_stage_map_id;
        if (primary >= 0 && primary < GFX_STAGE_COUNT)
            return primary;
    }

    if (g_va.gfx.dat_stage_rt_state) {
        int alt = *(const volatile int32_t *)(g_va.gfx.dat_stage_rt_state + SM5_OFF_STAGERT_MAP_ID);
        if (alt >= 0 && alt < GFX_STAGE_COUNT)
            sid = alt;
    }
    return sid;
}

int gfx_stage_prof_group(int stage_id)
{
    if (stage_id < 0 || stage_id >= GFX_STAGE_COUNT)
        return -1;
    return (int)k_stage_group[stage_id];
}

const char *gfx_stage_prof_name(int stage_id)
{
    if (stage_id < 0 || stage_id >= GFX_STAGE_COUNT)
        return "Unknown";
    return k_stage_names[stage_id];
}

const char *gfx_stage_prof_group_name(int group_id)
{
    if (group_id < 0 || group_id >= GFX_STAGE_GROUP_MAX)
        return "G?-unknown";
    return k_group_names[group_id];
}

const gfx_stage_rec_t *gfx_stage_prof_cur(void)
{
    int sid;
    uint32_t gen;

    if (!g_sp_installed || !g_sp_cfg.enable)
        return NULL;

    sid = gfx_stage_prof_id();
    gen = gfx_stage_prof_gen();
    if (sid == g_sp_sid_cache && gen == g_sp_gen_cache)
        return g_sp_has_cache ? &g_sp_resolved_cache : NULL;

    g_sp_sid_cache = sid;
    g_sp_gen_cache = gen;
    if (sid == GFX_STAGE_ID_UNKNOWN) {
        g_sp_has_cache = 0;
        g_stat_unknown++;
        return NULL;
    }

    gfx_stage_prof_resolve_stage(sid, &g_sp_resolved_cache);
    g_sp_has_cache = 1;
    g_stat_switches++;

    SM5_LOGI("stage_prof",
             "stage=0x%02X (%s) group=%d (%s) fog=%d clarity=%d water=%.2f fill=%.2f hemi=%.2f",
             sid, k_stage_names[sid], (int)k_stage_group[sid],
             gfx_stage_prof_group_name((int)k_stage_group[sid]),
             (int)g_sp_resolved_cache.fog_mode,
             (int)g_sp_resolved_cache.clarity_preset,
             (double)g_sp_resolved_cache.water_clarity,
             (double)g_sp_resolved_cache.pbr_stage_fill,
             (double)g_sp_resolved_cache.pbr_hemi_strength);
    return &g_sp_resolved_cache;
}

int gfx_stage_prof_fog_on(void)
{
    const gfx_stage_rec_t *r = gfx_stage_prof_cur();
    return (r && r->fog_mode > 0) ? 1 : 0;
}

float gfx_stage_prof_water_clarity(void)
{
    const gfx_stage_rec_t *r = gfx_stage_prof_cur();
    return r ? r->water_clarity : -1.0f;
}

float gfx_stage_prof_pbr_stage_fill(void)
{
    const gfx_stage_rec_t *r = gfx_stage_prof_cur();
    return r ? r->pbr_stage_fill : -1.0f;
}

float gfx_stage_prof_pbr_hemi_strength(void)
{
    const gfx_stage_rec_t *r = gfx_stage_prof_cur();
    return r ? r->pbr_hemi_strength : -1.0f;
}

/* ---- Override Persistence (<mod_dir>\config\stage_profiles.ini) ---- */
static void sp_get_override_path(char *out, size_t cap)
{
    _snprintf(out, cap, "%s\\config\\stage_profiles.ini", g_sm5_mod_dir);
    out[cap - 1] = '\0';
}

static char *sp_trim(char *s)
{
    size_t len;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                       s[len - 1] == '\r' || s[len - 1] == '\n')) {
        s[--len] = '\0';
    }
    return s;
}

/* Parse "fog_mode,clarity_preset,water_clarity[,pbr_stage_fill[,pbr_hemi_strength]]" */
static int sp_parse_rec_csv(const char *v, int allow_inherit_fog, gfx_stage_rec_t *out)
{
    char *endp = NULL;
    long fog_m, cl_p;
    double wc, pf = -1.0, ph = -1.0;

    fog_m = strtol(v, &endp, 0);
    if (!endp || *endp != ',') return 0;
    v = endp + 1;

    cl_p = strtol(v, &endp, 0);
    if (!endp || *endp != ',') return 0;
    v = endp + 1;

    wc = strtod(v, &endp);
    if (endp == v) return 0;

    if (*endp == ',') {
        v = endp + 1;
        pf = strtod(v, &endp);
        if (endp == v) return 0;
        if (*endp == ',') {
            v = endp + 1;
            ph = strtod(v, &endp);
            if (endp == v) return 0;
        }
    }

    if (allow_inherit_fog) {
        if (fog_m < -1) fog_m = -1;
        if (fog_m > 1)  fog_m = 1;
    } else {
        if (fog_m < 0) fog_m = 0;
        if (fog_m > 1) fog_m = 1;
    }

    if (cl_p < -1) cl_p = -1;
    if (cl_p > 1)  cl_p = 1;

    if (isfinite(wc) && wc >= 0.0) {
        if (wc < 0.05) wc = 0.05;
        if (wc > 20.0) wc = 20.0;
    } else {
        wc = -1.0;
    }

    if (isfinite(pf) && pf >= 0.0) {
        if (pf > 1.50) pf = 1.50;
    } else {
        pf = -1.0;
    }

    if (isfinite(ph) && ph >= 0.0) {
        if (ph > 1.50) ph = 1.50;
    } else {
        ph = -1.0;
    }

    out->fog_mode          = (int32_t)fog_m;
    out->clarity_preset    = (int32_t)cl_p;
    out->water_clarity     = (float)wc;
    out->pbr_stage_fill    = (float)pf;
    out->pbr_hemi_strength = (float)ph;
    return 1;
}

int gfx_stage_prof_load_overrides(void)
{
    char path[MAX_PATH];
    HANDLE hf;
    DWORD fsz, rd = 0;
    char *buf, *p, *nl;
    int loaded_groups = 0, loaded_stages = 0;

    sp_get_override_path(path, sizeof(path));
    hf = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                     NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE)
        return 0;

    fsz = GetFileSize(hf, NULL);
    if (fsz == INVALID_FILE_SIZE || fsz == 0u || fsz > 1024u * 256u) {
        CloseHandle(hf);
        return (fsz == 0u) ? 0 : -1;
    }

    buf = (char *)HeapAlloc(GetProcessHeap(), 0, (size_t)fsz + 1u);
    if (!buf) {
        CloseHandle(hf);
        return -1;
    }
    if (!ReadFile(hf, buf, fsz, &rd, NULL)) {
        HeapFree(GetProcessHeap(), 0, buf);
        CloseHandle(hf);
        return -1;
    }
    CloseHandle(hf);
    buf[rd] = '\0';

    p = buf;
    if (rd >= 3u && (unsigned char)p[0] == 0xEFu &&
        (unsigned char)p[1] == 0xBBu && (unsigned char)p[2] == 0xBFu)
        p += 3;

    while (*p) {
        char *line, *eq, *k, *v, *endp;
        gfx_stage_rec_t rec;

        nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        line = sp_trim(p);
        p = nl ? (nl + 1) : (p + strlen(p));

        if (!line[0] || line[0] == ';' || line[0] == '#' || line[0] == '[')
            continue;
        eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        k = sp_trim(line);
        v = sp_trim(eq + 1);

        if (_strnicmp(k, "Group", 5) == 0 ||
            ((k[0] == 'G' || k[0] == 'g') && k[1] >= '0' && k[1] <= '9')) {
            const char *num = (_strnicmp(k, "Group", 5) == 0) ? (k + 5) : (k + 1);
            long gid;
            endp = NULL;
            gid = strtol(num, &endp, 10);
            if (endp == num || *endp != '\0' || gid < 0 || gid >= GFX_STAGE_GROUP_MAX)
                continue;
            memset(&rec, 0, sizeof(rec));
            if (!sp_parse_rec_csv(v, 0, &rec))
                continue;
            g_group_rows[gid] = rec;
            loaded_groups++;
        } else if (_strnicmp(k, "Stage", 5) == 0) {
            long sid;
            endp = NULL;
            if (k[5] == '0' && (k[6] == 'x' || k[6] == 'X'))
                sid = strtol(k + 5, &endp, 16);
            else
                sid = strtol(k + 5, &endp, 10);
            if (endp == k + 5 || *endp != '\0' || sid < 0 || sid >= GFX_STAGE_COUNT)
                continue;
            memset(&rec, 0, sizeof(rec));
            if (!sp_parse_rec_csv(v, 1, &rec))
                continue;
            g_stage_rows[sid] = rec;
            loaded_stages++;
        }
    }

    HeapFree(GetProcessHeap(), 0, buf);
    if (loaded_groups > 0 || loaded_stages > 0) {
        gfx_stage_prof_invalidate_cache();
        SM5_LOGI("stage_prof", "Loaded %d weather-group + %d per-stage overrides from %s",
                 loaded_groups, loaded_stages, path);
    }
    return loaded_groups + loaded_stages;
}

int gfx_stage_prof_save_overrides(void)
{
    char path[MAX_PATH];
    char dir[MAX_PATH];
    char buf[8192];
    int pos = 0, i, written_grp = 0, written_stg = 0;

    _snprintf(dir, sizeof(dir), "%s\\config", g_sm5_mod_dir);
    dir[sizeof(dir) - 1] = '\0';
    CreateDirectoryA(dir, NULL);

    sp_get_override_path(path, sizeof(path));

    pos += _snprintf(buf + pos, sizeof(buf) - (size_t)pos,
                     "; _sm5mod weather-group & per-stage render profile overrides (non-default rows only)\r\n"
                     "; Format: fog_mode,clarity_preset,water_clarity,pbr_stage_fill,pbr_hemi_strength\r\n"
                     "; Sentinel: -1 / <0 = inherit parent (Stage -> WeatherGroup -> Global INI)\r\n"
                     "[WeatherGroupOverrides]\r\n");

    for (i = 0; i < GFX_STAGE_GROUP_MAX; i++) {
        const gfx_stage_rec_t *r = &g_group_rows[i];
        int n;
        if (gfx_stage_prof_group_is_default(i, r))
            continue;
        if (pos >= (int)sizeof(buf) - 160)
            break;
        n = _snprintf(buf + pos, sizeof(buf) - (size_t)pos,
                      "Group%02d = %d,%d,%.7g,%.7g,%.7g\r\n",
                      i, (int)r->fog_mode, (int)r->clarity_preset,
                      (double)r->water_clarity, (double)r->pbr_stage_fill,
                      (double)r->pbr_hemi_strength);
        if (n > 0) {
            pos += n;
            written_grp++;
        }
    }

    pos += _snprintf(buf + pos, sizeof(buf) - (size_t)pos,
                     "\r\n[StageOverrides]\r\n");

    for (i = 0; i < GFX_STAGE_COUNT; i++) {
        const gfx_stage_rec_t *r = &g_stage_rows[i];
        int n;
        if (gfx_stage_prof_stage_is_default(i, r))
            continue;
        if (pos >= (int)sizeof(buf) - 128)
            break;
        n = _snprintf(buf + pos, sizeof(buf) - (size_t)pos,
                      "Stage%02d = %d,%d,%.7g,%.7g,%.7g\r\n",
                      i, (int)r->fog_mode, (int)r->clarity_preset,
                      (double)r->water_clarity, (double)r->pbr_stage_fill,
                      (double)r->pbr_hemi_strength);
        if (n > 0) {
            pos += n;
            written_stg++;
        }
    }

    if (!sm5_io_write_atomic(path, buf, (uint32_t)pos)) {
        SM5_LOGW("stage_prof", "Failed to save stage overrides to %s", path);
        return 0;
    }
    SM5_LOGI("stage_prof", "Saved %d weather-group + %d per-stage overrides to %s",
             written_grp, written_stg, path);
    return 1;
}

int gfx_stage_prof_install(void)
{
    char sunny_list[96];
    int i, sl = 0;

    if (g_sp_installed)
        return 1;

    if (!g_va.gfx.dat_stage_map_id && !g_va.gfx.dat_stage_rt_state) {
        SM5_LOGW("stage_prof", "Stage map ID VAs unavailable in profile -> skipped");
        return 0;
    }

    sp_populate_defaults(0);
    gfx_stage_prof_load_overrides();
    g_sp_installed = 1;

    sunny_list[0] = '\0';
    for (i = 0; i < GFX_STAGE_COUNT; i++) {
        if (k_stage_group[i] <= SP_SUNNY_GROUP_MAX && sl < (int)sizeof(sunny_list) - 8) {
            sl += _snprintf(sunny_list + sl, sizeof(sunny_list) - (size_t)sl,
                            "%s0x%02X", sl ? "," : "", i);
        }
    }
    SM5_LOGI("stage_prof",
             "installed (enable=%d groups=%d stages=%d sunny=[%s] water_def=%.2f/%.2f)",
             g_sp_cfg.enable, GFX_STAGE_GROUP_MAX, GFX_STAGE_COUNT, sunny_list,
             (double)g_sp_cfg.water_sunny_default, (double)g_sp_cfg.water_other_default);
    return 1;
}

void gfx_stage_prof_shutdown(void)
{
    if (!g_sp_installed)
        return;
    SM5_LOGI("stage_prof", "stats: stage_switches=%u unknown_stage_reads=%u",
             g_stat_switches, g_stat_unknown);
    gfx_stage_prof_invalidate_cache();
    g_sp_installed = 0;
}
