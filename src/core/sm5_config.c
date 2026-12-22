/* ============================================================================
 * sm5_config.c - INI Parser, Env Override Tracking & Dynamic Atomic Diff Saver
 * ============================================================================ */
#include "sm5_config.h"
#include "sm5_param.h"
#include "sm5_io.h"
#include "sm5_log.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* ---- Growable dynamic string buffer (eliminates 64 KiB _snprintf truncation) ---- */
typedef struct sm5_strbuf_s {
    char  *data;
    size_t len;
    size_t cap;
    int    oom;
} sm5_strbuf_t;

static int sb_init(sm5_strbuf_t *sb, size_t initial_cap)
{
    if (initial_cap < 4096u)
        initial_cap = 4096u;
    sb->data = (char *)malloc(initial_cap);
    sb->len  = 0u;
    sb->cap  = sb->data ? initial_cap : 0u;
    sb->oom  = sb->data ? 0 : 1;
    if (sb->data)
        sb->data[0] = '\0';
    return !sb->oom;
}

static void sb_free(sm5_strbuf_t *sb)
{
    free(sb->data);
    sb->data = NULL;
    sb->len  = 0u;
    sb->cap  = 0u;
}

static int sb_reserve(sm5_strbuf_t *sb, size_t need_cap)
{
    size_t new_cap;
    char *p;
    if (sb->oom)
        return 0;
    if (need_cap <= sb->cap)
        return 1;
    new_cap = sb->cap ? sb->cap : 4096u;
    while (new_cap < need_cap) {
        if (new_cap > ((size_t)1u << 26)) { /* 64 MiB hard cap */
            sb->oom = 1;
            return 0;
        }
        new_cap *= 2u;
    }
    p = (char *)realloc(sb->data, new_cap);
    if (!p) {
        sb->oom = 1;
        return 0;
    }
    sb->data = p;
    sb->cap  = new_cap;
    return 1;
}

static int sb_appendf(sm5_strbuf_t *sb, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (sb->oom)
        return 0;

    for (;;) {
        size_t avail = sb->cap - sb->len;
        va_start(ap, fmt);
        n = vsnprintf(sb->data + sb->len, avail, fmt, ap);
        va_end(ap);

        if (n >= 0 && (size_t)n < avail) {
            sb->len += (size_t)n;
            return 1;
        }

        if (n >= 0) {
            /* C99 vsnprintf returned required length */
            if (!sb_reserve(sb, sb->len + (size_t)n + 1u))
                return 0;
        } else {
            /* Legacy MSVCRT -1 on truncation: double buffer and retry */
            if (!sb_reserve(sb, sb->cap * 2u))
                return 0;
        }
    }
}

/* ---- Baseline snapshot & path / env override state ---- */
static char     g_main_ini_path[MAX_PATH];
static char     g_local_ini_path[MAX_PATH];
static int      g_has_local_ini = 0;

static char    *g_base_pool = NULL;
static size_t   g_base_pool_len = 0u;
static uint32_t g_base_off[SM5_MAX_PARAMS];
static uint8_t  g_base_valid[SM5_MAX_PARAMS];
static int      g_base_captured = 0;

static uint8_t  g_env_overridden[SM5_MAX_PARAMS];
static uint32_t g_env_override_cnt = 0u;

static int is_saveable_param(const sm5_param_t *p)
{
    if (!p)
        return 0;
    if (p->flags & (SM5_PF_READONLY | SM5_PF_NO_SAVE))
        return 0;
    if (p->type == SM5_PARAM_ACTION || p->type == SM5_PARAM_TABLE)
        return 0;
    return 1;
}

static char *trim_inplace(char *s)
{
    char *end;
    while (*s && isspace((unsigned char)*s)) s++;
    end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) *--end = '\0';
    return s;
}

static void strip_inline_comment(char *s)
{
    int in_quotes = 0;
    char *p;
    for (p = s; *p; p++) {
        if (*p == '"') {
            in_quotes = !in_quotes;
        } else if (!in_quotes && (*p == ';' || *p == '#')) {
            /* Only strip if at start or preceded by whitespace (preserves paths/colors). */
            if (p == s || isspace((unsigned char)p[-1])) {
                *p = '\0';
                return;
            }
        }
    }
}

