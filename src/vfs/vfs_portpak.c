/* ============================================================================
 * vfs_portpak.c - .portpak v1 Archive Mounting, 4096-Slot Shadow LINKDATA
 *                 Archive & Zero-Conflict VFS Layer
 *
 * Mount priority (highest wins, symmetric across all languages):
 *   1. Layer 4: overrides_<lang>/<id>[._*].* (or custom OverridesDir)
 *   2. Layer 2: <PacksDir>_<lang>/<sorted>.portpak (exact target EXE IDs)
 *   3. Layer 1: <PacksDir>/<4 neutral whitelist>.portpak (auto-remapped + purity guard)
 *   4. Layer 3: packs_<lang>/voice_ext.bin (voice entry offset >= stock_voice_size)
 *   5. Stock LINKDATA_*.BIN (zero-overhead passthrough)
 *   (Legacy TW fallback: when packs_tw/ is absent, mounts single-directory TW packs/)
 *
 * Reuses core/sm5_lz4 (LZ4 raw block decompression) and core/sm5_io
 * (lockless OVERLAPPED pread).
 * ============================================================================ */
#include "vfs_portpak.h"
#include "vfs_dispatch.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"
#include "sm5_lz4.h"
#include "sm5_io.h"
#include "sm5_va.h"
#include "sm5_offsets.h"
#include "sm5_exe_detect.h"
#include "audio/audio_voice.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define VFS_MAX_PAKS                    32u
#define VFS_MAX_TRANSFORMS              8u
#define VFS_LINKDATA_RESERVED_HI        1999u
#define VFS_ARCHIVE_ENTRY_BASE_DWORD    (SM5_OFF_ARCH_ENTRIES / 4u) /* 144 */
#define VFS_ARCHIVE_ENTRY_STRIDE_DWORD  (SM5_ARCH_ENTRY_STRIDE / 4u) /* 5 */
#define VFS_SHADOW_ARCHIVE_DWORDS       (VFS_ARCHIVE_ENTRY_BASE_DWORD + VFS_LINKDATA_MAX_SLOTS * VFS_ARCHIVE_ENTRY_STRIDE_DWORD)
#define VFS_SHADOW_ARCHIVE_BYTES        (VFS_SHADOW_ARCHIVE_DWORDS * 4u) /* 82,496 B */
#define VFS_ARCHIVE_TAIL_BYTES          0x110u /* trailing fields after lzp2_tbl pointer */

#pragma pack(push, 1)
typedef struct vfs_pak_header_s {
    char     magic[8];
    uint32_t version;
    uint32_t flags;
    uint32_t entry_count;
    uint32_t index_offset;
    uint64_t total_uncomp;
} vfs_pak_header_t;

typedef struct vfs_pak_entry_s {
    uint32_t virtual_id;
    uint32_t flags;
    uint32_t uncomp_size;
    uint32_t comp_size;
    uint64_t data_offset;
    uint32_t crc32;
    uint32_t reserved;
} vfs_pak_entry_t;
#pragma pack(pop)

_Static_assert(sizeof(vfs_pak_header_t) == 32, "vfs_pak_header_t must be 32 bytes");
_Static_assert(sizeof(vfs_pak_entry_t)  == 32, "vfs_pak_entry_t must be 32 bytes");

typedef struct vfs_pak_file_s {
    HANDLE           h_file;
    uint64_t         file_size;
    uint32_t         entry_count;
    vfs_pak_entry_t *entries;
    int              is_lang_pak; /* 0 = Layer 1 shared neutral/TW base, 1 = Layer 2 packs_<lang> */
    char             name[MAX_PATH];
} vfs_pak_file_t;

typedef enum {
    VFS_SRC_NONE  = 0,
    VFS_SRC_PAK   = 1,
    VFS_SRC_LOOSE = 2
} vfs_src_kind_t;

typedef struct vfs_slot_s {
    uint8_t  kind;
    uint8_t  pad0;
    uint16_t pak_idx;
    uint32_t pak_ent_idx;
    uint32_t uncomp_size;
    char    *loose_path;
} vfs_slot_t;

/* ---- Runtime parameters ---- */
static int  g_cfg_enable       = 1;
static int  g_cfg_enable_packs = 1;
static int  g_cfg_enable_loose = 1;
static int  g_cfg_enable_vext  = 1;
static char g_cfg_packs_dir[MAX_PATH]     = "packs";
static char g_cfg_overrides_dir[MAX_PATH] = "overrides";
static char g_cfg_voice_ext[MAX_PATH]     = "packs\\voice_ext.bin";

static const sm5_param_t k_vfs_portpak_params[] = {
    { "VFS", "EnablePortVfs",       "SM5PORT_VFS",       "Enable Shadow VFS (.portpak)",
      "4096-slot shadow LINKDATA archive for content packs and loose overrides",
      SM5_PARAM_BOOL,   SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_enable,       0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "VFS", "EnablePacks",         "SM5PORT_PACKS",     "Mount .portpak Archives",
      "Mount all *.portpak files alphabetically from PacksDir",
      SM5_PARAM_BOOL,   SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_enable_packs, 0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "VFS", "EnableLooseOverrides","SM5PORT_LOOSE",     "Mount Loose Overrides",
      "Mount loose <id>.* files from OverridesDir (highest priority)",
      SM5_PARAM_BOOL,   SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_enable_loose, 0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "VFS", "EnableVoiceExt",      "SM5PORT_VOICE_EXT", "Mount Extended Voice Container",
      "Mount voice_ext.bin for extended Special/Meng Huo voice lines",
      SM5_PARAM_BOOL,   SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_enable_vext,  0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "VFS", "PacksDir",            "SM5PORT_PACKS_DIR", "PortPak Directory",
      "Relative or absolute directory containing *.portpak archives",
      SM5_PARAM_STRING, SM5_APPLY_RESTART, SM5_PF_ADVANCED | SM5_PF_NO_BULK_RESET, g_cfg_packs_dir, sizeof(g_cfg_packs_dir), 0, 0, 0, 0, "packs", NULL, 0, NULL, NULL, NULL },
    { "VFS", "OverridesDir",        "SM5PORT_OV_DIR",    "Loose Overrides Directory",
      "Relative or absolute directory containing loose <id>.* overrides",
      SM5_PARAM_STRING, SM5_APPLY_RESTART, SM5_PF_ADVANCED | SM5_PF_NO_BULK_RESET, g_cfg_overrides_dir, sizeof(g_cfg_overrides_dir), 0, 0, 0, 0, "overrides", NULL, 0, NULL, NULL, NULL },
    { "VFS", "VoiceExtFile",        "SM5PORT_VEXT_FILE", "Extended Voice Container Path",
      "Relative or absolute path to voice_ext.bin",
      SM5_PARAM_STRING, SM5_APPLY_RESTART, SM5_PF_ADVANCED | SM5_PF_NO_BULK_RESET, g_cfg_voice_ext, sizeof(g_cfg_voice_ext), 0, 0, 0, 0, "packs\\voice_ext.bin", NULL, 0, NULL, NULL, NULL },
};

/* ---- State ---- */
static vfs_pak_file_t   g_paks[VFS_MAX_PAKS];
static uint32_t         g_pak_count        = 0;
static HANDLE           g_voice_ext_handle = INVALID_HANDLE_VALUE;
static uint32_t         g_voice_ext_size   = 0;

typedef struct vfs_transform_entry_s {
    uint32_t                 entry_id;
    vfs_portpak_transform_fn fn;
} vfs_transform_entry_t;

