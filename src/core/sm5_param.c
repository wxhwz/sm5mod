/* ============================================================================
 * sm5_param.c - Unified Parameter Registry & Exported Discovery Block
 * ============================================================================ */
#include "sm5_param.h"
#include "sm5_log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>

static sm5_param_t g_params[SM5_MAX_PARAMS];

__declspec(dllexport) sm5_param_export_t SM5MOD_PARAM_TBL = {
    { 'S','M','5','M','O','D','_','P','A','R','A','M','_','V','1','\0' },
    1u,
    0u,
    g_params,
    0u
};

static int str_ieq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static void get_color3_default(const sm5_param_t *p, float out[3])
{
    out[0] = (float)p->def_val;
    out[1] = (float)p->def_val;
    out[2] = (float)p->def_val;
    if (p->def_str && p->def_str[0]) {
        float c[3];
        if (sscanf(p->def_str, "%f,%f,%f", &c[0], &c[1], &c[2]) == 3) {
            out[0] = c[0];
            out[1] = c[1];
            out[2] = c[2];
        }
    }
}

static void apply_one_default(const sm5_param_t *p)
{
    if (!p || !p->value_ptr)
        return;

    switch (p->type) {
    case SM5_PARAM_BOOL:
        *(int *)p->value_ptr = (p->def_val != 0.0) ? 1 : 0;
        break;
    case SM5_PARAM_INT:
    case SM5_PARAM_ENUM:
        *(int *)p->value_ptr = (int)p->def_val;
        break;
    case SM5_PARAM_FLOAT:
        *(float *)p->value_ptr = (float)p->def_val;
        break;
    case SM5_PARAM_COLOR3: {
        float c[3];
        get_color3_default(p, c);
        memcpy(p->value_ptr, c, sizeof(c));
        break;
    }
    case SM5_PARAM_HOTKEY:
        *(uint32_t *)p->value_ptr = (uint32_t)p->def_val;
        break;
    case SM5_PARAM_STRING:
        if (p->str_cap > 0u) {
            lstrcpynA((char *)p->value_ptr, p->def_str ? p->def_str : "", (int)p->str_cap);
        }
        break;
    case SM5_PARAM_ACTION:
    case SM5_PARAM_TABLE:
    default:
        break;
    }
}

static const sm5_param_t *find_by_ref(const char *sec_dot_key)
{
    const char *dot;
    char sec[64];
    size_t slen;

    if (!sec_dot_key || !sec_dot_key[0])
        return NULL;
    dot = strchr(sec_dot_key, '.');
    if (!dot || dot == sec_dot_key || !dot[1])
        return NULL;
    slen = (size_t)(dot - sec_dot_key);
    if (slen >= sizeof(sec))
        slen = sizeof(sec) - 1u;
    memcpy(sec, sec_dot_key, slen);
    sec[slen] = '\0';
    return sm5_param_find(sec, dot + 1);
}

static int param_is_truthy(const sm5_param_t *p)
{
    if (!p || !p->value_ptr)
        return 0;
    switch (p->type) {
    case SM5_PARAM_BOOL:
    case SM5_PARAM_INT:
    case SM5_PARAM_ENUM:
        return (*(const int *)p->value_ptr != 0) ? 1 : 0;
    case SM5_PARAM_FLOAT:
        return (*(const float *)p->value_ptr != 0.0f) ? 1 : 0;
    case SM5_PARAM_HOTKEY:
        return ((*(const uint32_t *)p->value_ptr & 0xFFFFu) != 0u) ? 1 : 0;
    case SM5_PARAM_STRING:
        return (((const char *)p->value_ptr)[0] != '\0') ? 1 : 0;
    default:
        return 1;
    }
}

void sm5_param_init(void)
{
    SM5MOD_PARAM_TBL.count     = 0u;
    SM5MOD_PARAM_TBL.entries   = g_params;
    SM5MOD_PARAM_TBL.dirty_gen = 0u;
}

