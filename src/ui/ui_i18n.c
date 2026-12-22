/* ============================================================================
 * ui_i18n.c - UTF-8 External Multi-Language Translation Engine
 * ============================================================================ */
#include "ui/ui_i18n.h"
#include "ui/ui_overlay_font.h"
#include "core/sm5_log.h"
#include "core/sm5_param.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define I18N_POOL_INIT_CAP  32768u
#define I18N_HASH_INIT_CAP  2048u
#define I18N_EMPTY_OFF      0xFFFFFFFFu
#define I18N_MAX_FILE_BYTES (4u * 1024u * 1024u)

typedef struct i18n_slot_s {
    uint32_t hash;
    uint32_t key_off;  /* I18N_EMPTY_OFF = empty slot */
    uint32_t val_off;
} i18n_slot_t;

typedef struct i18n_table_s {
    char        *pool;
    uint32_t     pool_len;
    uint32_t     pool_cap;

    i18n_slot_t *slots;
    uint32_t     slot_cap;   /* Power of 2 */
    uint32_t     entry_count;
} i18n_table_t;

static struct {
    int            inited;
    SRWLOCK        req_lock;
    int            has_pending;
    char           pending_code[32];

    ui_lang_info_t langs[UI_I18N_MAX_LANGS];
    uint32_t       lang_count;
    int            active_idx;
    uint32_t       generation;

    i18n_table_t   tbl;
} g_i18n;

/* ---- Helpers ---- */
static uint32_t fnv1a_32(const char *s, size_t len)
{
    uint32_t h = 2166136261u;
    size_t i;
    for (i = 0; i < len; i++) {
        h ^= (uint8_t)s[i];
        h *= 16777619u;
    }
    return h ? h : 1u;
}

static void utf8_to_wide(const char *utf8, wchar_t *dst, size_t dst_cap)
{
    int n;
    if (!dst || dst_cap == 0) return;
    dst[0] = L'\0';
    if (!utf8 || !utf8[0]) return;
    n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, dst, (int)dst_cap);
    if (n <= 0)
        dst[0] = L'\0';
    dst[dst_cap - 1] = L'\0';
}

static char *trim_inplace(char *s)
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

/* ---- Contiguous Pool & Open-Addressing Hash Table ---- */
static void tbl_free(i18n_table_t *t)
{
    free(t->pool);
    free(t->slots);
    memset(t, 0, sizeof(*t));
}

static int tbl_init(i18n_table_t *t)
{
    uint32_t i;
    memset(t, 0, sizeof(*t));
    t->pool = (char *)malloc(I18N_POOL_INIT_CAP);
    t->slots = (i18n_slot_t *)malloc(I18N_HASH_INIT_CAP * sizeof(i18n_slot_t));
    if (!t->pool || !t->slots) {
        tbl_free(t);
        return 0;
    }
    t->pool_cap = I18N_POOL_INIT_CAP;
    t->pool_len = 0u;
    t->slot_cap = I18N_HASH_INIT_CAP;
    t->entry_count = 0u;
    for (i = 0; i < t->slot_cap; i++)
        t->slots[i].key_off = I18N_EMPTY_OFF;
    return 1;
}

static uint32_t tbl_pool_append(i18n_table_t *t, const char *s, size_t len, int unescape)
{
    uint32_t off = t->pool_len;
    size_t need = (size_t)t->pool_len + len + 1u;
    if (need > (size_t)t->pool_cap) {
        uint32_t new_cap = t->pool_cap ? t->pool_cap : I18N_POOL_INIT_CAP;
        char *np;
        while ((size_t)new_cap < need) {
            if (new_cap > 0x40000000u) return I18N_EMPTY_OFF;
            new_cap *= 2u;
        }
        np = (char *)realloc(t->pool, new_cap);
        if (!np) return I18N_EMPTY_OFF;
        t->pool = np;
        t->pool_cap = new_cap;
    }

    if (!unescape) {
        memcpy(t->pool + off, s, len);
        t->pool[off + (uint32_t)len] = '\0';
        t->pool_len = off + (uint32_t)len + 1u;
    } else {
        size_t i;
        uint32_t w = off;
        for (i = 0; i < len; i++) {
            if (s[i] == '\\' && i + 1 < len) {
                char c = s[i + 1];
                if (c == 'n')      { t->pool[w++] = '\n'; i++; continue; }
                else if (c == 't') { t->pool[w++] = '\t'; i++; continue; }
                else if (c == '\\'){ t->pool[w++] = '\\'; i++; continue; }
            }
            t->pool[w++] = s[i];
        }
        t->pool[w++] = '\0';
        t->pool_len = w;
    }
    return off;
}

