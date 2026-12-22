/* ============================================================================
 * hd_vfs.c - Unified Official-Path HD Asset VFS (.sm5pak + Loose Overrides)
 *
 * Mount priority (highest wins):
 *   1. <overrides_dir>\<official_path_no_ext>\<NN>.dds  (loose, hot-reloadable)
 *   2. <packs_dir>\<sorted>.sm5pak                      (later pak overrides earlier)
 *   3. Stock LINKDATA archive                           (zero overhead fallback)
 *
 * Reads the official LINKDATA path pointer table directly from the active EXE
 * via g_va.vfs.dat_linkdata_paths + profile->linkdata_entry_count, normalizing
 * language suffixes (_uk/_us/_e/_j/_c/_k -> _t / bare fallback) so multi-language
 * EXEs can share the same HD texture packs and override directories.
 * ============================================================================ */
#include "hd_vfs.h"
#include "hd_dds.h"
#include "hd_sm5pak.h"
#include "sm5_exe_detect.h"
#include "sm5_log.h"
#include "sm5_lz4.h"
#include "sm5_va.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HD_BLOCK_RING_SIZE        128u
#define HD_MAX_HASH_CONTS         256u
#define HD_MAX_LINKDATA_ENTRIES   8192u
#define HD_EFFG1T_SUB0_STOCK_HASH 0x3B9EB49EDC739824ULL
#define HD_EFFG1T_SUB0_STOCK_CNT  122u

/* Global HD configuration & runtime telemetry */
hd_config_t         g_hd_cfg;
volatile hd_stats_t g_hd_stats;
static int          g_hd_cfg_initialized = 0;

struct hd_vfs_container_s {
    int               entry_id;          /* >= 0 for official entry, -1 for by_hash */
    uint64_t          sample_hash;       /* non-zero for by_hash */
    uint32_t          override_count;
    uint32_t          nrm_count;         /* companion normal maps mounted */
    hd_vfs_source_t  *slots[HD_MAX_TEX_PER_CONT]; /* NULL if not overridden */
    hd_vfs_source_t **nrm_slots;         /* lazy allocated [HD_MAX_TEX_PER_CONT] */
};

static const char *const   *g_exe_paths         = NULL;
static uint32_t             g_linkdata_count    = 0u;
static int                  g_effg1t_entry_id   = -1;
static int                  g_item_bin2_entry_id = -1;
static hd_vfs_container_t **g_by_entry          = NULL;
static hd_vfs_container_t  *g_by_hash[HD_MAX_HASH_CONTS];
static uint32_t             g_by_hash_cnt    = 0u;

/* Virtual entry_id aliases for ported Special maps (entry_id >= g_linkdata_count).
 * Clones ONLY [0..max_tex_idx] diffuse + companion normal slots from an existing
 * stock container so custom water-map slots (e.g. stage27.g1t[12..15]) stay untouched. */
typedef struct hd_virt_alias_s {
    int                 virt_entry_id;
    const char         *src_official_path; /* Dynamically resolved across language EXEs */
    int                 src_entry_id;
    uint32_t            max_tex_idx;       /* inclusive; slots > max_tex_idx stay NULL */
    hd_vfs_container_t *cont;
} hd_virt_alias_t;

static hd_virt_alias_t g_virt_aliases[] = {
    { 2867, "stage/stage15.g1t", -1, 11u, NULL }, /* S27 Jieting stage27.g1t[0..11] -> S15 stage15.g1t[0..11] (TW 586 / EN 587) */
    { 2947, "stage/far15.g1t",   -1, 15u, NULL }, /* S27 Jieting far27.g1t[0..2]    -> S15 far15.g1t[0..2]   (TW 632 / EN 633) */
};
#define HD_VIRT_ALIAS_CNT ((uint32_t)SM5_ARRAY_LEN(g_virt_aliases))

typedef struct hd_block_map_s {
    uintptr_t p_block;
    int       entry_id;
} hd_block_map_t;

static hd_block_map_t   g_block_ring[HD_BLOCK_RING_SIZE];
static uint32_t         g_block_ring_pos = 0u;
static CRITICAL_SECTION g_vfs_cs;
static volatile LONG    g_vfs_cs_ready       = 0;
static volatile LONG    g_vfs_stat_paks      = 0;
static volatile LONG    g_vfs_stat_slots     = 0;
static volatile LONG    g_vfs_stat_nrm_slots = 0;

static void update_vfs_status_locked(uint32_t *out_conts, uint32_t *out_slots, uint32_t *out_nrm)
{
    uint32_t total_conts = 0u, total_slots = 0u, total_nrm_slots = 0u;
    if (g_by_entry) {
        for (uint32_t i = 0u; i < g_linkdata_count; i++) {
            if (g_by_entry[i] && (g_by_entry[i]->override_count > 0u || g_by_entry[i]->nrm_count > 0u)) {
                total_conts++;
                total_slots     += g_by_entry[i]->override_count;
                total_nrm_slots += g_by_entry[i]->nrm_count;
            }
        }
    }
    for (uint32_t i = 0u; i < g_by_hash_cnt; i++) {
        if (g_by_hash[i] && (g_by_hash[i]->override_count > 0u || g_by_hash[i]->nrm_count > 0u)) {
            total_conts++;
            total_slots     += g_by_hash[i]->override_count;
            total_nrm_slots += g_by_hash[i]->nrm_count;
        }
    }
    InterlockedExchange(&g_vfs_stat_paks,      (LONG)hd_sm5pak_get_count());
    InterlockedExchange(&g_vfs_stat_slots,     (LONG)total_slots);
    InterlockedExchange(&g_vfs_stat_nrm_slots, (LONG)total_nrm_slots);
    if (out_conts) *out_conts = total_conts;
    if (out_slots) *out_slots = total_slots;
    if (out_nrm)   *out_nrm   = total_nrm_slots;
}

void hd_vfs_get_status(hd_vfs_status_t *out)
{
    if (!out)
        return;
    out->initialized         = (InterlockedCompareExchange(&g_vfs_cs_ready, 0, 0) != 0);
    out->pak_count           = (uint32_t)InterlockedCompareExchange(&g_vfs_stat_paks, 0, 0);
    out->active_slots        = (uint32_t)InterlockedCompareExchange(&g_vfs_stat_slots, 0, 0);
    out->companion_nrm_slots = (uint32_t)InterlockedCompareExchange(&g_vfs_stat_nrm_slots, 0, 0);
}

static inline uint32_t rd32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int dir_exists(const char *path)
{
    if (!path || !path[0])
        return 0;
    DWORD attr = GetFileAttributesA(path);
    return (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) ? 1 : 0;
}