static vfs_slot_t       g_slots[VFS_LINKDATA_MAX_SLOTS];
static uint32_t        *g_shadow_archive   = NULL;
static void            *g_orig_archive     = NULL;
static vfs_transform_entry_t g_transforms[VFS_MAX_TRANSFORMS];
static uint32_t         g_transform_count  = 0u;
static uint32_t         g_stock_count      = 1571u;
static uint32_t         g_voice_entry_id   = 1570u;
static uint32_t         g_lzp2_tbl_dword   = 7999u;
static uint32_t         g_stock_voice_size = 0u;
static CRITICAL_SECTION g_vfs_cs;
static CRITICAL_SECTION g_stock_io_cs;
static volatile LONG    g_vfs_cs_state     = 0; /* 0=uninit, 1=initing, 2=ready */
static int              g_vfs_installed    = 0;
static uint32_t         g_stat_l1_paks     = 0u;
static uint32_t         g_stat_l2_paks     = 0u;
static uint32_t         g_stat_ov_cnt      = 0u;
static uint32_t         g_stat_virt_cnt    = 0u;
static uint32_t         g_stat_loose_cnt   = 0u;

static void ensure_vfs_cs(void)
{
    if (__atomic_load_n(&g_vfs_cs_state, __ATOMIC_ACQUIRE) == 2)
        return;
    if (InterlockedCompareExchange(&g_vfs_cs_state, 1, 0) == 0) {
        InitializeCriticalSection(&g_vfs_cs);
        InitializeCriticalSection(&g_stock_io_cs);
        __atomic_store_n(&g_vfs_cs_state, 2, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g_vfs_cs_state, __ATOMIC_ACQUIRE) != 2)
            Sleep(0);
    }
}

/* Stats */
static volatile LONG g_stat_passthrough  = 0;
static volatile LONG g_stat_override_hit = 0;
static volatile LONG g_stat_virtual_hit  = 0;
static volatile LONG g_stat_voice_hit    = 0;
static volatile LONG g_stat_failed       = 0;

/* Symbols referenced by inline assembly stubs */
uintptr_t g_vfs_pp_orig_load_idx = 0;

extern void vfs_pp_call_load_idx_stub(void);

void vfs_portpak_register_params(void)
{
    sm5_param_register_list(k_vfs_portpak_params, SM5_ARRAY_LEN(k_vfs_portpak_params));
}

int vfs_portpak_is_enabled(void)
{
    return g_cfg_enable != 0;
}