int sm5_param_register(const sm5_param_t *param)
{
    if (!param || !param->section || !param->key)
        return 0;
    if (SM5MOD_PARAM_TBL.count >= SM5_MAX_PARAMS) {
        SM5_LOGE("param", "Registry full (%u), cannot register %s.%s",
                 SM5_MAX_PARAMS, param->section, param->key);
        return 0;
    }
    if (sm5_param_find(param->section, param->key) != NULL) {
        SM5_LOGW("param", "Duplicate registration ignored: %s.%s",
                 param->section, param->key);
        return 0;
    }
    g_params[SM5MOD_PARAM_TBL.count] = *param;
    apply_one_default(&g_params[SM5MOD_PARAM_TBL.count]);
    SM5MOD_PARAM_TBL.count++;
    return 1;
}

int sm5_param_register_list(const sm5_param_t *list, size_t count)
{
    size_t i;
    int ok = 0;
    if (!list) return 0;
    for (i = 0; i < count; i++)
        ok += sm5_param_register(&list[i]);
    return ok;
}

uint32_t sm5_param_count(void)
{
    return SM5MOD_PARAM_TBL.count;
}

const sm5_param_t *sm5_param_at(uint32_t index)
{
    if (index >= SM5MOD_PARAM_TBL.count)
        return NULL;
    return &g_params[index];
}

const sm5_param_t *sm5_param_find(const char *section, const char *key)
{
    uint32_t i;
    for (i = 0; i < SM5MOD_PARAM_TBL.count; i++) {
        if (str_ieq(g_params[i].section, section) && str_ieq(g_params[i].key, key))
            return &g_params[i];
    }
    return NULL;
}

uint32_t sm5_param_index(const sm5_param_t *p)
{
    if (!p || p < g_params || p >= g_params + SM5MOD_PARAM_TBL.count)
        return (uint32_t)-1;
    return (uint32_t)(p - g_params);
}

void sm5_param_reset_defaults(void)
{
    uint32_t i;
    for (i = 0; i < SM5MOD_PARAM_TBL.count; i++)
        apply_one_default(&g_params[i]);
    SM5MOD_PARAM_TBL.dirty_gen++;
}

int sm5_param_reset_one(const sm5_param_t *p, int invoke_cb)
{
    if (!p || !p->value_ptr)
        return 0;
    if ((p->flags & SM5_PF_READONLY) ||
        p->type == SM5_PARAM_ACTION || p->type == SM5_PARAM_TABLE)
        return 0;

    apply_one_default(p);
    SM5MOD_PARAM_TBL.dirty_gen++;
    if (invoke_cb && p->on_change)
        p->on_change(p);
    return 1;
}

int sm5_param_is_default(const sm5_param_t *p)
{
    if (!p || !p->value_ptr)
        return 1;

    switch (p->type) {
    case SM5_PARAM_BOOL:
        return ((*(const int *)p->value_ptr != 0) == (p->def_val != 0.0)) ? 1 : 0;
    case SM5_PARAM_INT:
    case SM5_PARAM_ENUM:
        return (*(const int *)p->value_ptr == (int)p->def_val) ? 1 : 0;
    case SM5_PARAM_FLOAT:
        return (fabsf(*(const float *)p->value_ptr - (float)p->def_val) <= 1e-6f) ? 1 : 0;
    case SM5_PARAM_COLOR3: {
        const float *cur = (const float *)p->value_ptr;
        float def[3];
        get_color3_default(p, def);
        return (fabsf(cur[0] - def[0]) <= 1e-6f &&
                fabsf(cur[1] - def[1]) <= 1e-6f &&
                fabsf(cur[2] - def[2]) <= 1e-6f) ? 1 : 0;
    }
    case SM5_PARAM_HOTKEY:
        return (*(const uint32_t *)p->value_ptr == (uint32_t)p->def_val) ? 1 : 0;
    case SM5_PARAM_STRING:
        return (strcmp((const char *)p->value_ptr, p->def_str ? p->def_str : "") == 0) ? 1 : 0;
    case SM5_PARAM_ACTION:
    case SM5_PARAM_TABLE:
    default:
        return 1;
    }
}