void hd_config_init_defaults(void)
{
    if (g_hd_cfg_initialized)
        return;
    memset(&g_hd_cfg, 0, sizeof(g_hd_cfg));
    g_hd_cfg.enable                = 1;
    g_hd_cfg.vram_budget_mb        = 0;
    g_hd_cfg.hd_mip_skip           = 0;
    g_hd_cfg.fix_3d_aniso          = 1;
    g_hd_cfg.bypass_mip_skip       = 1;
    g_hd_cfg.hd_lod_bias           = 0.0f;
    g_hd_cfg.unit_lod_bias         = -1.0f;
    g_hd_cfg.stage_obj_lod_bias    = -0.25f;
    g_hd_cfg.staging_cache_mb      = 24;
    g_hd_cfg.enable_loose          = 1;
    g_hd_cfg.enable_packs          = 1;
    g_hd_cfg.io_threads            = 0;
    g_hd_cfg.prefetch_budget_mb    = 64;
    g_hd_cfg.progressive_streaming = 0;
    g_hd_cfg.stream_tail_max_dim   = 512;
    g_hd_cfg.stream_budget_mb      = 16;
    g_hd_cfg.stream_budget_us      = 1500;
    g_hd_cfg.hot_reload            = 1;
    g_hd_cfg.instant_toggle        = 1;
    g_hd_cfg.enable_model_override = 0;
    g_hd_cfg.enable_companion_maps = 1;
    g_hd_cfg.companion_mip_skip    = 0;
    g_hd_cfg.hotkey_reload         = (3u << 16) | (uint32_t)VK_F5; /* Ctrl+Alt+F5 */
    g_hd_cfg.hotkey_toggle         = (3u << 16) | (uint32_t)VK_F6; /* Ctrl+Alt+F6 */
    g_hd_cfg_initialized           = 1;
}

/* Zero-copy asset directory resolution:
 *   1. <mod_dir>\<sub>
 *   2. <game_dir>\_hdmod\<sub>
 *   3. <parent(mod_dir)>\_hdmod\<sub>  (enables cross-directory EN/JP/SC launches to share TW _hdmod packs) */
static void resolve_one_asset_dir(char *dst, size_t cap, const char *sub)
{
    if (dst[0])
        return;

    char cand[MAX_PATH];
    if (g_sm5_mod_dir[0]) {
        _snprintf(cand, sizeof(cand), "%s\\%s", g_sm5_mod_dir, sub);
        cand[sizeof(cand) - 1] = '\0';
        if (dir_exists(cand)) {
            lstrcpynA(dst, cand, (int)cap);
            return;
        }
    }
    if (g_sm5_game_dir[0]) {
        _snprintf(cand, sizeof(cand), "%s\\_hdmod\\%s", g_sm5_game_dir, sub);
        cand[sizeof(cand) - 1] = '\0';
        if (dir_exists(cand)) {
            lstrcpynA(dst, cand, (int)cap);
            return;
        }
    }
    if (g_sm5_mod_dir[0]) {
        char parent[MAX_PATH];
        lstrcpynA(parent, g_sm5_mod_dir, (int)sizeof(parent));
        size_t plen = strlen(parent);
        while (plen > 0u && (parent[plen - 1u] == '\\' || parent[plen - 1u] == '/'))
            parent[--plen] = '\0';
        char *sep = strrchr(parent, '\\');
        char *sep2 = strrchr(parent, '/');
        if (sep2 && (!sep || sep2 > sep))
            sep = sep2;
        if (sep && sep > parent) {
            *sep = '\0';
            int n = _snprintf(cand, sizeof(cand), "%s\\_hdmod\\%s", parent, sub);
            if (n > 0 && (size_t)n < sizeof(cand) && dir_exists(cand)) {
                lstrcpynA(dst, cand, (int)cap);
                return;
            }
        }
    }
    if (g_sm5_mod_dir[0]) {
        _snprintf(dst, cap, "%s\\%s", g_sm5_mod_dir, sub);
        dst[cap - 1] = '\0';
    }
}

void hd_resolve_asset_dirs(void)
{
    hd_config_init_defaults();
    resolve_one_asset_dir(g_hd_cfg.packs_dir, sizeof(g_hd_cfg.packs_dir), "packs");
    resolve_one_asset_dir(g_hd_cfg.overrides_dir, sizeof(g_hd_cfg.overrides_dir), "overrides");
}

static const char *get_exe_path_safe(uint32_t entry_id)
{
    if (!g_exe_paths || entry_id >= g_linkdata_count)
        return NULL;
    const char *p = g_exe_paths[entry_id];
    if (!sm5_is_valid_ptr(p))
        return NULL;
    return p;
}

static void load_exe_linkdata_paths(void)
{
    g_exe_paths          = NULL;
    g_linkdata_count     = 0u;
    g_effg1t_entry_id    = -1;
    g_item_bin2_entry_id = -1;

    const sm5_exe_info_t *exe = sm5_exe_get_info();
    uint32_t cnt = (exe && exe->profile) ? exe->profile->linkdata_entry_count : 0u;
    uintptr_t tbl_va = g_va.vfs.dat_linkdata_paths;

    if (cnt == 0u || cnt > HD_MAX_LINKDATA_ENTRIES || !sm5_is_user_ptr(tbl_va)) {
        SM5_LOGW("hd_vfs", "LINKDATA path table unavailable (va=0x%08X count=%u); by_hash only",
                 (unsigned)tbl_va, cnt);
        return;
    }
    if (!sm5_is_readable((const void *)tbl_va, (size_t)cnt * sizeof(const char *))) {
        SM5_LOGW("hd_vfs", "LINKDATA path table at 0x%08X (%u entries) is not readable",
                 (unsigned)tbl_va, cnt);
        return;
    }

    g_exe_paths      = (const char *const *)tbl_va;
    g_linkdata_count = cnt;

    /* Resolve special non-.g1t/.lzp texture containers & virtual alias sources dynamically
     * across language EXEs (TW: item.bin2=18, effg1t=22, stage15=586, far15=632;
     * EN: item.bin2=19, effg1t=23, stage15=587, far15=633). */
    for (uint32_t a = 0u; a < HD_VIRT_ALIAS_CNT; a++)
        g_virt_aliases[a].src_entry_id = -1;

    for (uint32_t i = 0u; i < cnt; i++) {
        const char *p = g_exe_paths[i];
        if (!sm5_is_user_ptr((uintptr_t)p))
            continue;
        if (g_effg1t_entry_id < 0 && _stricmp(p, "effect/effg1t.bin") == 0)
            g_effg1t_entry_id = (int)i;
        else if (g_item_bin2_entry_id < 0 && _stricmp(p, "action/item/item.bin2") == 0)
            g_item_bin2_entry_id = (int)i;
        for (uint32_t a = 0u; a < HD_VIRT_ALIAS_CNT; a++) {
            if (g_virt_aliases[a].src_entry_id < 0 &&
                g_virt_aliases[a].src_official_path &&
                _stricmp(p, g_virt_aliases[a].src_official_path) == 0) {
                g_virt_aliases[a].src_entry_id = (int)i;
            }
        }
    }
}