static int tbl_grow_hash(i18n_table_t *t)
{
    uint32_t new_cap = t->slot_cap * 2u;
    uint32_t mask = new_cap - 1u;
    i18n_slot_t *ns;
    uint32_t i;

    if (new_cap < t->slot_cap) return 0;
    ns = (i18n_slot_t *)malloc(new_cap * sizeof(i18n_slot_t));
    if (!ns) return 0;

    for (i = 0; i < new_cap; i++)
        ns[i].key_off = I18N_EMPTY_OFF;

    for (i = 0; i < t->slot_cap; i++) {
        if (t->slots[i].key_off != I18N_EMPTY_OFF) {
            uint32_t pos = t->slots[i].hash & mask;
            while (ns[pos].key_off != I18N_EMPTY_OFF)
                pos = (pos + 1u) & mask;
            ns[pos] = t->slots[i];
        }
    }

    free(t->slots);
    t->slots = ns;
    t->slot_cap = new_cap;
    return 1;
}

static int tbl_put(i18n_table_t *t, const char *full_key, const char *val)
{
    size_t klen = strlen(full_key);
    size_t vlen = strlen(val);
    uint32_t h, mask, pos, koff, voff;

    if ((t->entry_count + 1u) * 10u >= t->slot_cap * 6u) {
        if (!tbl_grow_hash(t))
            return 0;
    }

    h = fnv1a_32(full_key, klen);
    mask = t->slot_cap - 1u;
    pos = h & mask;

    while (t->slots[pos].key_off != I18N_EMPTY_OFF) {
        if (t->slots[pos].hash == h &&
            strcmp(t->pool + t->slots[pos].key_off, full_key) == 0) {
            voff = tbl_pool_append(t, val, vlen, 1);
            if (voff == I18N_EMPTY_OFF) return 0;
            t->slots[pos].val_off = voff;
            return 1;
        }
        pos = (pos + 1u) & mask;
    }

    koff = tbl_pool_append(t, full_key, klen, 0);
    if (koff == I18N_EMPTY_OFF) return 0;
    voff = tbl_pool_append(t, val, vlen, 1);
    if (voff == I18N_EMPTY_OFF) return 0;

    t->slots[pos].hash = h;
    t->slots[pos].key_off = koff;
    t->slots[pos].val_off = voff;
    t->entry_count++;
    return 1;
}

static const char *tbl_get(const i18n_table_t *t, const char *full_key, size_t klen)
{
    uint32_t h, mask, pos;
    if (!t->slots || t->entry_count == 0u)
        return NULL;

    h = fnv1a_32(full_key, klen);
    mask = t->slot_cap - 1u;
    pos = h & mask;

    while (t->slots[pos].key_off != I18N_EMPTY_OFF) {
        if (t->slots[pos].hash == h) {
            const char *ek = t->pool + t->slots[pos].key_off;
            if (strncmp(ek, full_key, klen) == 0 && ek[klen] == '\0')
                return t->pool + t->slots[pos].val_off;
        }
        pos = (pos + 1u) & mask;
    }
    return NULL;
}