int sm5_param_is_dep_satisfied(const sm5_param_t *p)
{
    const sm5_param_t *visited[9];
    uint32_t depth = 0u;
    const sm5_param_t *cur = p;

    if (!p)
        return 1;
    visited[depth++] = p;

    while (cur && cur->depends_on && cur->depends_on[0] && depth < 9u) {
        const sm5_param_t *dep = find_by_ref(cur->depends_on);
        uint32_t i;
        if (!dep)
            return 1;
        for (i = 0u; i < depth; i++) {
            if (visited[i] == dep)
                return 1; /* Cycle guard */
        }
        if (!param_is_truthy(dep))
            return 0;
        visited[depth++] = dep;
        cur = dep;
    }
    return 1;
}

int sm5_param_is_conflicting(const sm5_param_t *p, const sm5_param_t **out_other)
{
    const sm5_param_t *other;
    if (out_other)
        *out_other = NULL;
    if (!p || !p->conflicts_with || !p->conflicts_with[0])
        return 0;
    other = find_by_ref(p->conflicts_with);
    if (!other)
        return 0;
    if (param_is_truthy(other)) {
        if (out_other)
            *out_other = other;
        return 1;
    }
    return 0;
}

int sm5_param_set_bool(const sm5_param_t *p, int val, int invoke_cb)
{
    if (!p || !p->value_ptr || (p->flags & SM5_PF_READONLY) || p->type != SM5_PARAM_BOOL)
        return 0;
    *(int *)p->value_ptr = val ? 1 : 0;
    SM5MOD_PARAM_TBL.dirty_gen++;
    if (invoke_cb && p->on_change)
        p->on_change(p);
    return 1;
}

int sm5_param_enum_value(const sm5_param_t *p, int idx)
{
    if (!p || p->enum_count <= 0)
        return idx;
    if (idx < 0) idx = 0;
    if (idx >= p->enum_count) idx = p->enum_count - 1;
    return p->enum_values ? p->enum_values[idx] : idx;
}

int sm5_param_enum_index(const sm5_param_t *p, int val)
{
    int i, best_idx = 0;
    unsigned int best_dist = (unsigned int)-1;

    if (!p || p->enum_count <= 0)
        return 0;
    if (!p->enum_values) {
        if (val < 0) return 0;
        if (val >= p->enum_count) return p->enum_count - 1;
        return val;
    }
    for (i = 0; i < p->enum_count; i++) {
        int ev = p->enum_values[i];
        unsigned int dist;
        if (ev == val)
            return i;
        dist = (val > ev) ? ((unsigned int)val - (unsigned int)ev)
                          : ((unsigned int)ev  - (unsigned int)val);
        /* Break ties toward higher index (and higher value when enum_values is ascending) */
        if (dist <= best_dist) {
            best_dist = dist;
            best_idx  = i;
        }
    }
    return best_idx;
}

int sm5_param_set_int(const sm5_param_t *p, int val, int invoke_cb)
{
    if (!p || !p->value_ptr || (p->flags & SM5_PF_READONLY))
        return 0;
    if (p->type == SM5_PARAM_ENUM) {
        if (p->enum_values && p->enum_count > 0) {
            int idx = sm5_param_enum_index(p, val);
            *(int *)p->value_ptr = p->enum_values[idx];
        } else {
            if (val < 0) val = 0;
            if (p->enum_count > 0 && val >= p->enum_count) val = p->enum_count - 1;
            *(int *)p->value_ptr = val;
        }
    } else if (p->type == SM5_PARAM_INT) {
        if (p->max_val > p->min_val) {
            if ((double)val < p->min_val) val = (int)p->min_val;
            if ((double)val > p->max_val) val = (int)p->max_val;
        }
        *(int *)p->value_ptr = val;
    } else {
        return 0;
    }
    SM5MOD_PARAM_TBL.dirty_gen++;
    if (invoke_cb && p->on_change)
        p->on_change(p);
    return 1;
}