uint64_t hd_vfs_sample_gt1g_hash(const uint8_t *buf, size_t sz)
{
    if (!buf || sz < 20u || memcmp(buf, "GT1G", 4) != 0)
        return 0u;
    uint32_t ver      = rd32_le(buf + 4);
    uint32_t total_sz = rd32_le(buf + 8);
    uint32_t hdr_sz   = rd32_le(buf + 12);
    uint32_t count    = rd32_le(buf + 16);
    uint32_t fixed    = (ver == 0x30303530u) ? 28u : 20u;
    if (hdr_sz < fixed || hdr_sz > sz)
        return 0u;
    uint32_t unk18 = (ver == 0x30303530u) ? rd32_le(buf + 24) : 0u;
    size_t tbl_off = hdr_sz;
    if (count > (sz - tbl_off) / 4u)
        return 0u;
    size_t tbl_end = tbl_off + (size_t)count * 4u;

    size_t eff_sz = sz;
    if (total_sz >= tbl_end && (size_t)total_sz <= sz)
        eff_sz = (size_t)total_sz;

    uint64_t h = sm5_xxh64(buf, tbl_end, 0x534D354844563201ULL);
    for (uint32_t i = 0u; i < count && i < HD_MAX_TEX_PER_CONT; i++) {
        uint32_t rel    = rd32_le(buf + tbl_off + (size_t)i * 4u);
        uint64_t toff64 = (uint64_t)tbl_off + (uint64_t)unk18 + (uint64_t)rel;
        if (toff64 > (uint64_t)eff_sz)
            continue;
        size_t toff = (size_t)toff64;
        size_t tend = eff_sz;
        if (i + 1u < count) {
            uint32_t nrel    = rd32_le(buf + tbl_off + (size_t)(i + 1u) * 4u);
            uint64_t ntoff64 = (uint64_t)tbl_off + (uint64_t)unk18 + (uint64_t)nrel;
            if (ntoff64 > toff64 && ntoff64 <= (uint64_t)eff_sz)
                tend = (size_t)ntoff64;
        }
        if (tend - toff >= 8u) {
            size_t tlen = tend - toff;
            uint64_t tseed = h ^ ((uint64_t)i * 0x9E3779B97F4A7C15ULL);
            if (tlen <= 256u) {
                h = sm5_xxh64(buf + toff, tlen, tseed);
            } else {
                size_t p1 = tlen / 3u;
                size_t p2 = (tlen * 2u) / 3u;
                size_t p3 = tlen - 64u;
                h = sm5_xxh64(buf + toff,      72u, tseed);
                h = sm5_xxh64(buf + toff + p1, 64u, h ^ 0x517CC1B727220A95ULL);
                h = sm5_xxh64(buf + toff + p2, 64u, h ^ 0x94D049BB133111EBULL);
                h = sm5_xxh64(buf + toff + p3, 64u, h ^ 0xBF58476D1CE4E5B9ULL);
            }
        }
    }
    return h;
}

static void make_container_subdir(const char *official_path, char *out, size_t cap)
{
    size_t len = strlen(official_path);
    const char *dot = strrchr(official_path, '.');
    if (dot && dot > official_path)
        len = (size_t)(dot - official_path);
    if (len >= cap)
        len = cap - 1u;
    for (size_t i = 0u; i < len; i++)
        out[i] = (official_path[i] == '/') ? '\\' : official_path[i];
    out[len] = '\0';
}

/* Strip known regional language suffix (_euk/_eus/_uk/_us/_e/_j/_c/_k/_t) from a container subdir
 * so any regional EXE can fall back to shared _t or suffix-less override folders.
 * Returns 1 if a suffix was stripped into `stem_out`; sets *out_was_tw = 1 if it was "_t". */
static int strip_regional_suffix(const char *sub, char *stem_out, size_t cap, int *out_was_tw)
{
    static const char *const k_suffixes[] = {
        "_euk", "_eus", "_uk", "_us", "_e", "_j", "_c", "_k", "_t"
    };
    if (out_was_tw)
        *out_was_tw = 0;
    size_t len = strlen(sub);
    for (size_t i = 0u; i < SM5_ARRAY_LEN(k_suffixes); i++) {
        size_t slen = strlen(k_suffixes[i]);
        if (len > slen && _stricmp(sub + len - slen, k_suffixes[i]) == 0) {
            size_t stem_len = len - slen;
            if (stem_len >= cap)
                stem_len = cap - 1u;
            memcpy(stem_out, sub, stem_len);
            stem_out[stem_len] = '\0';
            if (out_was_tw && _stricmp(k_suffixes[i], "_t") == 0)
                *out_was_tw = 1;
            return 1;
        }
    }
    return 0;
}

/* Returns 1 if `official_path` on a non-TW EXE is a localized text/font UI container
 * under ui/ (e.g. ui/title_e.lzp, ui/staff_eUK.lzp, ui/ascii.lzp) that must NOT be
 * overwritten by Traditional Chinese UI textures from shared TW-baseline .sm5pak archives.
 * Strictly scoped to `ui/` so 3D model color variants like `action/unit/model/G41_Monarch_C.g1t`
 * or `*_E.g1t` are never misclassified as regional suffixes.
 * Language-neutral UI (ui/displaybg.lzp, ui/narration/chara*.lzp) and suffix-less
 * portraits (ui/chara/chara*.lzp on EN) return 0 so shared HD textures apply cleanly. */
static int is_localized_non_tw_path(const char *official_path)
{
    if (!official_path || _strnicmp(official_path, "ui/", 3u) != 0)
        return 0;
    if (_stricmp(official_path, "ui/ascii.lzp") == 0)
        return 1;
    char sub[160], stem[160];
    make_container_subdir(official_path, sub, sizeof(sub));
    int was_tw = 0;
    if (strip_regional_suffix(sub, stem, sizeof(stem), &was_tw) && !was_tw)
        return 1;
    return 0;
}

/* Remap a TW-baseline .sm5pak entry_id (0..1570) to the active EXE's LINKDATA index
 * using profile->pak_id_shifts (identity on TW). */
static int32_t remap_shared_pak_entry_id(const sm5_exe_profile_t *prof, int32_t tw_id)
{
    if (!prof || !prof->pak_id_shifts || prof->pak_id_shift_count == 0u || tw_id < 0)
        return tw_id;
    for (uint32_t i = 0u; i < prof->pak_id_shift_count; i++) {
        const sm5_pak_id_shift_t *r = &prof->pak_id_shifts[i];
        if (tw_id >= r->tw_min && tw_id <= r->tw_max)
            return tw_id + r->delta;
    }
    return tw_id;
}