/* ---- File Loading & INI Parsing ---- */
static char *read_utf8_file(const char *path, DWORD *out_len)
{
    HANDLE hf;
    DWORD fsz, rd = 0;
    char *buf;

    hf = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                     NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE)
        return NULL;

    fsz = GetFileSize(hf, NULL);
    if (fsz == INVALID_FILE_SIZE || fsz == 0u || fsz > I18N_MAX_FILE_BYTES) {
        CloseHandle(hf);
        return NULL;
    }

    buf = (char *)malloc((size_t)fsz + 1u);
    if (!buf) {
        CloseHandle(hf);
        return NULL;
    }
    if (!ReadFile(hf, buf, fsz, &rd, NULL)) {
        free(buf);
        CloseHandle(hf);
        return NULL;
    }
    CloseHandle(hf);
    buf[rd] = '\0';
    if (out_len) *out_len = rd;
    return buf;
}

static void parse_meta_only(const char *path, ui_lang_info_t *info)
{
    DWORD rd = 0;
    char *buf = read_utf8_file(path, &rd);
    char *p;
    int in_meta = 0;

    if (!buf) return;
    p = buf;
    if (rd >= 3u && (uint8_t)p[0] == 0xEFu && (uint8_t)p[1] == 0xBBu && (uint8_t)p[2] == 0xBFu)
        p += 3;

    while (*p) {
        char *nl = strchr(p, '\n');
        char *line;
        if (nl) *nl = '\0';
        line = trim_inplace(p);
        p = nl ? (nl + 1) : (p + strlen(p));

        if (!line[0] || line[0] == ';' || line[0] == '#')
            continue;
        if (line[0] == '[') {
            char *rb = strchr(line, ']');
            if (rb) *rb = '\0';
            if (_stricmp(line + 1, "Meta") == 0) {
                in_meta = 1;
            } else if (in_meta) {
                break; /* Finished [Meta] section */
            }
            continue;
        }
        if (in_meta) {
            char *eq = strchr(line, '=');
            char *k, *v;
            if (!eq) continue;
            *eq = '\0';
            k = trim_inplace(line);
            v = trim_inplace(eq + 1);
            if (_stricmp(k, "Name") == 0 && v[0]) {
                strncpy(info->display_name, v, sizeof(info->display_name) - 1);
                info->display_name[sizeof(info->display_name) - 1] = '\0';
            } else if (_stricmp(k, "FontPrimary") == 0 && v[0]) {
                utf8_to_wide(v, info->font_primary, SM5_ARRAY_LEN(info->font_primary));
            } else if (_stricmp(k, "FontFallback1") == 0 && v[0]) {
                utf8_to_wide(v, info->font_fb1, SM5_ARRAY_LEN(info->font_fb1));
            } else if (_stricmp(k, "FontFallback2") == 0 && v[0]) {
                utf8_to_wide(v, info->font_fb2, SM5_ARRAY_LEN(info->font_fb2));
            }
        }
    }
    free(buf);
}