static int path_exists(const char *p, int want_dir)
{
    DWORD attr = GetFileAttributesA(p);
    if (attr == INVALID_FILE_ATTRIBUTES)
        return 0;
    if (want_dir)
        return (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

static int is_abs_path(const char *p)
{
    if (!p || !p[0]) return 0;
    if ((p[0] == '\\' && p[1] == '\\') || (isalpha((unsigned char)p[0]) && p[1] == ':'))
        return 1;
    return 0;
}

static int get_parent_dir(const char *path, char *out_buf, size_t out_cap)
{
    size_t len;
    char *sep, *sep2;
    if (!path || !path[0] || !out_buf || out_cap == 0u)
        return 0;
    lstrcpynA(out_buf, path, (int)out_cap);
    len = strlen(out_buf);
    while (len > 0u && (out_buf[len - 1u] == '\\' || out_buf[len - 1u] == '/'))
        out_buf[--len] = '\0';
    sep  = strrchr(out_buf, '\\');
    sep2 = strrchr(out_buf, '/');
    if (sep2 && (!sep || sep2 > sep))
        sep = sep2;
    if (!sep || sep == out_buf)
        return 0;
    *sep = '\0';
    return 1;
}

int vfs_portpak_resolve_asset_path(const char *rel_or_abs, char *out_buf, size_t out_cap)
{
    char cand[MAX_PATH];
    char parent[MAX_PATH];
    cand[0] = '\0';

    if (!rel_or_abs || !rel_or_abs[0] || !out_buf || out_cap == 0)
        return 0;

    if (is_abs_path(rel_or_abs)) {
        lstrcpynA(out_buf, rel_or_abs, (int)out_cap);
        return (GetFileAttributesA(out_buf) != INVALID_FILE_ATTRIBUTES) ? 1 : 0;
    }

    /* 1) Check under <mod_dir>\<rel> */
    if (g_sm5_mod_dir[0]) {
        _snprintf(cand, sizeof(cand), "%s\\%s", g_sm5_mod_dir, rel_or_abs);
        cand[sizeof(cand) - 1] = '\0';
        if (GetFileAttributesA(cand) != INVALID_FILE_ATTRIBUTES) {
            lstrcpynA(out_buf, cand, (int)out_cap);
            return 1;
        }
    }

    /* 2) Fallback to <game_dir>\_portmod\<rel> (existing packs stay in place) */
    if (g_sm5_game_dir[0]) {
        _snprintf(cand, sizeof(cand), "%s\\_portmod\\%s", g_sm5_game_dir, rel_or_abs);
        cand[sizeof(cand) - 1] = '\0';
        if (GetFileAttributesA(cand) != INVALID_FILE_ATTRIBUTES) {
            lstrcpynA(out_buf, cand, (int)out_cap);
            return 1;
        }
    }

    /* 3) Cross-directory fallback: <parent(mod_dir)>\_portmod\<rel> (zero-copy sharing for EN/JP/SC) */
    if (get_parent_dir(g_sm5_mod_dir, parent, sizeof(parent))) {
        _snprintf(cand, sizeof(cand), "%s\\_portmod\\%s", parent, rel_or_abs);
        cand[sizeof(cand) - 1] = '\0';
        if (GetFileAttributesA(cand) != INVALID_FILE_ATTRIBUTES) {
            lstrcpynA(out_buf, cand, (int)out_cap);
            return 1;
        }
    }

    lstrcpynA(out_buf, cand, (int)out_cap);
    return 0;
}

static void trim_trailing_slashes(const char *src, char *dst, size_t cap)
{
    size_t len;
    if (!dst || cap == 0u) return;
    if (!src || !src[0]) {
        dst[0] = '\0';
        return;
    }
    lstrcpynA(dst, src, (int)cap);
    len = strlen(dst);
    while (len > 1u && (dst[len - 1u] == '\\' || dst[len - 1u] == '/')) {
        if (len == 3u && isalpha((unsigned char)dst[0]) && dst[1] == ':')
            break;
        dst[--len] = '\0';
    }
}

/* Layer 1 shared neutral .portpak whitelist (used for ALL languages in dual-layer mode).
 * NEVER opens TW-localized packs (scenarios_sp, ui_sp, musou_sp, movie_sp). */
static const char *const k_shared_neutral_paks[] = {
    "audio_sfx.portpak",
    "maps_hd.portpak",
    "movesets_hd.portpak",
    "menghuo_hd.portpak",
};

static int dir_exists_pred(const char *dir)
{
    return path_exists(dir, 1);
}

static int dir_has_portpaks(const char *dir)
{
    char pat[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE hf;
    int found = 0;

    if (!path_exists(dir, 1))
        return 0;
    _snprintf(pat, sizeof(pat), "%s\\*.portpak", dir);
    pat[sizeof(pat) - 1] = '\0';
    hf = FindFirstFileA(pat, &fd);
    if (hf == INVALID_HANDLE_VALUE)
        return 0;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
            found = 1;
            break;
        }
    } while (FindNextFileA(hf, &fd));
    FindClose(hf);
    return found;
}

static int dir_has_any_neutral_pak(const char *dir)
{
    size_t i;
    char cand[MAX_PATH];
    if (!path_exists(dir, 1))
        return 0;
    for (i = 0u; i < SM5_ARRAY_LEN(k_shared_neutral_paks); i++) {
        _snprintf(cand, sizeof(cand), "%s\\%s", dir, k_shared_neutral_paks[i]);
        cand[sizeof(cand) - 1] = '\0';
        if (path_exists(cand, 0))
            return 1;
    }
    return 0;
}

static int dir_has_legacy_tw_paks(const char *dir)
{
    char cand[MAX_PATH];
    if (!path_exists(dir, 1))
        return 0;
    _snprintf(cand, sizeof(cand), "%s\\ui_sp.portpak", dir);
    cand[sizeof(cand) - 1] = '\0';
    if (path_exists(cand, 0))
        return 1;
    _snprintf(cand, sizeof(cand), "%s\\scenarios_sp.portpak", dir);
    cand[sizeof(cand) - 1] = '\0';
    return path_exists(cand, 0);
}

typedef int (*vfs_dir_pred_fn)(const char *dir);

static int resolve_dir_matching(const char *cfg_dir, vfs_dir_pred_fn pred,
                                char *out_buf, size_t out_cap,
                                int *out_from_legacy_portmod)
{
    char clean[MAX_PATH];
    char cand[MAX_PATH];
    char parent[MAX_PATH];

    if (out_from_legacy_portmod) *out_from_legacy_portmod = 0;
    if (!cfg_dir || !cfg_dir[0] || !pred || !out_buf || out_cap == 0u)
        return 0;

    trim_trailing_slashes(cfg_dir, clean, sizeof(clean));
    if (!clean[0])
        return 0;

    if (is_abs_path(clean)) {
        if (pred(clean)) {
            lstrcpynA(out_buf, clean, (int)out_cap);
            return 1;
        }
        return 0;
    }

    if (g_sm5_mod_dir[0]) {
        _snprintf(cand, sizeof(cand), "%s\\%s", g_sm5_mod_dir, clean);
        cand[sizeof(cand) - 1] = '\0';
        if (pred(cand)) {
            lstrcpynA(out_buf, cand, (int)out_cap);
            return 1;
        }
    }

    if (g_sm5_game_dir[0]) {
        _snprintf(cand, sizeof(cand), "%s\\_portmod\\%s", g_sm5_game_dir, clean);
        cand[sizeof(cand) - 1] = '\0';
        if (pred(cand)) {
            lstrcpynA(out_buf, cand, (int)out_cap);
            if (out_from_legacy_portmod) *out_from_legacy_portmod = 1;
            return 1;
        }
    }

    if (get_parent_dir(g_sm5_mod_dir, parent, sizeof(parent))) {
        _snprintf(cand, sizeof(cand), "%s\\_portmod\\%s", parent, clean);
        cand[sizeof(cand) - 1] = '\0';
        if (pred(cand)) {
            lstrcpynA(out_buf, cand, (int)out_cap);
            if (out_from_legacy_portmod) *out_from_legacy_portmod = 1;
            return 1;
        }
    }

    return 0;
}

static int resolve_packs_dir_with_paks(const char *cfg_dir, char *out_buf, size_t out_cap)
{
    return resolve_dir_matching(cfg_dir, dir_has_portpaks, out_buf, out_cap, NULL);
}

static int resolve_l1_neutral_packs_dir(const char *cfg_dir, char *out_buf, size_t out_cap,
                                        int *out_from_legacy_portmod)
{
    return resolve_dir_matching(cfg_dir, dir_has_any_neutral_pak, out_buf, out_cap,
                                out_from_legacy_portmod);
}

static int resolve_legacy_tw_packs_dir(const char *cfg_dir, char *out_buf, size_t out_cap)
{
    if (resolve_dir_matching(cfg_dir, dir_has_legacy_tw_paks, out_buf, out_cap, NULL))
        return 1;
    return resolve_packs_dir_with_paks(cfg_dir, out_buf, out_cap);
}

static int resolve_layer2_packs_dir(const char *packs_base, const char *lang,
                                    char *out_buf, size_t out_cap)
{
    char cand_spec[MAX_PATH];
    char fallback_spec[MAX_PATH];

    if (packs_base && packs_base[0]) {
        size_t blen = strlen(packs_base);
        if (!(blen == 3u && isalpha((unsigned char)packs_base[0]) &&
              packs_base[1] == ':' && (packs_base[2] == '\\' || packs_base[2] == '/'))) {
            _snprintf(cand_spec, sizeof(cand_spec), "%s_%s", packs_base, lang);
            cand_spec[sizeof(cand_spec) - 1] = '\0';
            if (resolve_packs_dir_with_paks(cand_spec, out_buf, out_cap))
                return 1;
        }
    }

    if (!packs_base || _stricmp(packs_base, "packs") != 0) {
        _snprintf(fallback_spec, sizeof(fallback_spec), "packs_%s", lang);
        fallback_spec[sizeof(fallback_spec) - 1] = '\0';
        if (resolve_packs_dir_with_paks(fallback_spec, out_buf, out_cap))
            return 1;
    }
    return 0;
}

static int is_default_voice_ext_cfg(const char *p)
{
    if (!p || !p[0]) return 1;
    return (_stricmp(p, "packs\\voice_ext.bin") == 0 ||
            _stricmp(p, "packs/voice_ext.bin") == 0);
}

static int is_default_overrides_dir_cfg(const char *p)
{
    if (!p || !p[0]) return 1;
    return (_stricmp(p, "overrides") == 0 ||
            _stricmp(p, "overrides\\") == 0 ||
            _stricmp(p, "overrides/") == 0);
}

static int cmp_str_ci(const void *a, const void *b)
{
    const char *sa = *(const char * const *)a;
    const char *sb = *(const char * const *)b;
    return _stricmp(sa, sb);
}

static int is_menghuo_enabled_cfg(void)
{
    const sm5_param_t *p = sm5_param_find("Content", "EnableMengHuo");
    if (p && p->value_ptr)
        return (*(const int *)p->value_ptr != 0) ? 1 : 0;
    return 1;
}

static int is_menghuo_pak_name(const char *file_name)
{
    if (!file_name) return 0;
    /* Matches menghuo_hd.portpak, menghuo_tw.portpak, menghuo_en.portpak, menghuo_*.portpak */
    return (_strnicmp(file_name, "menghuo_", 8u) == 0);
}

static int mount_one_pak(const char *full_path, const char *file_name, int is_lang_pak)
{
    HANDLE hf;
    LARGE_INTEGER li_sz;
    uint64_t fsz, idx_bytes;
    vfs_pak_header_t hdr;
    vfs_pak_entry_t *ents = NULL;
    uint32_t i;

    if (is_menghuo_pak_name(file_name) && !is_menghuo_enabled_cfg()) {
        SM5_LOGI("vfs", "skipping %s (Content.EnableMengHuo=0)", file_name);
        return 0;
    }

    if (g_pak_count >= VFS_MAX_PAKS) {
        SM5_LOGW("vfs", "max .portpak limit (%u) reached, skipping %s", VFS_MAX_PAKS, file_name);
        return 0;
    }

    hf = CreateFileA(full_path, GENERIC_READ, FILE_SHARE_READ,
                     NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        SM5_LOGE("vfs", "failed to open pak %s (err=%lu)", full_path, (unsigned long)GetLastError());
        return 0;
    }

    if (!GetFileSizeEx(hf, &li_sz) || li_sz.QuadPart < (LONGLONG)sizeof(vfs_pak_header_t)) {
        CloseHandle(hf);
        return 0;
    }
    fsz = (uint64_t)li_sz.QuadPart;

    if (!sm5_io_pread_exact(hf, 0, &hdr, (uint32_t)sizeof(hdr)) ||
        memcmp(hdr.magic, VFS_PORTPAK_MAGIC_STR, 8) != 0 ||
        hdr.version != VFS_PORTPAK_VERSION ||
        hdr.entry_count > VFS_LINKDATA_MAX_SLOTS) {
        SM5_LOGE("vfs", "invalid pak header in %s", file_name);
        CloseHandle(hf);
        return 0;
    }

    idx_bytes = (uint64_t)hdr.entry_count * sizeof(vfs_pak_entry_t);
    if ((uint64_t)hdr.index_offset + idx_bytes > fsz) {
        CloseHandle(hf);
        return 0;
    }

    if (hdr.entry_count > 0) {
        ents = (vfs_pak_entry_t *)malloc((size_t)idx_bytes);
        if (!ents) {
            CloseHandle(hf);
            return 0;
        }
        if (!sm5_io_pread_exact(hf, hdr.index_offset, ents, (uint32_t)idx_bytes)) {
            free(ents);
            CloseHandle(hf);
            return 0;
        }
        for (i = 0; i < hdr.entry_count; i++) {
            const vfs_pak_entry_t *e = &ents[i];
            if (e->data_offset > fsz || (uint64_t)e->comp_size > fsz - e->data_offset ||
                ((e->flags & VFS_PORTPAK_FLAG_LZ4) == 0u && e->comp_size != e->uncomp_size)) {
                SM5_LOGE("vfs", "pak %s entry[%u] (id=%u) invalid bounds", file_name, i, e->virtual_id);
                free(ents);
                CloseHandle(hf);
                return 0;
            }
        }
    }

    {
        vfs_pak_file_t *pf = &g_paks[g_pak_count++];
        pf->h_file      = hf;
        pf->file_size   = fsz;
        pf->entry_count = hdr.entry_count;
        pf->entries     = ents;
        pf->is_lang_pak = is_lang_pak;
        lstrcpynA(pf->name, file_name, MAX_PATH);
        SM5_LOGI("vfs", "mounted pak[%u] [L%d] %s (entries=%u, %.2f MB)",
                 g_pak_count - 1u, is_lang_pak ? 2 : 1, file_name, hdr.entry_count,
                 (double)fsz / (1024.0 * 1024.0));
    }
    return 1;
}

static int pak_read_slice(uint16_t pak_idx, uint32_t entry_idx,
                          uint32_t offset, uint32_t size, uint8_t *dst)
{
    const vfs_pak_file_t  *pf;
    const vfs_pak_entry_t *e;
    uint8_t *cbuf;
    int ok = 0;

    if (pak_idx >= g_pak_count || !dst) return 0;
    pf = &g_paks[pak_idx];
    if (entry_idx >= pf->entry_count) return 0;
    e = &pf->entries[entry_idx];
    if (offset > e->uncomp_size || size > e->uncomp_size - offset) return 0;
    if (size == 0) return 1;

    if ((e->flags & VFS_PORTPAK_FLAG_LZ4) == 0u)
        return sm5_io_pread_exact(pf->h_file, e->data_offset + (uint64_t)offset, dst, size);

    cbuf = (uint8_t *)malloc(e->comp_size);
    if (!cbuf) return 0;
    if (!sm5_io_pread_exact(pf->h_file, e->data_offset, cbuf, e->comp_size)) {
        free(cbuf);
        return 0;
    }

    if (offset == 0 && size == e->uncomp_size) {
        int dec = sm5_lz4_decompress_safe(cbuf, (int)e->comp_size, dst, (int)e->uncomp_size);
        ok = (dec == (int)e->uncomp_size);
    } else {
        uint8_t *tmp = (uint8_t *)malloc(e->uncomp_size);
        if (tmp) {
            int dec = sm5_lz4_decompress_safe(cbuf, (int)e->comp_size, tmp, (int)e->uncomp_size);
            if (dec == (int)e->uncomp_size) {
                memcpy(dst, tmp + offset, size);
                ok = 1;
            }
            free(tmp);
        }
    }
    free(cbuf);
    return ok;
}

static int is_valid_vfs_id(uint32_t id)
{
    if (id >= VFS_LINKDATA_MAX_SLOTS) return 0;
    if (id >= g_stock_count && id <= VFS_LINKDATA_RESERVED_HI) return 0;
    return 1;
}

static void set_slot_pak(uint32_t id, uint16_t pak_idx, uint32_t ent_idx, uint32_t uncomp_size)
{
    vfs_slot_t *s;
    if (!is_valid_vfs_id(id)) {
        SM5_LOGW("vfs", "ignoring forbidden/OOB virtual_id=%u", id);
        return;
    }
    s = &g_slots[id];
    if (s->loose_path) {
        free(s->loose_path);
        s->loose_path = NULL;
    }
    s->kind        = (uint8_t)VFS_SRC_PAK;
    s->pak_idx     = pak_idx;
    s->pak_ent_idx = ent_idx;
    s->uncomp_size = uncomp_size;
}

static void set_slot_loose(uint32_t id, const char *full_path, uint32_t file_size)
{
    vfs_slot_t *s;
    size_t len;
    char *dup;

    if (!is_valid_vfs_id(id)) return;
    len = strlen(full_path) + 1u;
    dup = (char *)malloc(len);
    if (!dup) return;
    memcpy(dup, full_path, len);

    s = &g_slots[id];
    if (s->loose_path) free(s->loose_path);
    s->kind        = (uint8_t)VFS_SRC_LOOSE;
    s->pak_idx     = 0;
    s->pak_ent_idx = 0;
    s->uncomp_size = file_size;
    s->loose_path  = dup;
}

static uint32_t scan_loose_dir(const char *dir_path)
{
    char pattern[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE hf;
    uint32_t found = 0;

    _snprintf(pattern, sizeof(pattern), "%s\\*", dir_path);
    pattern[sizeof(pattern) - 1] = '\0';

    hf = FindFirstFileA(pattern, &fd);
    if (hf == INVALID_HANDLE_VALUE) return 0;

    do {
        const char *fn = fd.cFileName;
        char *endp = NULL;
        unsigned long id;
        char full[MAX_PATH];

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!isdigit((unsigned char)fn[0])) continue;
        id = strtoul(fn, &endp, 10);
        if (!endp || (*endp != '.' && *endp != '_')) continue;
        if (id >= VFS_LINKDATA_MAX_SLOTS || fd.nFileSizeHigh != 0) continue;

        _snprintf(full, sizeof(full), "%s\\%s", dir_path, fn);
        full[sizeof(full) - 1] = '\0';
        set_slot_loose((uint32_t)id, full, (uint32_t)fd.nFileSizeLow);
        found++;
    } while (FindNextFileA(hf, &fd));

    FindClose(hf);
    return found;
}

static int read_loose_file_slice(const char *path, uint32_t offset, uint32_t size, uint8_t *dst)
{
    HANDLE hf = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    int ok;
    if (hf == INVALID_HANDLE_VALUE) return 0;
    ok = sm5_io_pread_exact(hf, (uint64_t)offset, dst, size);
    CloseHandle(hf);
    return ok;
}

static void sync_shadow_archive_entries_locked(void)
{
    uint32_t id;
    if (!g_shadow_archive) return;
    for (id = 0; id < VFS_LINKDATA_MAX_SLOTS; id++) {
        const vfs_slot_t *s;
        uint32_t *ent;
        if (!is_valid_vfs_id(id)) continue;
        s = &g_slots[id];
        if (s->kind == VFS_SRC_NONE) continue;
        ent = &g_shadow_archive[VFS_ARCHIVE_ENTRY_BASE_DWORD + id * VFS_ARCHIVE_ENTRY_STRIDE_DWORD];
        ent[0] = s->uncomp_size;
        ent[1] = 0;
        ent[2] = 0;
        ent[3] = 0;
        ent[4] = 0;
    }
}

static void activate_shadow_archive(void *orig_archive)
{
    uint32_t lzp2_tbl;
    uint32_t voice_sz;

    if (!orig_archive || !g_va.vfs.dat_linkdata_arch_ptr)
        return;

    ensure_vfs_cs();
    EnterCriticalSection(&g_vfs_cs);
    if (!g_shadow_archive) {
        g_shadow_archive = (uint32_t *)VirtualAlloc(NULL, VFS_SHADOW_ARCHIVE_BYTES,
                                                    MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!g_shadow_archive) {
            LeaveCriticalSection(&g_vfs_cs);
            SM5_LOGE("vfs", "VirtualAlloc shadow archive (%u B) failed", VFS_SHADOW_ARCHIVE_BYTES);
            return;
        }
    }

    if (orig_archive != (void *)g_shadow_archive) {
        uint32_t copy_bytes = g_lzp2_tbl_dword * 4u + 0x110u;
        if (copy_bytes > VFS_SHADOW_ARCHIVE_BYTES) copy_bytes = VFS_SHADOW_ARCHIVE_BYTES;
        g_orig_archive = orig_archive;
        memcpy(g_shadow_archive, orig_archive, copy_bytes);
        /* Prevent Win32 HANDLE aliasing between g_shadow_archive and g_orig_archive
         * (RG_LinkDataArchive_Reset_R166 initializes primary h_file @ +0x10 and
         * secondary h_file @ +0x130 to INVALID_HANDLE_VALUE). */
        g_shadow_archive[4]  = 0xFFFFFFFFu;
        g_shadow_archive[76] = 0xFFFFFFFFu;
    }

    voice_sz = g_shadow_archive[VFS_ARCHIVE_ENTRY_BASE_DWORD + g_voice_entry_id * VFS_ARCHIVE_ENTRY_STRIDE_DWORD];
    if (voice_sz > 0)
        g_stock_voice_size = voice_sz;
    else if (g_voice_ext_handle != INVALID_HANDLE_VALUE)
        SM5_LOGW("vfs", "voice_ext.bin mounted but stock voice entry #%u size is 0 -> extended voice disabled",
                 g_voice_entry_id);

    sync_shadow_archive_entries_locked();

    InterlockedExchange((volatile LONG *)g_va.vfs.dat_linkdata_arch_ptr,
                        (LONG)(uintptr_t)g_shadow_archive);

    lzp2_tbl = g_shadow_archive[g_lzp2_tbl_dword];
    LeaveCriticalSection(&g_vfs_cs);

    SM5_LOGI("vfs", "4096-slot shadow archive ACTIVE @ %p (orig=%p, lzp2=0x%08X, stock_voice=%u B)",
             (void *)g_shadow_archive, orig_archive, lzp2_tbl, g_stock_voice_size);
}

void __cdecl vfs_pp_on_idx_loaded_c(void *p_linkdata_ctx)
{
    activate_shadow_archive(p_linkdata_ctx);
}

static void *vfs_pp_try_load(void *p_archive, int entry_id, void *p_block,
                             uint32_t entry_offset, uint32_t max_bytes,
                             int *out_handled)
{
    const vfs_slot_t *slot;
    uint32_t total_sz, avail, to_read;
    int allocated = 0, rok = 0;
    uint8_t *dst;

    (void)p_archive;
    *out_handled = 0;

    /* 1) Extended voice stream dispatch (voice entry offset >= stock_voice_size) */
    if (entry_id == (int)g_voice_entry_id && g_stock_voice_size > 0u && entry_offset >= g_stock_voice_size) {
        if (g_voice_ext_handle != INVALID_HANDLE_VALUE && g_voice_ext_size > 0) {
            uint32_t ext_off;
            *out_handled = 1;
            if (vfs_dispatch_game_is_exiting()) return NULL;

            ext_off = entry_offset - g_stock_voice_size;
            if (ext_off >= g_voice_ext_size) {
                InterlockedIncrement(&g_stat_failed);
                return NULL;
            }
            avail   = g_voice_ext_size - ext_off;
            to_read = (max_bytes != 0 && max_bytes < avail) ? max_bytes : avail;

            dst = (uint8_t *)p_block;
            if (!dst) {
                dst = (uint8_t *)vfs_dispatch_blockheap_alloc16(to_read);
                if (!dst) {
                    InterlockedIncrement(&g_stat_failed);
                    return NULL;
                }
                allocated = 1;
            }
            if (!sm5_io_pread_exact(g_voice_ext_handle, (uint64_t)ext_off, dst, to_read)) {
                if (allocated) vfs_dispatch_blockheap_free(dst);
                InterlockedIncrement(&g_stat_failed);
                return NULL;
            }
            InterlockedIncrement(&g_stat_voice_hit);
            return dst;
        }
    }

    if (entry_id < 0 || (uint32_t)entry_id >= VFS_LINKDATA_MAX_SLOTS)
        return NULL;

    slot = &g_slots[(uint32_t)entry_id];
    if (slot->kind == VFS_SRC_NONE) {
        if ((uint32_t)entry_id >= g_stock_count) {
            *out_handled = 1;
            SM5_LOGW("vfs", "requested unmounted virtual entry_id=%d", entry_id);
            InterlockedIncrement(&g_stat_failed);
            return NULL;
        }
        InterlockedIncrement(&g_stat_passthrough);
        return NULL;
    }

    /* 2) Intercepted by .portpak / loose override */
    *out_handled = 1;
    if (vfs_dispatch_game_is_exiting()) return NULL;

    total_sz = slot->uncomp_size;
    if (entry_offset >= total_sz) entry_offset = 0;
    avail   = total_sz - entry_offset;
    to_read = (max_bytes != 0 && max_bytes < avail) ? max_bytes : avail;

    dst = (uint8_t *)p_block;
    if (!dst) {
        if (to_read == 0) {
            InterlockedIncrement(&g_stat_failed);
            return NULL;
        }
        dst = (uint8_t *)vfs_dispatch_blockheap_alloc16(to_read);
        if (!dst) {
            SM5_LOGE("vfs", "BlockHeap alloc(%u) failed for entry_id=%d", to_read, entry_id);
            InterlockedIncrement(&g_stat_failed);
            return NULL;
        }
        allocated = 1;
    }

    if (slot->kind == VFS_SRC_LOOSE)
        rok = read_loose_file_slice(slot->loose_path, entry_offset, to_read, dst);
    else if (slot->kind == VFS_SRC_PAK)
        rok = pak_read_slice(slot->pak_idx, slot->pak_ent_idx, entry_offset, to_read, dst);

    if (!rok) {
        if (allocated) vfs_dispatch_blockheap_free(dst);
        SM5_LOGE("vfs", "VFS read failed for entry_id=%d (kind=%u off=%u len=%u)",
                 entry_id, (unsigned)slot->kind, entry_offset, to_read);
        InterlockedIncrement(&g_stat_failed);
        return NULL;
    }

    /* Optional load-time entry transform (full-entry BlockHeap loads from .portpak or loose override) */
    if (allocated && (slot->kind == VFS_SRC_PAK || slot->kind == VFS_SRC_LOOSE) &&
        entry_offset == 0u && max_bytes == 0u &&
        __atomic_load_n(&g_vfs_cs_state, __ATOMIC_ACQUIRE) == 2) {
        vfs_portpak_transform_fn tx_fn = NULL;
        EnterCriticalSection(&g_vfs_cs);
        for (uint32_t ti = 0u; ti < g_transform_count; ti++) {
            if (g_transforms[ti].entry_id == (uint32_t)entry_id) {
                tx_fn = g_transforms[ti].fn;
                break;
            }
        }
        LeaveCriticalSection(&g_vfs_cs);
        if (tx_fn) {
            dst = (uint8_t *)tx_fn((uint32_t)entry_id, dst, total_sz);
            if (!dst) {
                InterlockedIncrement(&g_stat_failed);
                return NULL;
            }
        }
    }

    if ((uint32_t)entry_id < g_stock_count)
        InterlockedIncrement(&g_stat_override_hit);
    else
        InterlockedIncrement(&g_stat_virtual_hit);
    return dst;
}

/* ---- Inline Intel-syntax x86 stub ----
 * IDA CFG + LTCG audit: R_File_InitLinkDataCtx_R282 (@ 0x40214D) holds
 * 0 live XMM registers -> 0 XMM save. */
__asm__(
".text\n"

".globl _vfs_pp_call_load_idx_stub\n"
"_vfs_pp_call_load_idx_stub:\n"
"    mov  eax, dword ptr [esp+4]\n"
"    push eax\n"
"    push eax\n"
"    call dword ptr [_g_vfs_pp_orig_load_idx]\n"
"    pop  ecx\n"
"    test al, al\n"
"    jz   .L_vfs_pp_idx_fail\n"
"    push eax\n"
"    push ecx\n"
"    call _vfs_pp_on_idx_loaded_c\n"
"    add  esp, 4\n"
"    pop  eax\n"
".L_vfs_pp_idx_fail:\n"
"    ret  4\n"
);

/* TW stock slots that carry TW-localized text/UI/voice indices and must NEVER leak
 * from Layer 1 shared neutral packs (checked symmetrically across all languages in
 * dual-layer mode). Note: #17 ui/skill_tree.bin is pure numeric & identical across
 * languages, so it belongs cleanly in Layer 1 menghuo_hd.portpak. */
static int is_filtered_l1_stock_slot_tw(uint32_t tw_id)
{
    switch (tw_id) {
        case  3u: /* sound/voice/voiceidx.bin (language-specific stock voice offset) */
        case  5u: /* ui/station_t.lzp */
        case  6u: /* ui/loading_t.mes */
        case  7u: /* ui/font_t.lzp (EN: ui/ascii.lzp!) */
        case  8u: /* common/unittype.bin */
        case 14u: /* common/message_t.bin */
        case 15u: /* common/super_t.bin */
        case 28u: /* ui/stsel_t.lzp */
        case 29u: /* ui/stsel_t.mes */
        case 30u: /* ui/snsel_t.lzp */
        case 31u: /* ui/snsel_t.mes */
        case 32u: /* ui/charasel_t.lzp */
        case 37u: /* ui/dictionary_t.bin */
        case 38u: /* ui/dictionary_t.lzp */
        case 39u: /* ui/camp_t.lzp */
        case 41u: /* ui/ranking_t.lzp */
        case 44u: /* ui/stend_t.lzp */
        case 46u: /* ui/narration_t.lzp */
        case 47u: /* ui/narration_t.mes */
            return 1;
        default:
            return 0;
    }
}

/* Defense-in-depth check against active EXE's LINKDATA path table to reject any localized ui/ file
 * or ui/ascii.lzp from Layer 1 shared neutral packs in dual-layer mode (all languages). */
static int is_target_localized_ui_path(uint32_t mapped_id)
{
    static const char *const k_loc_suffixes[] = {
        "_euk", "_eus", "_uk", "_us", "_e", "_j", "_c", "_k", "_t"
    };
    const char *const *paths;
    const char *p, *dot;
    size_t stem_len, i;

    if (mapped_id >= g_stock_count || !sm5_is_user_ptr(g_va.vfs.dat_linkdata_paths))
        return 0;
    paths = (const char *const *)g_va.vfs.dat_linkdata_paths;
    p = paths[mapped_id];
    if (!sm5_is_user_ptr((uintptr_t)p))
        return 0;
    if (_strnicmp(p, "ui/", 3u) != 0)
        return 0;
    if (_stricmp(p, "ui/ascii.lzp") == 0)
        return 1;
    dot = strrchr(p, '.');
    stem_len = dot ? (size_t)(dot - p) : strlen(p);
    for (i = 0u; i < SM5_ARRAY_LEN(k_loc_suffixes); i++) {
        size_t slen = strlen(k_loc_suffixes[i]);
        if (stem_len > slen && _strnicmp(p + stem_len - slen, k_loc_suffixes[i], slen) == 0)
            return 1;
    }
    return 0;
}

static void mount_all_paks_in_dir(const char *dir_path, int is_lang_pak)
{
    char pattern[MAX_PATH];
    char *names[VFS_MAX_PAKS];
    uint32_t n_names = 0, i;
    WIN32_FIND_DATAA fd;
    HANDLE hfind;

    _snprintf(pattern, sizeof(pattern), "%s\\*.portpak", dir_path);
    pattern[sizeof(pattern) - 1] = '\0';

    hfind = FindFirstFileA(pattern, &fd);
    if (hfind != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (n_names < VFS_MAX_PAKS) {
                size_t len = strlen(fd.cFileName) + 1u;
                char *dup = (char *)malloc(len);
                if (dup) {
                    memcpy(dup, fd.cFileName, len);
                    names[n_names++] = dup;
                }
            }
        } while (FindNextFileA(hfind, &fd));
        FindClose(hfind);
    }

    if (n_names > 1)
        qsort(names, n_names, sizeof(names[0]), cmp_str_ci);
    for (i = 0; i < n_names; i++) {
        char full[MAX_PATH];
        _snprintf(full, sizeof(full), "%s\\%s", dir_path, names[i]);
        full[sizeof(full) - 1] = '\0';
        mount_one_pak(full, names[i], is_lang_pak);
        free(names[i]);
    }
}