static hd_vfs_container_t *get_or_create_container_locked(int entry_id, uint64_t sample_hash)
{
    if (entry_id >= 0 && (uint32_t)entry_id < g_linkdata_count && g_by_entry) {
        if (!g_by_entry[entry_id]) {
            hd_vfs_container_t *c = (hd_vfs_container_t *)calloc(1, sizeof(hd_vfs_container_t));
            if (!c)
                return NULL;
            c->entry_id = entry_id;
            g_by_entry[entry_id] = c;
        }
        return g_by_entry[entry_id];
    }
    if (sample_hash != 0u) {
        for (uint32_t i = 0u; i < g_by_hash_cnt; i++) {
            if (g_by_hash[i] && g_by_hash[i]->sample_hash == sample_hash)
                return g_by_hash[i];
        }
        if (g_by_hash_cnt < HD_MAX_HASH_CONTS) {
            hd_vfs_container_t *c = (hd_vfs_container_t *)calloc(1, sizeof(hd_vfs_container_t));
            if (!c)
                return NULL;
            c->entry_id    = -1;
            c->sample_hash = sample_hash;
            g_by_hash[g_by_hash_cnt++] = c;
            return c;
        }
    }
    return NULL;
}

static void set_slot_source_locked(hd_vfs_container_t *c, uint32_t tex_idx, const hd_vfs_source_t *src)
{
    if (!c || tex_idx >= HD_MAX_TEX_PER_CONT)
        return;
    if (!c->slots[tex_idx]) {
        c->slots[tex_idx] = (hd_vfs_source_t *)malloc(sizeof(hd_vfs_source_t));
        if (!c->slots[tex_idx])
            return;
        c->override_count++;
    }
    *c->slots[tex_idx] = *src;
}

static void set_nrm_source_locked(hd_vfs_container_t *c, uint32_t tex_idx, const hd_vfs_source_t *src)
{
    if (!c || tex_idx >= HD_MAX_TEX_PER_CONT)
        return;
    if (!c->nrm_slots) {
        c->nrm_slots = (hd_vfs_source_t **)calloc(HD_MAX_TEX_PER_CONT, sizeof(hd_vfs_source_t *));
        if (!c->nrm_slots)
            return;
    }
    if (!c->nrm_slots[tex_idx]) {
        c->nrm_slots[tex_idx] = (hd_vfs_source_t *)malloc(sizeof(hd_vfs_source_t));
        if (!c->nrm_slots[tex_idx])
            return;
        c->nrm_count++;
    }
    *c->nrm_slots[tex_idx] = *src;
}

static uint32_t mount_all_packs_locked(int fill_empty_only, uint32_t *out_nrm_slots,
                                       uint32_t *out_remapped, uint32_t *out_skipped_loc,
                                       uint32_t *out_skipped_oob)
{
    uint32_t total = 0u, nrm_total = 0u, remapped = 0u, skipped_loc = 0u, skipped_oob = 0u;
    const sm5_exe_info_t *exe = sm5_exe_get_info();
    const sm5_exe_profile_t *prof = exe ? exe->profile : NULL;
    int is_non_tw = (prof && prof->id != SM5_EXE_TW_PC) ? 1 : 0;

    uint32_t pcnt = hd_sm5pak_get_count();
    for (uint32_t p = 0u; p < pcnt; p++) {
        uint32_t ecnt = 0u;
        const hd_pak_entry_t *ents = hd_sm5pak_get_entries(p, &ecnt);
        if (!ents)
            continue;
        int is_lang_pak = hd_sm5pak_is_lang_specific(p);
        for (uint32_t i = 0u; i < ecnt; i++) {
            const hd_pak_entry_t *e = &ents[i];
            if (e->tex_idx >= HD_MAX_TEX_PER_CONT)
                continue;
            int is_nrm = (e->flags & HD_PAK_ENT_FLAG_COMPANION_NRM) ? 1 : 0;
            if (is_nrm && !g_hd_cfg.enable_companion_maps)
                continue;

            int32_t target_id = e->entry_id;
            if (!is_lang_pak && is_non_tw && target_id >= 0) {
                int32_t mapped = remap_shared_pak_entry_id(prof, target_id);
                if (mapped < 0 || (uint32_t)mapped >= g_linkdata_count) {
                    skipped_oob++;
                    continue;
                }
                const char *op = get_exe_path_safe((uint32_t)mapped);
                if (op && is_localized_non_tw_path(op)) {
                    skipped_loc++;
                    continue;
                }
                if (mapped != target_id)
                    remapped++;
                target_id = mapped;
            }

            hd_vfs_container_t *c = get_or_create_container_locked(target_id, e->sample_hash);
            if (!c)
                continue;
            if (is_nrm) {
                if (fill_empty_only && c->nrm_slots && c->nrm_slots[e->tex_idx] &&
                    c->nrm_slots[e->tex_idx]->kind == HD_SRC_DDS_FILE) {
                    continue;
                }
            } else {
                if (fill_empty_only && c->slots[e->tex_idx] &&
                    c->slots[e->tex_idx]->kind == HD_SRC_DDS_FILE) {
                    continue;
                }
            }

            hd_vfs_source_t src;
            memset(&src, 0, sizeof(src));
            src.kind           = HD_SRC_PAK_ENTRY;
            src.pak_idx        = (uint8_t)p;
            src.pak_ent_idx    = i;
            src.mtime          = e->source_mtime;
            src.tail_start_mip = e->tail_start_mip;
            hd_sm5pak_entry_to_dds_info(e, &src.info);
            src.info_valid     = 1;

            if (is_nrm) {
                set_nrm_source_locked(c, e->tex_idx, &src);
                nrm_total++;
            } else {
                set_slot_source_locked(c, e->tex_idx, &src);
                total++;
            }
        }
    }
    if (out_nrm_slots)
        *out_nrm_slots = nrm_total;
    if (out_remapped)
        *out_remapped = remapped;
    if (out_skipped_loc)
        *out_skipped_loc = skipped_loc;
    if (out_skipped_oob)
        *out_skipped_oob = skipped_oob;
    return total;
}