static int parse_full_pack(const char *path, i18n_table_t *out_tbl, ui_lang_info_t *meta_out)
{
    DWORD rd = 0;
    char *buf = read_utf8_file(path, &rd);
    char *p;
    const char *sec_prefix = NULL;
    int in_meta = 0;

    if (!buf) return 0;
    if (!tbl_init(out_tbl)) {
        free(buf);
        return 0;
    }

    p = buf;
    if (rd >= 3u && (uint8_t)p[0] == 0xEFu && (uint8_t)p[1] == 0xBBu && (uint8_t)p[2] == 0xBFu)
        p += 3;

    while (*p) {
        char *nl = strchr(p, '\n');
        char *line;
        if (nl) *nl = '\0';
        line = trim_inplace(p);
        p = nl ? (nl + 1) : (p + strlen(p));

        if (!line[0] || line[0] == ';' || line[0] == '#')
            continue;
        if (line[0] == '[') {
            char *rb = strchr(line, ']');
            if (rb) *rb = '\0';
            in_meta = 0;
            sec_prefix = NULL;
            if (_stricmp(line + 1, "Meta") == 0)             in_meta = 1;
            else if (_stricmp(line + 1, "UI") == 0)          sec_prefix = "ui:";
            else if (_stricmp(line + 1, "Section") == 0)     sec_prefix = "sec:";
            else if (_stricmp(line + 1, "Param") == 0)       sec_prefix = "p:";
            else if (_stricmp(line + 1, "Stage") == 0)       sec_prefix = "st:";
            else if (_stricmp(line + 1, "SearchIndex") == 0) sec_prefix = "si:";
            continue;
        }
        {
            char *eq = strchr(line, '=');
            char *k, *v;
            if (!eq) continue;
            *eq = '\0';
            k = trim_inplace(line);
            v = trim_inplace(eq + 1);
            if (!k[0]) continue;

            if (in_meta && meta_out) {
                if (_stricmp(k, "Name") == 0 && v[0]) {
                    strncpy(meta_out->display_name, v, sizeof(meta_out->display_name) - 1);
                    meta_out->display_name[sizeof(meta_out->display_name) - 1] = '\0';
                } else if (_stricmp(k, "FontPrimary") == 0 && v[0]) {
                    utf8_to_wide(v, meta_out->font_primary, SM5_ARRAY_LEN(meta_out->font_primary));
                } else if (_stricmp(k, "FontFallback1") == 0 && v[0]) {
                    utf8_to_wide(v, meta_out->font_fb1, SM5_ARRAY_LEN(meta_out->font_fb1));
                } else if (_stricmp(k, "FontFallback2") == 0 && v[0]) {
                    utf8_to_wide(v, meta_out->font_fb2, SM5_ARRAY_LEN(meta_out->font_fb2));
                }
            } else if (sec_prefix) {
                char fkey[256];
                int n = _snprintf(fkey, sizeof(fkey), "%s%s", sec_prefix, k);
                if (n > 0 && (size_t)n < sizeof(fkey))
                    tbl_put(out_tbl, fkey, v);
            }
        }
    }

    free(buf);
    return 1;
}

static void init_default_fonts(ui_lang_info_t *info)
{
    wcsncpy(info->font_primary, L"Microsoft YaHei UI", 63);
    wcsncpy(info->font_fb1,     L"Segoe UI",           63);
    wcsncpy(info->font_fb2,     L"Yu Gothic UI",       63);
    info->font_primary[63] = L'\0';
    info->font_fb1[63]     = L'\0';
    info->font_fb2[63]     = L'\0';
}

static int find_lang_by_code(const char *code)
{
    uint32_t i;
    if (!code || !code[0]) return -1;
    for (i = 0; i < g_i18n.lang_count; i++) {
        if (_stricmp(g_i18n.langs[i].code, code) == 0)
            return (int)i;
    }
    return -1;
}

static int resolve_auto_language(void)
{
    int idx = -1;

    /* 1. Follow Windows OS UI language (independent of host game EXE edition) */
    {
        LANGID lid = GetUserDefaultUILanguage();
        WORD primary = PRIMARYLANGID(lid);
        WORD sub = SUBLANGID(lid);
        if (primary == LANG_CHINESE) {
            if (sub == SUBLANG_CHINESE_TRADITIONAL ||
                sub == SUBLANG_CHINESE_HONGKONG ||
                sub == SUBLANG_CHINESE_MACAU)
                idx = find_lang_by_code("zh-TW");
            else
                idx = find_lang_by_code("zh-CN");
        } else if (primary == LANG_JAPANESE) {
            idx = find_lang_by_code("ja-JP");
        } else if (primary == LANG_ENGLISH) {
            idx = find_lang_by_code("en-US");
        }
        if (idx >= 0) return idx;
    }

    /* 2. Fallback to en-US or first available */
    idx = find_lang_by_code("en-US");
    return (idx >= 0) ? idx : 0;
}