int sm5_param_set_float(const sm5_param_t *p, float val, int invoke_cb)
{
    double v;
    if (!p || !p->value_ptr || (p->flags & SM5_PF_READONLY) || p->type != SM5_PARAM_FLOAT)
        return 0;
    if (isnan(val) || isinf(val))
        return 0;
    v = (double)val;
    if (p->max_val > p->min_val) {
        if (v < p->min_val) v = p->min_val;
        if (v > p->max_val) v = p->max_val;
    }
    *(float *)p->value_ptr = (float)v;
    SM5MOD_PARAM_TBL.dirty_gen++;
    if (invoke_cb && p->on_change)
        p->on_change(p);
    return 1;
}

int sm5_param_set_color3(const sm5_param_t *p, const float rgb[3], int invoke_cb)
{
    float c[3];
    int i;
    if (!p || !p->value_ptr || !rgb || (p->flags & SM5_PF_READONLY) || p->type != SM5_PARAM_COLOR3)
        return 0;
    for (i = 0; i < 3; i++) {
        if (isnan(rgb[i]) || isinf(rgb[i]))
            return 0;
        c[i] = rgb[i];
        if (p->max_val > p->min_val) {
            if ((double)c[i] < p->min_val) c[i] = (float)p->min_val;
            if ((double)c[i] > p->max_val) c[i] = (float)p->max_val;
        }
    }
    memcpy(p->value_ptr, c, sizeof(c));
    SM5MOD_PARAM_TBL.dirty_gen++;
    if (invoke_cb && p->on_change)
        p->on_change(p);
    return 1;
}

int sm5_param_set_string(const sm5_param_t *p, const char *str, int invoke_cb)
{
    if (!p || !p->value_ptr || !str || p->str_cap == 0u ||
        (p->flags & SM5_PF_READONLY) || p->type != SM5_PARAM_STRING)
        return 0;
    lstrcpynA((char *)p->value_ptr, str, (int)p->str_cap);
    SM5MOD_PARAM_TBL.dirty_gen++;
    if (invoke_cb && p->on_change)
        p->on_change(p);
    return 1;
}

int sm5_param_set_hotkey(const sm5_param_t *p, uint32_t packed_key, int invoke_cb)
{
    if (!p || !p->value_ptr || (p->flags & SM5_PF_READONLY) || p->type != SM5_PARAM_HOTKEY)
        return 0;
    *(uint32_t *)p->value_ptr = packed_key;
    SM5MOD_PARAM_TBL.dirty_gen++;
    if (invoke_cb && p->on_change)
        p->on_change(p);
    return 1;
}