static uint32_t scan_dds_dir_locked(const char *dir_path, int entry_id,
                                    uint64_t sample_hash, int log_mount)
{
    char pattern[MAX_PATH];
    WIN32_FIND_DATAA fd;
    _snprintf(pattern, sizeof(pattern), "%s\\*.dds", dir_path);
    pattern[sizeof(pattern) - 1] = '\0';

    HANDLE hf = FindFirstFileA(pattern, &fd);
    if (hf == INVALID_HANDLE_VALUE)
        return 0u;

    uint32_t found = 0u;
    hd_vfs_container_t *c = NULL;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        const char *fn = fd.cFileName;
        if (!isdigit((unsigned char)fn[0]))
            continue;
        char *endp = NULL;
        unsigned long idx = strtoul(fn, &endp, 10);
        if (!endp || idx >= HD_MAX_TEX_PER_CONT)
            continue;

        int is_nrm = 0;
        if (_stricmp(endp, ".dds") == 0) {
            is_nrm = 0;
        } else if (g_hd_cfg.enable_companion_maps && _stricmp(endp, "_nrm.dds") == 0) {
            is_nrm = 1;
        } else {
            continue;
        }

        if (!c) {
            c = get_or_create_container_locked(entry_id, sample_hash);
            if (!c)
                break;
        }

        char full[MAX_PATH];
        _snprintf(full, sizeof(full), "%s\\%s", dir_path, fn);
        full[sizeof(full) - 1] = '\0';
        uint64_t mt = ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) |
                      (uint64_t)fd.ftLastWriteTime.dwLowDateTime;

        /* Skip re-probing if unchanged loose DDS is already cached. */
        hd_vfs_source_t *existing = is_nrm
                                  ? (c->nrm_slots ? c->nrm_slots[idx] : NULL)
                                  : c->slots[idx];
        if (existing && existing->kind == HD_SRC_DDS_FILE &&
            existing->mtime == mt && existing->info_valid &&
            _stricmp(existing->dds_path, full) == 0) {
            found++;
            continue;
        }

        hd_vfs_source_t src;
        memset(&src, 0, sizeof(src));
        src.kind  = HD_SRC_DDS_FILE;
        src.mtime = mt;
        lstrcpynA(src.dds_path, full, MAX_PATH);
        if (!hd_dds_probe_file(full, &src.info, &src.mtime)) {
            SM5_LOGW("hd_vfs", "skipping invalid/unreadable loose DDS: %s", full);
            continue;
        }
        src.info_valid     = 1;
        src.tail_start_mip = hd_dds_calc_tail_start(&src.info, (uint32_t)g_hd_cfg.stream_tail_max_dim);
        if (is_nrm)
            set_nrm_source_locked(c, (uint32_t)idx, &src);
        else
            set_slot_source_locked(c, (uint32_t)idx, &src);
        found++;
    } while (FindNextFileA(hf, &fd));

    FindClose(hf);
    if (found > 0u && log_mount) {
        if (entry_id >= 0) {
            SM5_LOGD("hd_vfs", "mounted loose entry[%d] (%s) -> %u DDS overrides",
                     entry_id, hd_vfs_entry_path(entry_id), found);
        } else {
            SM5_LOGD("hd_vfs", "mounted loose hash[%016llX] -> %u DDS overrides",
                     (unsigned long long)sample_hash, found);
        }
    }
    return found;
}

static uint32_t scan_loose_root_locked(const char *root_dir, int is_lang_specific, int log_mount)
{
    if (!root_dir || !root_dir[0] || !dir_exists(root_dir))
        return 0u;

    uint32_t total_dds = 0u;
    const sm5_exe_info_t *exe = sm5_exe_get_info();
    int is_non_tw = (exe && exe->profile && exe->profile->id != SM5_EXE_TW_PC) ? 1 : 0;

    for (uint32_t i = 0u; i < g_linkdata_count; i++) {
        const char *op = get_exe_path_safe(i);
        if (!op)
            continue;
        const char *dot = strrchr(op, '.');
        if (!dot)
            continue;
        if (_stricmp(dot, ".g1t") != 0 && _stricmp(dot, ".lzp") != 0 &&
            (int)i != g_item_bin2_entry_id && (int)i != g_effg1t_entry_id) {
            continue;
        }

        char sub[160], full_dir[MAX_PATH];
        make_container_subdir(op, sub, sizeof(sub));
        int n = _snprintf(full_dir, sizeof(full_dir), "%s\\%s", root_dir, sub);
        if (n < 0 || (size_t)n >= sizeof(full_dir))
            continue;

        if (dir_exists(full_dir)) {
            total_dds += scan_dds_dir_locked(full_dir, (int)i, 0u, log_mount);
        } else if (!is_lang_specific && _strnicmp(op, "ui/", 3u) == 0) {
            /* Bidirectional suffix fallback on shared overrides\ (strictly scoped to ui/):
             *   - TW _t path -> bare stem fallback
             *   - Non-TW suffix-less path (e.g. EN ui/chara/chara00) -> _t fallback
             *   - Non-TW localized path (_e/_euk/_j/_c/_k or ui/ascii.lzp) -> NEVER fall back to _t */
            char stem[160];
            int was_tw = 0;
            if (strip_regional_suffix(sub, stem, sizeof(stem), &was_tw)) {
                if (was_tw) {
                    n = _snprintf(full_dir, sizeof(full_dir), "%s\\%s", root_dir, stem);
                    if (n > 0 && (size_t)n < sizeof(full_dir) && dir_exists(full_dir))
                        total_dds += scan_dds_dir_locked(full_dir, (int)i, 0u, log_mount);
                }
            } else if (is_non_tw && !is_localized_non_tw_path(op)) {
                n = _snprintf(full_dir, sizeof(full_dir), "%s\\%s_t", root_dir, sub);
                if (n > 0 && (size_t)n < sizeof(full_dir) && dir_exists(full_dir))
                    total_dds += scan_dds_dir_locked(full_dir, (int)i, 0u, log_mount);
            }
        }
    }

    char hash_root[MAX_PATH], hash_pat[MAX_PATH];
    _snprintf(hash_root, sizeof(hash_root), "%s\\by_hash", root_dir);
    hash_root[sizeof(hash_root) - 1] = '\0';
    _snprintf(hash_pat, sizeof(hash_pat), "%s\\*", hash_root);
    hash_pat[sizeof(hash_pat) - 1] = '\0';

    WIN32_FIND_DATAA fd;
    HANDLE hf = FindFirstFileA(hash_pat, &fd);
    if (hf != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                continue;
            if (fd.cFileName[0] == '.' || strlen(fd.cFileName) != 16u)
                continue;
            char *ep = NULL;
            uint64_t h = _strtoui64(fd.cFileName, &ep, 16);
            if (ep && *ep == '\0' && h != 0u) {
                char hdir[MAX_PATH];
                _snprintf(hdir, sizeof(hdir), "%s\\%s", hash_root, fd.cFileName);
                hdir[sizeof(hdir) - 1] = '\0';
                total_dds += scan_dds_dir_locked(hdir, -1, h, log_mount);
            }
        } while (FindNextFileA(hf, &fd));
        FindClose(hf);
    }

    return total_dds;
}

static uint32_t scan_all_loose_overrides_locked(int log_mount)
{
    if (!g_hd_cfg.overrides_dir[0])
        return 0u;

    uint32_t total_dds = scan_loose_root_locked(g_hd_cfg.overrides_dir, 0, log_mount);

    /* Optional language-specific loose overrides (overrides_<lang>\, highest priority) */
    const sm5_exe_info_t *exe = sm5_exe_get_info();
    const char *lang = (exe && exe->profile && exe->profile->lang_tag && exe->profile->lang_tag[0])
                     ? exe->profile->lang_tag : NULL;
    if (lang) {
        char base_dir[MAX_PATH];
        lstrcpynA(base_dir, g_hd_cfg.overrides_dir, (int)sizeof(base_dir));
        size_t blen = strlen(base_dir);
        while (blen > 0u && (base_dir[blen - 1u] == '\\' || base_dir[blen - 1u] == '/'))
            base_dir[--blen] = '\0';

        char lang_dir1[MAX_PATH] = { 0 };
        int n1 = _snprintf(lang_dir1, sizeof(lang_dir1), "%s_%s", base_dir, lang);
        if (n1 > 0 && (size_t)n1 < sizeof(lang_dir1) && dir_exists(lang_dir1))
            total_dds += scan_loose_root_locked(lang_dir1, 1, log_mount);

        if (g_sm5_mod_dir[0]) {
            char lang_dir2[MAX_PATH] = { 0 };
            int n2 = _snprintf(lang_dir2, sizeof(lang_dir2), "%s\\overrides_%s", g_sm5_mod_dir, lang);
            if (n2 > 0 && (size_t)n2 < sizeof(lang_dir2) &&
                (!lang_dir1[0] || _stricmp(lang_dir1, lang_dir2) != 0) &&
                dir_exists(lang_dir2)) {
                total_dds += scan_loose_root_locked(lang_dir2, 1, log_mount);
            }
        }
    }

    return total_dds;
}