static void apply_language_internal(const char *code_or_auto, int push_fonts)
{
    int idx;
    ui_lang_info_t *info;
    i18n_table_t next_tbl;

    if (g_i18n.lang_count == 0u)
        return;

    if (!code_or_auto || !code_or_auto[0] || _stricmp(code_or_auto, "auto") == 0) {
        idx = resolve_auto_language();
    } else {
        idx = find_lang_by_code(code_or_auto);
        if (idx < 0)
            idx = resolve_auto_language();
    }

    info = &g_i18n.langs[idx];
    memset(&next_tbl, 0, sizeof(next_tbl));

    if (!info->is_builtin) {
        char path[MAX_PATH];
        _snprintf(path, sizeof(path), "%s\\config\\lang\\%s.ini",
                  g_sm5_mod_dir, info->code);
        path[sizeof(path) - 1] = '\0';
        if (!parse_full_pack(path, &next_tbl, info)) {
            SM5_LOGW("ui_i18n", "Failed to load language pack %s -> using built-in English fallback",
                     path);
        }
    }

    tbl_free(&g_i18n.tbl);
    g_i18n.tbl = next_tbl;
    g_i18n.active_idx = idx;
    g_i18n.generation++;

    if (push_fonts) {
        ui_font_set_families(info->font_primary, info->font_fb1, info->font_fb2);
    }

    SM5_LOGI("ui_i18n", "Active language: %s (%s) entries=%u builtin=%d",
             info->code, info->display_name, g_i18n.tbl.entry_count, info->is_builtin);
}

/* ---- Public API ---- */
void ui_i18n_rescan(void)
{
    char pattern[MAX_PATH];
    char prev_code[32];
    WIN32_FIND_DATAA fd;
    HANDLE hfind;
    int has_en_us = 0;

    prev_code[0] = '\0';
    if (g_i18n.active_idx >= 0 && (uint32_t)g_i18n.active_idx < g_i18n.lang_count) {
        strncpy(prev_code, g_i18n.langs[g_i18n.active_idx].code, sizeof(prev_code) - 1);
        prev_code[sizeof(prev_code) - 1] = '\0';
    }

    g_i18n.lang_count = 0u;

    _snprintf(pattern, sizeof(pattern), "%s\\config\\lang\\*.ini", g_sm5_mod_dir);
    pattern[sizeof(pattern) - 1] = '\0';

    hfind = FindFirstFileA(pattern, &fd);
    if (hfind != INVALID_HANDLE_VALUE) {
        do {
            size_t flen;
            char code[32];
            char full_path[MAX_PATH];
            ui_lang_info_t *slot;

            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                continue;
            if (_stricmp(fd.cFileName, "template.ini") == 0)
                continue;
            flen = strlen(fd.cFileName);
            if (flen <= 4u || _stricmp(fd.cFileName + flen - 4u, ".ini") != 0)
                continue;
            if (flen - 4u >= sizeof(code))
                continue;
            if (g_i18n.lang_count >= UI_I18N_MAX_LANGS)
                break;

            memcpy(code, fd.cFileName, flen - 4u);
            code[flen - 4u] = '\0';

            slot = &g_i18n.langs[g_i18n.lang_count];
            memset(slot, 0, sizeof(*slot));
            memcpy(slot->code, code, flen - 4u + 1u);
            memcpy(slot->display_name, code, flen - 4u + 1u);
            init_default_fonts(slot);
            slot->is_builtin = 0;

            _snprintf(full_path, sizeof(full_path), "%s\\config\\lang\\%s",
                      g_sm5_mod_dir, fd.cFileName);
            full_path[sizeof(full_path) - 1] = '\0';
            parse_meta_only(full_path, slot);

            if (_stricmp(code, "en-US") == 0)
                has_en_us = 1;
            g_i18n.lang_count++;
        } while (FindNextFileA(hfind, &fd));
        FindClose(hfind);
    }

    /* Always guarantee an en-US fallback entry even if config/lang/ is empty */
    if (!has_en_us && g_i18n.lang_count < UI_I18N_MAX_LANGS) {
        ui_lang_info_t *slot = &g_i18n.langs[g_i18n.lang_count++];
        memset(slot, 0, sizeof(*slot));
        strncpy(slot->code, "en-US", sizeof(slot->code) - 1);
        strncpy(slot->display_name, "English (Built-in)", sizeof(slot->display_name) - 1);
        init_default_fonts(slot);
        slot->is_builtin = 1;
    }

    /* Re-anchor active_idx if rescan was called after init */
    if (prev_code[0]) {
        int found = find_lang_by_code(prev_code);
        g_i18n.active_idx = (found >= 0) ? found : 0;
    } else if (g_i18n.active_idx < 0 || (uint32_t)g_i18n.active_idx >= g_i18n.lang_count) {
        g_i18n.active_idx = 0;
    }
}