int sm5_config_load_ini_ex(const char *ini_path, int invoke_cb)
{
    HANDLE fh;
    LARGE_INTEGER fsz;
    DWORD to_read, got = 0;
    char *buf, *cursor;
    char cur_sec[64] = "";
    int applied = 0;
    int first_line = 1;

    if (!ini_path || !ini_path[0])
        return -1;
    fh = CreateFileA(ini_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                     NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh == INVALID_HANDLE_VALUE)
        return -1;

    if (!GetFileSizeEx(fh, &fsz) || fsz.QuadPart <= 0 || fsz.QuadPart > (4 * 1024 * 1024)) {
        CloseHandle(fh);
        return 0;
    }
    to_read = (DWORD)fsz.QuadPart;
    buf = (char *)HeapAlloc(GetProcessHeap(), 0, (size_t)to_read + 1u);
    if (!buf) {
        CloseHandle(fh);
        return -1;
    }
    if (!ReadFile(fh, buf, to_read, &got, NULL)) {
        HeapFree(GetProcessHeap(), 0, buf);
        CloseHandle(fh);
        return -1;
    }
    CloseHandle(fh);
    buf[got] = '\0';

    cursor = buf;
    while (*cursor) {
        char *eol = cursor;
        char *p;
        while (*eol && *eol != '\n' && *eol != '\r')
            eol++;
        if (*eol) {
            *eol++ = '\0';
            while (*eol == '\n' || *eol == '\r')
                eol++;
        }

        p = cursor;
        cursor = eol;

        /* Skip UTF-8 BOM on first line if present */
        if (first_line) {
            first_line = 0;
            if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF)
                p += 3;
        }
        p = trim_inplace(p);
        if (!p[0] || p[0] == ';' || p[0] == '#')
            continue;

        if (p[0] == '[') {
            char *rb = strchr(p, ']');
            if (rb) {
                *rb = '\0';
                lstrcpynA(cur_sec, trim_inplace(p + 1), (int)sizeof(cur_sec));
            }
            continue;
        }

        {
            char *eq = strchr(p, '=');
            char *key, *val;
            const sm5_param_t *param;
            if (!eq || !cur_sec[0])
                continue;
            *eq = '\0';
            key = trim_inplace(p);
            val = eq + 1;
            strip_inline_comment(val);
            val = trim_inplace(val);
            param = sm5_param_find(cur_sec, key);
            if (param) {
                if (sm5_param_set_from_string(param, val, invoke_cb))
                    applied++;
                else
                    SM5_LOGW("config", "Invalid value for %s.%s = '%s'", cur_sec, key, val);
            } else {
                SM5_LOGD("config", "Unknown/unregistered key ignored: %s.%s", cur_sec, key);
            }
        }
    }

    HeapFree(GetProcessHeap(), 0, buf);
    SM5_LOGI("config", "Loaded %d settings from %s", applied, ini_path);
    return applied;
}

int sm5_config_load_ini(const char *ini_path)
{
    return sm5_config_load_ini_ex(ini_path, 0);
}

void sm5_config_capture_base_snapshot(void)
{
    sm5_strbuf_t sb;
    uint32_t i, n = sm5_param_count();

    free(g_base_pool);
    g_base_pool = NULL;
    g_base_pool_len = 0u;
    memset(g_base_off, 0, sizeof(g_base_off));
    memset(g_base_valid, 0, sizeof(g_base_valid));
    g_base_captured = 0;

    if (!sb_init(&sb, 16u * 1024u))
        return;

    for (i = 0u; i < n && i < SM5_MAX_PARAMS; i++) {
        const sm5_param_t *p = sm5_param_at(i);
        char val[320];
        size_t vlen;
        if (!is_saveable_param(p))
            continue;
        if (!sm5_param_format_value(p, val, sizeof(val)))
            continue;
        vlen = strlen(val);
        if (!sb_reserve(&sb, sb.len + vlen + 1u))
            break;
        g_base_off[i]   = (uint32_t)sb.len;
        g_base_valid[i] = 1u;
        memcpy(sb.data + sb.len, val, vlen + 1u);
        sb.len += vlen + 1u;
    }

    if (!sb.oom) {
        g_base_pool     = sb.data;
        g_base_pool_len = sb.len;
        g_base_captured = 1;
    } else {
        sb_free(&sb);
    }
}

void sm5_config_set_paths(const char *main_ini, const char *local_ini, int has_local_ini)
{
    lstrcpynA(g_main_ini_path,  main_ini  ? main_ini  : "", (int)sizeof(g_main_ini_path));
    lstrcpynA(g_local_ini_path, local_ini ? local_ini : "", (int)sizeof(g_local_ini_path));
    g_has_local_ini = has_local_ini ? 1 : 0;
}

int sm5_config_has_local_ini(void)
{
    return g_has_local_ini;
}

const char *sm5_config_get_save_target(void)
{
    if (g_has_local_ini && g_local_ini_path[0])
        return g_local_ini_path;
    return g_main_ini_path;
}