static void free_container_locked(hd_vfs_container_t *c)
{
    if (!c)
        return;
    for (uint32_t t = 0u; t < HD_MAX_TEX_PER_CONT; t++)
        free(c->slots[t]);
    if (c->nrm_slots) {
        for (uint32_t t = 0u; t < HD_MAX_TEX_PER_CONT; t++)
            free(c->nrm_slots[t]);
        free(c->nrm_slots);
    }
    free(c);
}

static void free_virt_aliases_locked(void)
{
    for (uint32_t i = 0u; i < HD_VIRT_ALIAS_CNT; i++) {
        free_container_locked(g_virt_aliases[i].cont);
        g_virt_aliases[i].cont = NULL;
    }
}

static void clear_container_slots_locked(hd_vfs_container_t *c)
{
    if (!c)
        return;
    for (uint32_t t = 0u; t < HD_MAX_TEX_PER_CONT; t++) {
        free(c->slots[t]);
        c->slots[t] = NULL;
    }
    c->override_count = 0u;
    if (c->nrm_slots) {
        for (uint32_t t = 0u; t < HD_MAX_TEX_PER_CONT; t++) {
            free(c->nrm_slots[t]);
            c->nrm_slots[t] = NULL;
        }
    }
    c->nrm_count = 0u;
}

/* Update virtual alias containers IN PLACE so callers holding a container pointer across
 * concurrent hd_vfs_rescan_overrides() never observe a freed container (zero UAF). */
static void rebuild_virt_aliases_locked(int log_mount)
{
    if (!sm5_exe_has_cap(SM5_CAP_CONTENT_PORT))
        return;
    for (uint32_t i = 0u; i < HD_VIRT_ALIAS_CNT; i++) {
        if (g_virt_aliases[i].cont)
            clear_container_slots_locked(g_virt_aliases[i].cont);

        int sid = g_virt_aliases[i].src_entry_id;
        if (!g_by_entry || sid < 0 || (uint32_t)sid >= g_linkdata_count || !g_by_entry[sid])
            continue;

        const hd_vfs_container_t *src = g_by_entry[sid];
        uint32_t limit = g_virt_aliases[i].max_tex_idx;
        if (limit >= HD_MAX_TEX_PER_CONT)
            limit = HD_MAX_TEX_PER_CONT - 1u;

        int any = 0;
        for (uint32_t t = 0u; t <= limit; t++) {
            if ((src->slots[t] && src->slots[t]->kind != HD_SRC_NONE) ||
                (src->nrm_slots && src->nrm_slots[t] && src->nrm_slots[t]->kind != HD_SRC_NONE)) {
                any = 1;
                break;
            }
        }
        if (!any)
            continue;

        hd_vfs_container_t *dst = g_virt_aliases[i].cont;
        if (!dst) {
            dst = (hd_vfs_container_t *)calloc(1, sizeof(hd_vfs_container_t));
            if (!dst)
                continue;
            dst->entry_id = g_virt_aliases[i].virt_entry_id;
            g_virt_aliases[i].cont = dst;
        }

        for (uint32_t t = 0u; t <= limit; t++) {
            if (src->slots[t] && src->slots[t]->kind != HD_SRC_NONE)
                set_slot_source_locked(dst, t, src->slots[t]);
            if (src->nrm_slots && src->nrm_slots[t] && src->nrm_slots[t]->kind != HD_SRC_NONE)
                set_nrm_source_locked(dst, t, src->nrm_slots[t]);
        }
        if (log_mount && (dst->override_count > 0u || dst->nrm_count > 0u)) {
            SM5_LOGI("hd_vfs", "virtual alias entry=%d -> stock entry=%d (%s) slots[0..%u]: diff=%u nrm=%u",
                     dst->entry_id, sid, hd_vfs_entry_path(sid), limit,
                     dst->override_count, dst->nrm_count);
        }
    }
}

void hd_vfs_init(void)
{
    if (InterlockedCompareExchange(&g_vfs_cs_ready, 0, 0))
        return;

    hd_resolve_asset_dirs();
    load_exe_linkdata_paths();

    InitializeCriticalSection(&g_vfs_cs);

    if (g_linkdata_count > 0u)
        g_by_entry = (hd_vfs_container_t **)calloc(g_linkdata_count, sizeof(hd_vfs_container_t *));
    else
        g_by_entry = NULL;

    memset(g_by_hash, 0, sizeof(g_by_hash));
    memset(g_block_ring, 0, sizeof(g_block_ring));
    g_by_hash_cnt    = 0u;
    g_block_ring_pos = 0u;

    EnterCriticalSection(&g_vfs_cs);
    uint32_t pak_nrm_slots = 0u, pak_remapped = 0u, pak_skipped_loc = 0u, pak_skipped_oob = 0u;
    uint32_t pak_slots = mount_all_packs_locked(0, &pak_nrm_slots, &pak_remapped,
                                                &pak_skipped_loc, &pak_skipped_oob);
    uint32_t dds_slots = g_hd_cfg.enable_loose ? scan_all_loose_overrides_locked(1) : 0u;
    rebuild_virt_aliases_locked(1);

    uint32_t total_conts = 0u, total_slots = 0u, total_nrm_slots = 0u;
    update_vfs_status_locked(&total_conts, &total_slots, &total_nrm_slots);
    LeaveCriticalSection(&g_vfs_cs);

    InterlockedExchange(&g_vfs_cs_ready, 1);

    if (pak_remapped > 0u || pak_skipped_loc > 0u || pak_skipped_oob > 0u) {
        SM5_LOGI("hd_vfs", "mount complete | exe_paths=%u | containers=%u | active_slots=%u "
                           "(pak_entries=%u, loose_dds=%u) | companion_nrm=%u (pak_nrm=%u) | "
                           "cross_lang(remapped=%u, skipped_loc_ui=%u, skipped_oob=%u)",
                 g_linkdata_count, total_conts, total_slots, pak_slots, dds_slots,
                 total_nrm_slots, pak_nrm_slots, pak_remapped, pak_skipped_loc, pak_skipped_oob);
    } else {
        SM5_LOGI("hd_vfs", "mount complete | exe_paths=%u | containers=%u | active_slots=%u "
                           "(pak_entries=%u, loose_dds=%u) | companion_nrm=%u (pak_nrm=%u)",
                 g_linkdata_count, total_conts, total_slots, pak_slots, dds_slots,
                 total_nrm_slots, pak_nrm_slots);
    }
}

