/* ============================================================================
 * sm5_param.h - Unified Declarative Parameter Registry (INI / Env / Overlay / CE)
 *
 * One definition per parameter drives:
 *   1) config/sm5mod.ini loading and atomic save-back
 *   2) Legacy SM5* environment variable override compatibility
 *   3) In-Game Overlay Mod Menu auto-generated tabs & controls
 *   4) Unified CE-discoverable SM5MOD_PARAM_TBL export
 * ============================================================================ */
#ifndef SM5_PARAM_H
#define SM5_PARAM_H

#include "sm5_core.h"

#define SM5_MAX_PARAMS 1024u

typedef enum sm5_param_type_e {
    SM5_PARAM_BOOL = 0,     /* int (0 or 1) */
    SM5_PARAM_INT,          /* int */
    SM5_PARAM_FLOAT,        /* float */
    SM5_PARAM_ENUM,         /* int (0..enum_count-1) */
    SM5_PARAM_COLOR3,       /* float[3] RGB */
    SM5_PARAM_STRING,       /* char[str_cap] */
    SM5_PARAM_HOTKEY,       /* uint32_t packed (mods<<16 | vk) */
    SM5_PARAM_ACTION,       /* button: invokes on_change(p) */
    SM5_PARAM_TABLE         /* structured table view (e.g. 35-stage profile) */
} sm5_param_type_t;

typedef enum sm5_param_apply_e {
    SM5_APPLY_LIVE         = 0, /* Takes effect next frame */
    SM5_APPLY_STAGE_RELOAD = 1, /* Takes effect next battle/stage load */
    SM5_APPLY_RESTART      = 2  /* Boot-time binary patch; save INI & restart */
} sm5_param_apply_t;

#define SM5_PF_NONE          0u
#define SM5_PF_READONLY      (1u << 0) /* Live telemetry readout */
#define SM5_PF_ADVANCED      (1u << 1) /* Hidden under Advanced toggle in menu */
#define SM5_PF_HIDDEN        (1u << 2) /* Internal / CLI-only */
#define SM5_PF_NO_SAVE       (1u << 3) /* Do not persist to sm5mod.ini */
#define SM5_PF_EXPERIMENTAL  (1u << 4) /* Experimental / WIP feature (may reduce performance) */
#define SM5_PF_NO_BULK_RESET (1u << 5) /* Preserved during One-Click Restore Defaults (paths/overrides) */

struct sm5_param_s;
typedef void (*sm5_param_change_fn)(const struct sm5_param_s *p);

typedef struct sm5_param_s {
    const char         *section;        /* INI section & Menu tab, e.g. "General", "Shadow" */
    const char         *key;            /* INI key, e.g. "NearCascadeSize" */
    const char         *env_alias;      /* Optional legacy env override, e.g. "SM5GFX_B89NEARSIZE" */
    const char         *label;          /* Human-readable menu label */
    const char         *tooltip;        /* Short help text */
    sm5_param_type_t    type;
    sm5_param_apply_t   apply;
    uint32_t            flags;
    void               *value_ptr;      /* Runtime storage pointer */
    uint32_t            str_cap;        /* Buffer capacity for STRING (or row count for TABLE) */
    double              def_val;        /* Default numeric value */
    double              min_val;
    double              max_val;
    double              step;
    const char         *def_str;        /* Default string value (STRING or "r,g,b" for COLOR3) */
    const char *const  *enum_names;     /* Labels for ENUM */
    int                 enum_count;
    const char         *depends_on;     /* Optional "Section.Key" prerequisite */
    const char         *conflicts_with; /* Optional "Section.Key" mutual exclusion */
    sm5_param_change_fn on_change;      /* Optional callback on runtime/menu edit */
    const int          *enum_values;    /* Optional explicit int values for ENUM (NULL = 0..enum_count-1) */
} sm5_param_t;

/* Exported CE & Overlay discovery header */
typedef struct sm5_param_export_s {
    char               magic[16];       /* "SM5MOD_PARAM_V1\0" */
    uint32_t           version;         /* 1 */
    uint32_t           count;
    const sm5_param_t *entries;         /* Points to g_params[] */
    uint32_t           dirty_gen;       /* Bumped whenever any param changes at runtime */
} sm5_param_export_t;

void               sm5_param_init(void);
int                sm5_param_register(const sm5_param_t *param);
int                sm5_param_register_list(const sm5_param_t *list, size_t count);
uint32_t           sm5_param_count(void);
const sm5_param_t *sm5_param_at(uint32_t index);
const sm5_param_t *sm5_param_find(const char *section, const char *key);
uint32_t           sm5_param_index(const sm5_param_t *p); /* (uint32_t)-1 if not in registry */

/* Applies default values to all registered parameters. */
void sm5_param_reset_defaults(void);

/* Resets a single parameter to its default value. Returns 1 on success. */
int  sm5_param_reset_one(const sm5_param_t *p, int invoke_cb);

/* Returns 1 if parameter currently holds its default value, 0 otherwise. */
int  sm5_param_is_default(const sm5_param_t *p);

/* Evaluates multi-hop (up to 8 hops, cycle-safe) depends_on chain.
 * Returns 1 if all prerequisites are active (non-zero/non-empty), 0 if locked. */
int  sm5_param_is_dep_satisfied(const sm5_param_t *p);

/* Checks conflicts_with prerequisite. Returns 1 if conflicting param is currently active
 * (and stores it in *out_other if non-NULL), 0 otherwise. */
int  sm5_param_is_conflicting(const sm5_param_t *p, const sm5_param_t **out_other);

/* Type-safe runtime setters (clamp to bounds where applicable; hotkey is never min/max clamped).
 * Returns 1 if updated. */
int  sm5_param_set_bool(const sm5_param_t *p, int val, int invoke_cb);
int  sm5_param_set_int(const sm5_param_t *p, int val, int invoke_cb);
int  sm5_param_set_float(const sm5_param_t *p, float val, int invoke_cb);
int  sm5_param_set_color3(const sm5_param_t *p, const float rgb[3], int invoke_cb);
int  sm5_param_set_string(const sm5_param_t *p, const char *str, int invoke_cb);
int  sm5_param_set_hotkey(const sm5_param_t *p, uint32_t packed_key, int invoke_cb);

/* Parse text value (from INI or env) into parameter storage, clamped to range.
 * Returns 1 if parsed successfully. */
int sm5_param_set_from_string(const sm5_param_t *p, const char *text, int invoke_cb);

/* Format current parameter value to text (for INI save & overlay display).
 * Uses %.9g for FLOAT/COLOR3 for lossless 32-bit float round-trip. */
int sm5_param_format_value(const sm5_param_t *p, char *buf, size_t buf_cap);

/* Map between ENUM option index (0..enum_count-1) and stored integer value.
 * When p->enum_values is NULL, option index equals stored value (0..enum_count-1). */
int sm5_param_enum_value(const sm5_param_t *p, int idx);
int sm5_param_enum_index(const sm5_param_t *p, int val);

#endif /* SM5_PARAM_H */