int sm5_config_apply_env_overrides(void)
{
    uint32_t i, n = sm5_param_count();
    int overridden = 0;
    char buf[512];

    memset(g_env_overridden, 0, sizeof(g_env_overridden));
    g_env_override_cnt = 0u;

    for (i = 0; i < n && i < SM5_MAX_PARAMS; i++) {
        const sm5_param_t *p = sm5_param_at(i);
        DWORD r;
        if (!p || !p->env_alias || !p->env_alias[0])
            continue;
        r = GetEnvironmentVariableA(p->env_alias, buf, (DWORD)sizeof(buf));
        if (r > 0u && r < (DWORD)sizeof(buf)) {
            if (sm5_param_set_from_string(p, buf, 0)) {
                g_env_overridden[i] = 1u;
                g_env_override_cnt++;
                SM5_LOGI("config", "Env override %s -> %s.%s = %s",
                         p->env_alias, p->section, p->key, buf);
                overridden++;
            }
        }
    }
    return overridden;
}

int sm5_config_is_env_overridden(const sm5_param_t *p)
{
    uint32_t idx = sm5_param_index(p);
    if (idx >= SM5_MAX_PARAMS)
        return 0;
    return g_env_overridden[idx] ? 1 : 0;
}

uint32_t sm5_config_env_override_count(void)
{
    return g_env_override_cnt;
}

static int save_ini_internal(const char *ini_path, int diff_only)
{
    sm5_strbuf_t sb;
    uint32_t i, j, n = sm5_param_count();
    const char *seen_secs[64];
    uint32_t n_secs = 0u;
    uint32_t keys_written = 0u;
    int ok;

    if (!ini_path || !ini_path[0])
        return 0;

    if (!sb_init(&sb, diff_only ? (16u * 1024u) : (128u * 1024u)))
        return 0;

    if (diff_only) {
        sb_appendf(&sb,
                   "; ============================================================================\r\n"
                   "; _sm5mod Local Overrides (diff vs sm5mod.ini, auto-saved atomically)\r\n"
                   "; ============================================================================\r\n");
    } else {
        sb_appendf(&sb,
                   "; ============================================================================\r\n"
                   "; _sm5mod Unified Configuration (auto-saved atomically)\r\n"
                   "; ============================================================================\r\n");
    }

    for (i = 0; i < n; i++) {
        const sm5_param_t *p = sm5_param_at(i);
        uint32_t k;
        int found = 0;
        if (!is_saveable_param(p))
            continue;
        for (k = 0; k < n_secs; k++) {
            if (_stricmp(seen_secs[k], p->section) == 0) { found = 1; break; }
        }
        if (!found && n_secs < SM5_ARRAY_LEN(seen_secs))
            seen_secs[n_secs++] = p->section;
    }

    for (i = 0; i < n_secs && !sb.oom; i++) {
        int sec_hdr_emitted = 0;
        for (j = 0; j < n && !sb.oom; j++) {
            const sm5_param_t *p = sm5_param_at(j);
            char val[320];
            if (!is_saveable_param(p) || _stricmp(p->section, seen_secs[i]) != 0)
                continue;
            if (!sm5_param_format_value(p, val, sizeof(val)))
                continue;

            if (diff_only && g_base_captured && j < SM5_MAX_PARAMS && g_base_valid[j]) {
                const char *base_val = g_base_pool + g_base_off[j];
                if (strcmp(val, base_val) == 0)
                    continue;
            }

            if (!sec_hdr_emitted) {
                sb_appendf(&sb, "\r\n[%s]\r\n", seen_secs[i]);
                sec_hdr_emitted = 1;
            }
            if (!diff_only && p->tooltip && p->tooltip[0])
                sb_appendf(&sb, "; %s\r\n", p->tooltip);
            sb_appendf(&sb, "%s=%s\r\n", p->key, val);
            keys_written++;
        }
    }

    if (sb.oom) {
        sb_free(&sb);
        SM5_LOGE("config", "Out of memory while formatting %s", ini_path);
        return 0;
    }

    ok = sm5_io_write_atomic(ini_path, sb.data, (uint32_t)sb.len);
    if (ok)
        SM5_LOGI("config", "Atomically saved %u bytes (%u keys, %s) to %s",
                 (unsigned)sb.len, keys_written, diff_only ? "diff" : "full", ini_path);
    else
        SM5_LOGE("config", "Failed to save %s", ini_path);

    sb_free(&sb);
    return ok;
}

int sm5_config_save_atomic(const char *ini_path)
{
    return save_ini_internal(ini_path, 0);
}

int sm5_config_save_diff_atomic(const char *local_ini_path)
{
    return save_ini_internal(local_ini_path, 1);
}

int sm5_config_save_current(void)
{
    if (g_has_local_ini && g_local_ini_path[0])
        return sm5_config_save_diff_atomic(g_local_ini_path);
    return sm5_config_save_atomic(g_main_ini_path);
}

void sm5_config_shutdown(int process_terminating)
{
    if (!process_terminating) {
        free(g_base_pool);
        g_base_pool = NULL;
        g_base_pool_len = 0u;
        g_base_captured = 0;
    }
}