int ui_i18n_init(const char *initial_lang)
{
    if (g_i18n.inited)
        return 1;

    memset(&g_i18n, 0, sizeof(g_i18n));
    InitializeSRWLock(&g_i18n.req_lock);
    g_i18n.active_idx = 0;

    ui_i18n_rescan();
    apply_language_internal(initial_lang, 1);
    g_i18n.inited = 1;
    return 1;
}

void ui_i18n_shutdown(int proc_term)
{
    if (!g_i18n.inited)
        return;
    if (!proc_term) {
        tbl_free(&g_i18n.tbl);
    }
    memset(&g_i18n, 0, sizeof(g_i18n));
}

uint32_t ui_i18n_lang_count(void)
{
    return g_i18n.lang_count;
}

const ui_lang_info_t *ui_i18n_lang_at(uint32_t idx)
{
    if (idx >= g_i18n.lang_count)
        return NULL;
    return &g_i18n.langs[idx];
}

int ui_i18n_active_index(void)
{
    return g_i18n.active_idx;
}

const char *ui_i18n_active_code(void)
{
    if (g_i18n.active_idx < 0 || (uint32_t)g_i18n.active_idx >= g_i18n.lang_count)
        return "en-US";
    return g_i18n.langs[g_i18n.active_idx].code;
}

const char *ui_i18n_active_name(void)
{
    if (g_i18n.active_idx < 0 || (uint32_t)g_i18n.active_idx >= g_i18n.lang_count)
        return "English";
    return g_i18n.langs[g_i18n.active_idx].display_name;
}

void ui_i18n_request_language(const char *code_or_auto)
{
    if (!g_i18n.inited)
        return;
    AcquireSRWLockExclusive(&g_i18n.req_lock);
    strncpy(g_i18n.pending_code, (code_or_auto && code_or_auto[0]) ? code_or_auto : "auto",
            sizeof(g_i18n.pending_code) - 1);
    g_i18n.pending_code[sizeof(g_i18n.pending_code) - 1] = '\0';
    g_i18n.has_pending = 1;
    ReleaseSRWLockExclusive(&g_i18n.req_lock);
}

int ui_i18n_sync_render_thread(void)
{
    char req[32];
    int do_switch = 0;

    if (!g_i18n.inited)
        return 0;

    AcquireSRWLockExclusive(&g_i18n.req_lock);
    if (g_i18n.has_pending) {
        strncpy(req, g_i18n.pending_code, sizeof(req) - 1);
        req[sizeof(req) - 1] = '\0';
        g_i18n.has_pending = 0;
        do_switch = 1;
    }
    ReleaseSRWLockExclusive(&g_i18n.req_lock);

    if (!do_switch)
        return 0;

    apply_language_internal(req, 1);
    return 1;
}

uint32_t ui_i18n_generation(void)
{
    return g_i18n.generation;
}

/* ---- Lookup API ---- */
const char *ui_i18n_ui(const char *key, const char *fallback)
{
    char buf[160];
    int n;
    const char *v;

    if (!key || !key[0])
        return fallback ? fallback : "";
    if (g_i18n.tbl.entry_count > 0u) {
        n = _snprintf(buf, sizeof(buf), "ui:%s", key);
        if (n > 0 && (size_t)n < sizeof(buf)) {
            v = tbl_get(&g_i18n.tbl, buf, (size_t)n);
            if (v && v[0]) return v;
        }
    }
    return fallback ? fallback : key;
}