int sm5_param_set_from_string(const sm5_param_t *p, const char *text, int invoke_cb)
{
    char *endp = NULL;
    if (!p || !text || !p->value_ptr)
        return 0;
    if (p->flags & SM5_PF_READONLY)
        return 0;

    switch (p->type) {
    case SM5_PARAM_BOOL: {
        int v = 0;
        if (str_ieq(text, "true") || str_ieq(text, "on") || str_ieq(text, "yes"))
            v = 1;
        else if (str_ieq(text, "false") || str_ieq(text, "off") || str_ieq(text, "no"))
            v = 0;
        else {
            long n = strtol(text, &endp, 0);
            if (endp == text) return 0;
            v = (n != 0) ? 1 : 0;
        }
        *(int *)p->value_ptr = v;
        break;
    }
    case SM5_PARAM_INT: {
        long n = strtol(text, &endp, 0);
        if (endp == text) return 0;
        if (p->max_val > p->min_val) {
            if ((double)n < p->min_val) n = (long)p->min_val;
            if ((double)n > p->max_val) n = (long)p->max_val;
        }
        *(int *)p->value_ptr = (int)n;
        break;
    }
    case SM5_PARAM_ENUM: {
        int i, matched = 0;
        for (i = 0; i < p->enum_count && p->enum_names; i++) {
            if (str_ieq(text, p->enum_names[i])) {
                *(int *)p->value_ptr = sm5_param_enum_value(p, i);
                matched = 1;
                break;
            }
        }
        if (!matched) {
            long n = strtol(text, &endp, 0);
            if (endp == text) return 0;
            if (p->enum_values && p->enum_count > 0) {
                int idx = sm5_param_enum_index(p, (int)n);
                *(int *)p->value_ptr = p->enum_values[idx];
            } else {
                if (n < 0) n = 0;
                if (p->enum_count > 0 && n >= p->enum_count) n = p->enum_count - 1;
                *(int *)p->value_ptr = (int)n;
            }
        }
        break;
    }
    case SM5_PARAM_FLOAT: {
        double v = strtod(text, &endp);
        if (endp == text || isnan(v) || isinf(v)) return 0;
        if (p->max_val > p->min_val) {
            if (v < p->min_val) v = p->min_val;
            if (v > p->max_val) v = p->max_val;
        }
        *(float *)p->value_ptr = (float)v;
        break;
    }
    case SM5_PARAM_COLOR3: {
        float c[3];
        int i;
        if (sscanf(text, "%f,%f,%f", &c[0], &c[1], &c[2]) != 3)
            return 0;
        for (i = 0; i < 3; i++) {
            double v = (double)c[i];
            if (isnan(v) || isinf(v))
                return 0;
            if (p->max_val > p->min_val) {
                if (v < p->min_val) v = p->min_val;
                if (v > p->max_val) v = p->max_val;
            }
            c[i] = (float)v;
        }
        memcpy(p->value_ptr, c, sizeof(c));
        break;
    }
    case SM5_PARAM_STRING:
        if (p->str_cap == 0u) return 0;
        lstrcpynA((char *)p->value_ptr, text, (int)p->str_cap);
        break;
    case SM5_PARAM_HOTKEY: {
        unsigned long n = strtoul(text, &endp, 0);
        if (endp == text) return 0;
        *(uint32_t *)p->value_ptr = (uint32_t)n;
        break;
    }
    case SM5_PARAM_ACTION:
    case SM5_PARAM_TABLE:
    default:
        return 0;
    }

    SM5MOD_PARAM_TBL.dirty_gen++;
    if (invoke_cb && p->on_change)
        p->on_change(p);
    return 1;
}

int sm5_param_format_value(const sm5_param_t *p, char *buf, size_t buf_cap)
{
    if (!p || !p->value_ptr || !buf || buf_cap < 2u)
        return 0;

    switch (p->type) {
    case SM5_PARAM_BOOL:
        _snprintf(buf, buf_cap, "%d", *(const int *)p->value_ptr ? 1 : 0);
        break;
    case SM5_PARAM_INT:
        _snprintf(buf, buf_cap, "%d", *(const int *)p->value_ptr);
        break;
    case SM5_PARAM_ENUM: {
        int v = *(const int *)p->value_ptr;
        if (p->enum_values) {
            _snprintf(buf, buf_cap, "%d", v);
        } else if (p->enum_names && v >= 0 && v < p->enum_count) {
            _snprintf(buf, buf_cap, "%s", p->enum_names[v]);
        } else {
            _snprintf(buf, buf_cap, "%d", v);
        }
        break;
    }
    case SM5_PARAM_FLOAT:
        _snprintf(buf, buf_cap, "%.9g", (double)*(const float *)p->value_ptr);
        break;
    case SM5_PARAM_COLOR3: {
        const float *c = (const float *)p->value_ptr;
        _snprintf(buf, buf_cap, "%.9g,%.9g,%.9g", (double)c[0], (double)c[1], (double)c[2]);
        break;
    }
    case SM5_PARAM_STRING:
        lstrcpynA(buf, (const char *)p->value_ptr, (int)buf_cap);
        break;
    case SM5_PARAM_HOTKEY:
        _snprintf(buf, buf_cap, "0x%08X", *(const uint32_t *)p->value_ptr);
        break;
    default:
        buf[0] = '\0';
        return 0;
    }
    buf[buf_cap - 1u] = '\0';
    return 1;
}