static void prune_deleted_loose_in_container_locked(hd_vfs_container_t *c)
{
    if (!c)
        return;
    for (uint32_t t = 0u; t < HD_MAX_TEX_PER_CONT; t++) {
        hd_vfs_source_t *s = c->slots[t];
        if (s && s->kind == HD_SRC_DDS_FILE) {
            DWORD attr = GetFileAttributesA(s->dds_path);
            if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
                free(s);
                c->slots[t] = NULL;
                if (c->override_count > 0u)
                    c->override_count--;
            }
        }
        if (c->nrm_slots) {
            hd_vfs_source_t *ns = c->nrm_slots[t];
            if (ns && ns->kind == HD_SRC_DDS_FILE) {
                DWORD attr = GetFileAttributesA(ns->dds_path);
                if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
                    free(ns);
                    c->nrm_slots[t] = NULL;
                    if (c->nrm_count > 0u)
                        c->nrm_count--;
                }
            }
        }
    }
}

uint32_t hd_vfs_rescan_overrides(void)
{
    if (!g_vfs_cs_ready)
        return 0u;

    EnterCriticalSection(&g_vfs_cs);
    if (g_by_entry) {
        for (uint32_t i = 0u; i < g_linkdata_count; i++)
            prune_deleted_loose_in_container_locked(g_by_entry[i]);
    }
    for (uint32_t i = 0u; i < g_by_hash_cnt; i++)
        prune_deleted_loose_in_container_locked(g_by_hash[i]);

    /* Re-apply packs ONLY for slots not covered by loose DDS, then overlay loose overrides. */
    mount_all_packs_locked(1, NULL, NULL, NULL, NULL);
    uint32_t loose = g_hd_cfg.enable_loose ? scan_all_loose_overrides_locked(0) : 0u;
    rebuild_virt_aliases_locked(0);
    update_vfs_status_locked(NULL, NULL, NULL);
    LeaveCriticalSection(&g_vfs_cs);

    InterlockedIncrement(&g_hd_stats.hot_reload_scans);
    return loose;
}

void hd_vfs_shutdown(int proc_term)
{
    if (!InterlockedCompareExchange(&g_vfs_cs_ready, 0, 1))
        return;
    InterlockedExchange(&g_vfs_stat_paks, 0);
    InterlockedExchange(&g_vfs_stat_slots, 0);
    InterlockedExchange(&g_vfs_stat_nrm_slots, 0);
    if (proc_term)
        return;

    EnterCriticalSection(&g_vfs_cs);
    free_virt_aliases_locked();
    if (g_by_entry) {
        for (uint32_t i = 0u; i < g_linkdata_count; i++) {
            free_container_locked(g_by_entry[i]);
            g_by_entry[i] = NULL;
        }
        free(g_by_entry);
        g_by_entry = NULL;
    }
    for (uint32_t i = 0u; i < g_by_hash_cnt; i++) {
        free_container_locked(g_by_hash[i]);
        g_by_hash[i] = NULL;
    }
    g_by_hash_cnt    = 0u;
    g_linkdata_count = 0u;
    g_exe_paths      = NULL;
    LeaveCriticalSection(&g_vfs_cs);
    DeleteCriticalSection(&g_vfs_cs);
}

void hd_vfs_record_block(void *p_block, int entry_id)
{
    if (!p_block || !g_vfs_cs_ready)
        return;
    EnterCriticalSection(&g_vfs_cs);
    uint32_t idx = g_block_ring_pos++ & (HD_BLOCK_RING_SIZE - 1u);
    g_block_ring[idx].p_block  = (uintptr_t)p_block;
    g_block_ring[idx].entry_id = entry_id;
    LeaveCriticalSection(&g_vfs_cs);
}

int hd_vfs_lookup_block(const void *p_block)
{
    if (!p_block || !g_vfs_cs_ready)
        return -1;
    uintptr_t target = (uintptr_t)p_block;
    int found = -1;
    EnterCriticalSection(&g_vfs_cs);
    uint32_t head = g_block_ring_pos;
    for (uint32_t k = 0u; k < HD_BLOCK_RING_SIZE; k++) {
        uint32_t idx = (head - 1u - k) & (HD_BLOCK_RING_SIZE - 1u);
        if (g_block_ring[idx].p_block == target) {
            found = g_block_ring[idx].entry_id;
            break;
        }
    }
    LeaveCriticalSection(&g_vfs_cs);
    return found;
}

const char *hd_vfs_entry_path(int entry_id)
{
    if (entry_id < 0)
        return "<unknown>";
    if ((uint32_t)entry_id >= g_linkdata_count)
        return "<virtual>";
    const char *p = get_exe_path_safe((uint32_t)entry_id);
    return p ? p : "<invalid>";
}

uint32_t hd_vfs_entry_count(void)
{
    return g_linkdata_count;
}

static const hd_vfs_container_t *find_container_locked(int entry_id, uint64_t sample_hash)
{
    if (sample_hash != 0u && g_by_hash_cnt > 0u) {
        for (uint32_t i = 0u; i < g_by_hash_cnt; i++) {
            if (g_by_hash[i] && g_by_hash[i]->sample_hash == sample_hash)
                return g_by_hash[i];
        }
    }
    if (entry_id >= 0 && (uint32_t)entry_id < g_linkdata_count && g_by_entry)
        return g_by_entry[entry_id];
    if (entry_id >= 0 && (uint32_t)entry_id >= g_linkdata_count &&
        sm5_exe_has_cap(SM5_CAP_CONTENT_PORT)) {
        for (uint32_t i = 0u; i < HD_VIRT_ALIAS_CNT; i++) {
            if (g_virt_aliases[i].virt_entry_id == entry_id && g_virt_aliases[i].cont)
                return g_virt_aliases[i].cont;
        }
    }
    return NULL;
}

const hd_vfs_container_t *hd_vfs_find_container(int entry_id, uint64_t sample_hash)
{
    if (!g_vfs_cs_ready)
        return NULL;
    EnterCriticalSection(&g_vfs_cs);
    const hd_vfs_container_t *res = find_container_locked(entry_id, sample_hash);
    LeaveCriticalSection(&g_vfs_cs);
    return res;
}