static void mount_paks_and_overrides(void)
{
    const sm5_exe_info_t *ei = sm5_exe_get_info();
    const char *lang = (ei && ei->profile && ei->profile->lang_tag) ? ei->profile->lang_tag : "tw";
    int is_tw = (_stricmp(lang, "tw") == 0);
    char packs_base[MAX_PATH];
    char l1_resolved[MAX_PATH];
    char l2_resolved[MAX_PATH];
    char resolved_dir[MAX_PATH];
    int has_layer2 = 0;
    int use_legacy_tw = 0;
    int l1_from_legacy_portmod = 0;
    uint32_t p, i, loose_cnt = 0, ov_cnt = 0, virt_cnt = 0;
    uint32_t l1_pak_count = 0, l2_pak_count = 0;
    uint32_t l1_remapped = 0, l1_filtered = 0, l2_entries = 0;

    memset(g_paks, 0, sizeof(g_paks));
    g_pak_count        = 0;
    g_voice_ext_handle = INVALID_HANDLE_VALUE;
    g_voice_ext_size   = 0;
    memset(g_slots, 0, sizeof(g_slots));

    l1_resolved[0] = '\0';
    l2_resolved[0] = '\0';
    trim_trailing_slashes(g_cfg_packs_dir, packs_base, sizeof(packs_base));

    /* Probe Layer 2 (<PacksDir>_<lang>) strictly for >=1 .portpak BEFORE checking
     * g_cfg_enable_packs so Layer 3 (voice_ext.bin) and Layer 4 (overrides_<lang>)
     * always select the right language layout even when EnablePacks=0. */
    has_layer2 = resolve_layer2_packs_dir(packs_base, lang, l2_resolved, sizeof(l2_resolved));
    use_legacy_tw = (is_tw && !has_layer2);

    /* Layer 1 & Layer 2: .portpak mounting */
    if (g_cfg_enable_packs) {
        const char *l1_query = packs_base[0] ? packs_base : "packs";
        if (use_legacy_tw) {
            /* Legacy single-directory TW compatibility fallback (when packs_tw/ is absent):
             * requires ui_sp.portpak or scenarios_sp.portpak so an intermediate clean-neutral
             * _sm5mod/packs/ never shadows _portmod/packs/ during migration. */
            if (resolve_legacy_tw_packs_dir(l1_query, l1_resolved, sizeof(l1_resolved))) {
                SM5_LOGI("vfs", "packs_%s not found -> TW legacy single-directory fallback: %s",
                         lang, l1_resolved);
                mount_all_paks_in_dir(l1_resolved, 0);
            }
        } else {
            /* Standard symmetric dual-layer mode (TW / EN / JP / SC / EU):
             * Layer 1 opens ONLY the 4 shared neutral whitelist packs. */
            if (resolve_l1_neutral_packs_dir(l1_query, l1_resolved, sizeof(l1_resolved),
                                             &l1_from_legacy_portmod)) {
                for (i = 0u; i < SM5_ARRAY_LEN(k_shared_neutral_paks); i++) {
                    char full[MAX_PATH];
                    _snprintf(full, sizeof(full), "%s\\%s", l1_resolved, k_shared_neutral_paks[i]);
                    full[sizeof(full) - 1] = '\0';
                    if (path_exists(full, 0))
                        mount_one_pak(full, k_shared_neutral_paks[i], 0);
                }
            }
            /* Layer 2 mounts all *.portpak from <PacksDir>_<lang> (exact target EXE IDs). */
            if (has_layer2) {
                mount_all_paks_in_dir(l2_resolved, 1);
            } else {
                SM5_LOGW("vfs", "Layer 2 language packs (%s_%s) not found or empty -> Layer 1 neutral packs only",
                         l1_query, lang);
            }
        }
    }

    /* Layer 3: Extended voice container (default VoiceExtFile auto-derives <lang>;
     * any explicit non-default relative or absolute user path is respected verbatim). */
    if (g_cfg_enable_vext) {
        char vext_path[MAX_PATH];
        int found_vext = 0;

        if (!use_legacy_tw && is_default_voice_ext_cfg(g_cfg_voice_ext)) {
            if (has_layer2) {
                _snprintf(vext_path, sizeof(vext_path), "%s\\voice_ext.bin", l2_resolved);
                vext_path[sizeof(vext_path) - 1] = '\0';
                found_vext = path_exists(vext_path, 0);
            }
            if (!found_vext) {
                char vext_rel[MAX_PATH];
                _snprintf(vext_rel, sizeof(vext_rel), "packs_%s\\voice_ext.bin", lang);
                vext_rel[sizeof(vext_rel) - 1] = '\0';
                found_vext = vfs_portpak_resolve_asset_path(vext_rel, vext_path, sizeof(vext_path)) &&
                             path_exists(vext_path, 0);
            }
        } else {
            const char *vext_query = (g_cfg_voice_ext[0] != '\0') ? g_cfg_voice_ext : "packs\\voice_ext.bin";
            if (use_legacy_tw && is_default_voice_ext_cfg(g_cfg_voice_ext) && l1_resolved[0]) {
                _snprintf(vext_path, sizeof(vext_path), "%s\\voice_ext.bin", l1_resolved);
                vext_path[sizeof(vext_path) - 1] = '\0';
                found_vext = path_exists(vext_path, 0);
            }
            if (!found_vext) {
                found_vext = vfs_portpak_resolve_asset_path(vext_query, vext_path, sizeof(vext_path)) &&
                             path_exists(vext_path, 0);
            }
        }

        if (found_vext) {
            HANDLE hv = CreateFileA(vext_path, GENERIC_READ, FILE_SHARE_READ,
                                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            if (hv != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER vsz;
                if (GetFileSizeEx(hv, &vsz) && vsz.QuadPart > 0 && vsz.QuadPart <= 0x7FFFFFFFLL) {
                    g_voice_ext_handle = hv;
                    g_voice_ext_size   = (uint32_t)vsz.QuadPart;
                    SM5_LOGI("vfs", "mounted voice_ext.bin (%.2f MB) <- %s",
                             (double)g_voice_ext_size / (1024.0 * 1024.0), vext_path);
                    aud_voice_set_ext_archive(vext_path);
                } else {
                    CloseHandle(hv);
                }
            }
        }
    }

    /* Commit pak entries in strict Layer 1 -> Layer 2 order */
    for (p = 0; p < g_pak_count; p++) {
        int is_l2 = g_paks[p].is_lang_pak;
        if (is_l2) l2_pak_count++;
        else       l1_pak_count++;

        for (i = 0; i < g_paks[p].entry_count; i++) {
            const vfs_pak_entry_t *e = &g_paks[p].entries[i];
            uint32_t target_id = e->virtual_id;

            if (!use_legacy_tw && !is_l2) {
                /* Symmetric Layer 1 defensive purity guard (active for ALL languages incl. TW).
                 * Clean neutral packs in _sm5mod/packs/ always yield l1_filtered == 0. */
                if (target_id < 1571u) {
                    if (is_filtered_l1_stock_slot_tw(target_id)) {
                        l1_filtered++;
                        continue;
                    }
                    target_id = sm5_exe_remap_tw_entry_id(target_id);
                    if (is_target_localized_ui_path(target_id)) {
                        l1_filtered++;
                        continue;
                    }
                    if (target_id != e->virtual_id)
                        l1_remapped++;
                } else if ((target_id >= 2100u && target_id <= 2105u) ||
                           target_id == 2121u || target_id == 2122u ||
                           target_id == 2125u) {
                    /* Filter language/layout-specific Layer 1 virtual slots:
                     *   - VID 2100..2105: 6 SP charaXX_*.lzp (localized killed banner + card order)
                     *   - VID 2121..2122: localized Meng Huo shout SE Bank 67
                     *   - VID 2125:       Meng Huo chara41_*.lzp (localized killed banner + card order)
                     * Supplied cleanly by Layer 2 packs_<lang>/{ui,menghuo}_<lang>.portpak. */
                    l1_filtered++;
                    continue;
                }
            } else if (is_l2) {
                l2_entries++;
            }

            set_slot_pak(target_id, (uint16_t)p, i, e->uncomp_size);
        }
    }

    if (!use_legacy_tw && l1_filtered > 0u && !l1_from_legacy_portmod) {
        SM5_LOGW("vfs", "Layer 1 purity guard filtered %u localized entries from %s "
                        "(expected 0 for clean neutral packs)",
                 l1_filtered, l1_resolved[0] ? l1_resolved : "<unknown>");
    }

    /* Layer 4: Loose debug overrides (default OverridesDir auto-derives overrides_<lang>;
     * any explicit non-default relative or absolute user path is respected verbatim). */
    if (g_cfg_enable_loose) {
        char ov_rel[MAX_PATH];
        const char *ov_query;
        if (!use_legacy_tw && is_default_overrides_dir_cfg(g_cfg_overrides_dir)) {
            _snprintf(ov_rel, sizeof(ov_rel), "overrides_%s", lang);
            ov_rel[sizeof(ov_rel) - 1] = '\0';
            ov_query = ov_rel;
        } else {
            ov_query = g_cfg_overrides_dir[0] ? g_cfg_overrides_dir : "overrides";
        }
        if (resolve_dir_matching(ov_query, dir_exists_pred, resolved_dir, sizeof(resolved_dir), NULL)) {
            char by_id_dir[MAX_PATH];
            loose_cnt += scan_loose_dir(resolved_dir);
            _snprintf(by_id_dir, sizeof(by_id_dir), "%s\\by_id", resolved_dir);
            by_id_dir[sizeof(by_id_dir) - 1] = '\0';
            if (path_exists(by_id_dir, 1))
                loose_cnt += scan_loose_dir(by_id_dir);
        }
    }

    for (i = 0; i < VFS_LINKDATA_MAX_SLOTS; i++) {
        if (g_slots[i].kind != VFS_SRC_NONE) {
            if (i < g_stock_count) ov_cnt++;
            else virt_cnt++;
        }
    }
    g_stat_l1_paks   = l1_pak_count;
    g_stat_l2_paks   = l2_pak_count;
    g_stat_ov_cnt    = ov_cnt;
    g_stat_virt_cnt  = virt_cnt;
    g_stat_loose_cnt = loose_cnt;
    if (!use_legacy_tw) {
        SM5_LOGI("vfs", "portpak mount complete [%s]: paks=%u (L1=%u L2=%u) overrides=%u virtual=%u loose=%u "
                        "(l1_remapped=%u l1_filtered=%u l2_entries=%u)",
                 lang, g_pak_count, l1_pak_count, l2_pak_count, ov_cnt, virt_cnt, loose_cnt,
                 l1_remapped, l1_filtered, l2_entries);
    } else {
        SM5_LOGI("vfs", "portpak mount complete [%s/legacy]: paks=%u overrides=%u virtual=%u loose=%u",
                 lang, g_pak_count, ov_cnt, virt_cnt, loose_cnt);
    }
}

int vfs_portpak_install(void)
{
    const sm5_exe_info_t *ei;
    int ok = 1;

    if (!g_cfg_enable) {
        SM5_LOGI("vfs", "PortVfs disabled via config -> 0 hooks");
        return 1;
    }

    if (!sm5_exe_has_cap(SM5_CAP_CONTENT_PORT)) {
        SM5_LOGI("vfs", "PortVfs skipped (SM5_CAP_CONTENT_PORT not set on active EXE profile)");
        return 1;
    }

    if (!g_va.vfs.va_call_load_idx || !g_va.vfs.fn_load_entry ||
        !g_va.vfs.fn_blockheap_get || !g_va.vfs.fn_blockheap_alloc ||
        !g_va.vfs.fn_blockheap_free || !g_va.vfs.dat_linkdata_arch_ptr) {
        SM5_LOGW("vfs", "PortVfs skipped (missing VAs in active EXE profile)");
        return 1;
    }

    ei = sm5_exe_get_info();
    if (ei && ei->profile) {
        g_stock_count    = ei->profile->linkdata_entry_count;
        g_voice_entry_id = ei->profile->linkdata_voice_id;
        g_lzp2_tbl_dword = ei->profile->linkdata_lzp2_tbl_off / 4u;
    }

    ensure_vfs_cs();
    mount_paks_and_overrides();

    ok &= sm5_hook_patch_rel_call(g_va.vfs.va_call_load_idx,
                                  (void *)vfs_pp_call_load_idx_stub,
                                  g_va.vfs.fn_load_idx,
                                  &g_vfs_pp_orig_load_idx,
                                  "vfs.portpak.load_idx");
    ok &= vfs_dispatch_set_override_handler(vfs_pp_try_load);
    if (!ok) {
        SM5_LOGE("vfs", "PortVfs hook installation failed");
        vfs_portpak_shutdown(0);
        return 0;
    }

    /* Handle late injection if LINKDATA index was already loaded */
    {
        uint32_t *cur_arch = *(uint32_t * volatile *)g_va.vfs.dat_linkdata_arch_ptr;
        if (sm5_is_valid_ptr(cur_arch) &&
            cur_arch[g_lzp2_tbl_dword] != 0u &&
            cur_arch[VFS_ARCHIVE_ENTRY_BASE_DWORD + (g_stock_count - 1u) * VFS_ARCHIVE_ENTRY_STRIDE_DWORD] != 0u) {
            activate_shadow_archive(cur_arch);
        }
    }

    g_vfs_installed = 1;
    SM5_LOGI("vfs", "PortVfs active (load_idx=0x%08X + unified vfs_dispatch @ 0x%08X)",
             (unsigned)g_va.vfs.va_call_load_idx,
             (unsigned)g_va.vfs.fn_load_entry);
    return 1;
}

void vfs_portpak_shutdown(int process_terminating)
{
    uint32_t i;
    if (g_vfs_installed) {
        SM5_LOGI("vfs", "PortVfs stats: passthrough=%ld ov=%ld virt=%ld voice=%ld fail=%ld",
                 (long)g_stat_passthrough, (long)g_stat_override_hit,
                 (long)g_stat_virtual_hit, (long)g_stat_voice_hit, (long)g_stat_failed);
    }
    if (process_terminating) return;
    vfs_dispatch_set_override_handler(NULL);
    if (__atomic_load_n(&g_vfs_cs_state, __ATOMIC_ACQUIRE) == 2) {
        EnterCriticalSection(&g_vfs_cs);
        for (i = 0; i < VFS_LINKDATA_MAX_SLOTS; i++) {
            free(g_slots[i].loose_path);
            g_slots[i].loose_path = NULL;
            g_slots[i].kind = VFS_SRC_NONE;
        }
        g_transform_count = 0u;
        g_orig_archive    = NULL;
        LeaveCriticalSection(&g_vfs_cs);
    }
    for (i = 0; i < g_pak_count; i++) {
        if (g_paks[i].h_file && g_paks[i].h_file != INVALID_HANDLE_VALUE) {
            CloseHandle(g_paks[i].h_file);
            g_paks[i].h_file = INVALID_HANDLE_VALUE;
        }
        free(g_paks[i].entries);
        g_paks[i].entries = NULL;
    }
    g_pak_count = 0;
    g_stat_l1_paks = 0u;
    g_stat_l2_paks = 0u;
    g_stat_ov_cnt = 0u;
    g_stat_virt_cnt = 0u;
    g_stat_loose_cnt = 0u;
    if (g_voice_ext_handle != INVALID_HANDLE_VALUE) {
        CloseHandle(g_voice_ext_handle);
        g_voice_ext_handle = INVALID_HANDLE_VALUE;
        g_voice_ext_size   = 0;
    }
}

void vfs_portpak_get_status(vfs_portpak_status_t *out)
{
    if (!out)
        return;
    out->installed        = g_vfs_installed;
    out->enabled_cfg      = g_cfg_enable;
    out->packs_cfg        = g_cfg_enable_packs;
    out->pak_count        = g_pak_count;
    out->l1_pak_count     = g_stat_l1_paks;
    out->l2_pak_count     = g_stat_l2_paks;
    out->override_entries = g_stat_ov_cnt;
    out->virtual_entries  = g_stat_virt_cnt;
    out->loose_entries    = g_stat_loose_cnt;
}

int vfs_portpak_has_entry(uint32_t entry_id, uint32_t *out_size)
{
    if (entry_id >= VFS_LINKDATA_MAX_SLOTS || g_slots[entry_id].kind == VFS_SRC_NONE) {
        if (out_size) *out_size = 0;
        return 0;
    }
    if (out_size) *out_size = g_slots[entry_id].uncomp_size;
    return 1;
}

int vfs_portpak_read_entry_slice(uint32_t entry_id, uint32_t offset, uint32_t size, void *dst)
{
    const vfs_slot_t *s;
    if (entry_id >= VFS_LINKDATA_MAX_SLOTS || !dst)
        return 0;
    s = &g_slots[entry_id];
    if (s->kind == VFS_SRC_NONE)
        return 0;
    if (offset > s->uncomp_size || size > s->uncomp_size - offset)
        return 0;
    if (size == 0u)
        return 1;
    if (s->kind == VFS_SRC_LOOSE)
        return read_loose_file_slice(s->loose_path, offset, size, (uint8_t *)dst);
    if (s->kind == VFS_SRC_PAK)
        return pak_read_slice(s->pak_idx, s->pak_ent_idx, offset, size, (uint8_t *)dst);
    return 0;
}

int vfs_portpak_voice_ext_ready(uint32_t *out_size)
{
    if (g_voice_ext_handle == INVALID_HANDLE_VALUE || g_voice_ext_size == 0) {
        if (out_size) *out_size = 0;
        return 0;
    }
    if (out_size) *out_size = g_voice_ext_size;
    return 1;
}

int vfs_portpak_register_transform(uint32_t entry_id, vfs_portpak_transform_fn fn)
{
    uint32_t i;
    if (entry_id >= VFS_LINKDATA_MAX_SLOTS)
        return 0;

    ensure_vfs_cs();
    EnterCriticalSection(&g_vfs_cs);
    for (i = 0u; i < g_transform_count; i++) {
        if (g_transforms[i].entry_id == entry_id) {
            g_transforms[i].fn = fn;
            LeaveCriticalSection(&g_vfs_cs);
            return 1;
        }
    }
    if (!fn) {
        LeaveCriticalSection(&g_vfs_cs);
        return 1;
    }
    if (g_transform_count >= VFS_MAX_TRANSFORMS) {
        LeaveCriticalSection(&g_vfs_cs);
        SM5_LOGW("vfs", "max transform limit (%u) reached for entry_id=%u", VFS_MAX_TRANSFORMS, entry_id);
        return 0;
    }
    g_transforms[g_transform_count].entry_id = entry_id;
    g_transforms[g_transform_count].fn       = fn;
    g_transform_count++;
    LeaveCriticalSection(&g_vfs_cs);
    return 1;
}

int vfs_portpak_read_stock_entry(uint32_t entry_id, void *dst, uint32_t dst_cap, uint32_t *out_size)
{
    void *orig_arch = NULL;
    uint32_t stock_cnt = 0u;
    uint32_t orig_sz = 0u;
    void *res = NULL;

    if (out_size) *out_size = 0u;
    if (!dst || dst_cap == 0u || __atomic_load_n(&g_vfs_cs_state, __ATOMIC_ACQUIRE) != 2)
        return 0;

    EnterCriticalSection(&g_vfs_cs);
    orig_arch = g_orig_archive;
    stock_cnt = g_stock_count;
    LeaveCriticalSection(&g_vfs_cs);

    if (!sm5_is_valid_ptr(orig_arch) || entry_id >= stock_cnt)
        return 0;

    orig_sz = ((const uint32_t *)orig_arch)[VFS_ARCHIVE_ENTRY_BASE_DWORD + entry_id * VFS_ARCHIVE_ENTRY_STRIDE_DWORD];
    if (orig_sz == 0u || orig_sz > dst_cap)
        return 0;

    /* Serialize vanilla synchronous I/O on orig_arch (+0x00..0x17 mutable state & h_file). */
    EnterCriticalSection(&g_stock_io_cs);
    res = vfs_dispatch_call_vanilla(orig_arch, (int)entry_id, dst, 0u, orig_sz);
    LeaveCriticalSection(&g_stock_io_cs);
    if (!res)
        return 0;

    if (out_size) *out_size = orig_sz;
    return 1;
}