const char *ui_i18n_section(const char *section)
{
    char buf[128];
    int n;
    const char *v;

    if (!section || !section[0])
        return "";
    if (g_i18n.tbl.entry_count > 0u) {
        n = _snprintf(buf, sizeof(buf), "sec:%s", section);
        if (n > 0 && (size_t)n < sizeof(buf)) {
            v = tbl_get(&g_i18n.tbl, buf, (size_t)n);
            if (v && v[0]) return v;
        }
    }
    return section;
}

const char *ui_i18n_param_label(const sm5_param_t *p)
{
    char buf[192];
    int n;
    const char *v;

    if (!p) return "";
    if (g_i18n.tbl.entry_count > 0u && p->section && p->key) {
        n = _snprintf(buf, sizeof(buf), "p:%s.%s.label", p->section, p->key);
        if (n > 0 && (size_t)n < sizeof(buf)) {
            v = tbl_get(&g_i18n.tbl, buf, (size_t)n);
            if (v && v[0]) return v;
        }
    }
    if (p->label && p->label[0]) return p->label;
    return p->key ? p->key : "";
}

const char *ui_i18n_param_tip(const sm5_param_t *p)
{
    char buf[192];
    int n;
    const char *v;

    if (!p) return "";
    if (g_i18n.tbl.entry_count > 0u && p->section && p->key) {
        n = _snprintf(buf, sizeof(buf), "p:%s.%s.tip", p->section, p->key);
        if (n > 0 && (size_t)n < sizeof(buf)) {
            v = tbl_get(&g_i18n.tbl, buf, (size_t)n);
            if (v && v[0]) return v;
        }
    }
    return (p->tooltip && p->tooltip[0]) ? p->tooltip : "";
}

const char *ui_i18n_param_enum(const sm5_param_t *p, int idx)
{
    char buf[208];
    int n;
    const char *v;

    if (!p || idx < 0 || idx >= p->enum_count)
        return "";
    if (g_i18n.tbl.entry_count > 0u && p->section && p->key) {
        n = _snprintf(buf, sizeof(buf), "p:%s.%s.enum.%d", p->section, p->key, idx);
        if (n > 0 && (size_t)n < sizeof(buf)) {
            v = tbl_get(&g_i18n.tbl, buf, (size_t)n);
            if (v && v[0]) return v;
        }
    }
    return (p->enum_names && p->enum_names[idx]) ? p->enum_names[idx] : "";
}

const char *ui_i18n_stage_name(int stage_id, const char *fallback)
{
    char buf[64];
    int n;
    const char *v;

    if (stage_id >= 0 && g_i18n.tbl.entry_count > 0u) {
        n = _snprintf(buf, sizeof(buf), "st:Stage%02d", stage_id);
        if (n > 0 && (size_t)n < sizeof(buf)) {
            v = tbl_get(&g_i18n.tbl, buf, (size_t)n);
            if (v && v[0]) return v;
        }
        n = _snprintf(buf, sizeof(buf), "st:%d", stage_id);
        if (n > 0 && (size_t)n < sizeof(buf)) {
            v = tbl_get(&g_i18n.tbl, buf, (size_t)n);
            if (v && v[0]) return v;
        }
    }
    return fallback ? fallback : "Unknown";
}

const char *ui_i18n_search_index(const sm5_param_t *p)
{
    char buf[192];
    int n;
    const char *v;

    if (!p || g_i18n.tbl.entry_count == 0u || !p->section || !p->key)
        return NULL;
    n = _snprintf(buf, sizeof(buf), "si:%s.%s", p->section, p->key);
    if (n > 0 && (size_t)n < sizeof(buf)) {
        v = tbl_get(&g_i18n.tbl, buf, (size_t)n);
        if (v && v[0]) return v;
    }
    return NULL;
}