const hd_vfs_container_t *hd_vfs_find_container_ex(int entry_id, const uint8_t *gt1g_buf,
                                                   size_t gt1g_sz, uint64_t *io_sample_hash)
{
    uint64_t h = io_sample_hash ? *io_sample_hash : 0ULL;
    const hd_vfs_container_t *res = hd_vfs_find_container(entry_id, h);
    if (!res && g_effg1t_entry_id >= 0 && entry_id == g_effg1t_entry_id &&
        gt1g_buf && gt1g_sz >= 20u &&
        memcmp(gt1g_buf, "GT1G", 4) == 0) {
        uint32_t cnt = rd32_le(gt1g_buf + 16);
        if (cnt >= HD_EFFG1T_SUB0_STOCK_CNT) {
            res = hd_vfs_find_container(-1, HD_EFFG1T_SUB0_STOCK_HASH);
            if (res) {
                if (io_sample_hash)
                    *io_sample_hash = HD_EFFG1T_SUB0_STOCK_HASH;
                SM5_LOGI("hd_vfs", "#%d effg1t sub[0] extended (count=%u >= %u, raw_hash=%016llX) "
                                   "-> compat-bound %016llX (0..%u HD, %u+ passthrough)",
                         g_effg1t_entry_id, cnt, HD_EFFG1T_SUB0_STOCK_CNT,
                         (unsigned long long)h,
                         (unsigned long long)HD_EFFG1T_SUB0_STOCK_HASH,
                         HD_EFFG1T_SUB0_STOCK_CNT - 1u, HD_EFFG1T_SUB0_STOCK_CNT);
            }
        }
    }
    return res;
}

int hd_vfs_get_source(const hd_vfs_container_t *c, uint32_t tex_idx, hd_vfs_source_t *out_src)
{
    if (!c || tex_idx >= HD_MAX_TEX_PER_CONT || !out_src || !g_vfs_cs_ready)
        return 0;
    int ok = 0;
    EnterCriticalSection(&g_vfs_cs);
    if (c->slots[tex_idx] && c->slots[tex_idx]->kind != HD_SRC_NONE) {
        *out_src = *c->slots[tex_idx];
        ok = 1;
    }
    LeaveCriticalSection(&g_vfs_cs);
    return ok;
}

uint32_t hd_vfs_enum_container_indices(const hd_vfs_container_t *c, uint16_t *out_indices, uint32_t max_cnt)
{
    if (!c || !out_indices || max_cnt == 0u || !g_vfs_cs_ready)
        return 0u;
    uint32_t n = 0u;
    EnterCriticalSection(&g_vfs_cs);
    for (uint32_t i = 0u; i < HD_MAX_TEX_PER_CONT && n < max_cnt; i++) {
        if (c->slots[i] && c->slots[i]->kind != HD_SRC_NONE)
            out_indices[n++] = (uint16_t)i;
    }
    LeaveCriticalSection(&g_vfs_cs);
    return n;
}

int hd_vfs_resolve_latest(int entry_id, uint64_t sample_hash, uint32_t tex_idx, hd_vfs_source_t *out_src)
{
    if (tex_idx >= HD_MAX_TEX_PER_CONT || !out_src || !g_vfs_cs_ready)
        return 0;
    int ok = 0;
    EnterCriticalSection(&g_vfs_cs);
    const hd_vfs_container_t *c = find_container_locked(entry_id, sample_hash);
    if (c && c->slots[tex_idx] && c->slots[tex_idx]->kind != HD_SRC_NONE) {
        *out_src = *c->slots[tex_idx];
        ok = 1;
    }
    LeaveCriticalSection(&g_vfs_cs);
    return ok;
}

int hd_vfs_get_companion_source(const hd_vfs_container_t *c, uint32_t tex_idx, hd_vfs_source_t *out_src)
{
    if (!g_hd_cfg.enable_companion_maps || !c || tex_idx >= HD_MAX_TEX_PER_CONT ||
        !out_src || !g_vfs_cs_ready)
        return 0;
    int ok = 0;
    EnterCriticalSection(&g_vfs_cs);
    if (c->nrm_slots && c->nrm_slots[tex_idx] && c->nrm_slots[tex_idx]->kind != HD_SRC_NONE) {
        *out_src = *c->nrm_slots[tex_idx];
        ok = 1;
    }
    LeaveCriticalSection(&g_vfs_cs);
    return ok;
}

uint32_t hd_vfs_enum_companion_indices(const hd_vfs_container_t *c, uint16_t *out_indices, uint32_t max_cnt)
{
    if (!g_hd_cfg.enable_companion_maps || !c || !out_indices || max_cnt == 0u || !g_vfs_cs_ready)
        return 0u;
    uint32_t n = 0u;
    EnterCriticalSection(&g_vfs_cs);
    if (c->nrm_slots && c->nrm_count > 0u) {
        for (uint32_t i = 0u; i < HD_MAX_TEX_PER_CONT && n < max_cnt; i++) {
            if (c->nrm_slots[i] && c->nrm_slots[i]->kind != HD_SRC_NONE)
                out_indices[n++] = (uint16_t)i;
        }
    }
    LeaveCriticalSection(&g_vfs_cs);
    return n;
}

int hd_vfs_resolve_latest_companion(int entry_id, uint64_t sample_hash,
                                    uint32_t tex_idx, hd_vfs_source_t *out_src)
{
    if (!g_hd_cfg.enable_companion_maps || tex_idx >= HD_MAX_TEX_PER_CONT ||
        !out_src || !g_vfs_cs_ready)
        return 0;
    int ok = 0;
    EnterCriticalSection(&g_vfs_cs);
    const hd_vfs_container_t *c = find_container_locked(entry_id, sample_hash);
    if (c && c->nrm_slots && c->nrm_slots[tex_idx] && c->nrm_slots[tex_idx]->kind != HD_SRC_NONE) {
        *out_src = *c->nrm_slots[tex_idx];
        ok = 1;
    }
    LeaveCriticalSection(&g_vfs_cs);
    return ok;
}

int hd_vfs_has_model_override(int entry_id, char *out_path, size_t cap)
{
    if (!g_hd_cfg.enable_model_override || !out_path || cap == 0u ||
        entry_id < 0 || (uint32_t)entry_id >= g_linkdata_count)
        return 0;
    const char *op = get_exe_path_safe((uint32_t)entry_id);
    if (!op)
        return 0;
    char rel[160];
    size_t len = strlen(op);
    if (len >= sizeof(rel))
        return 0;
    for (size_t i = 0u; i <= len; i++)
        rel[i] = (op[i] == '/') ? '\\' : op[i];
    int n = _snprintf(out_path, cap, "%s\\%s", g_hd_cfg.overrides_dir, rel);
    if (n < 0 || (size_t)n >= cap)
        return 0;
    DWORD attr = GetFileAttributesA(out_path);
    return (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) ? 1 : 0;
}

int hd_vfs_find_companion_map(const char *albedo_dds_path, const char *suffix,
                              char *out_path, size_t cap)
{
    if (!g_hd_cfg.enable_companion_maps || !albedo_dds_path || !suffix || !out_path || cap == 0u)
        return 0;
    const char *dot = strrchr(albedo_dds_path, '.');
    if (!dot)
        return 0;
    size_t base_len = (size_t)(dot - albedo_dds_path);
    if (base_len + strlen(suffix) + 5u >= cap)
        return 0;
    memcpy(out_path, albedo_dds_path, base_len);
    _snprintf(out_path + base_len, cap - base_len, "%s.dds", suffix);
    out_path[cap - 1] = '\0';
    DWORD attr = GetFileAttributesA(out_path);
    return (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) ? 1 : 0;
}
