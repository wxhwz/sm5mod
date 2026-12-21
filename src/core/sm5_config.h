/* ============================================================================
 * sm5_config.h - INI Configuration Loader, Env Overrides & Atomic Diff Saver
 * ============================================================================ */
#ifndef SM5_CONFIG_H
#define SM5_CONFIG_H

#include "sm5_core.h"

struct sm5_param_s;

/* Loads key=value pairs from an INI file into registered sm5_param entries.
 * If `invoke_cb != 0`, triggers each parameter's on_change callback (used by presets).
 * Returns number of parameters applied, or -1 if file could not be opened. */
int sm5_config_load_ini_ex(const char *ini_path, int invoke_cb);
int sm5_config_load_ini(const char *ini_path);

/* Captures an in-memory baseline snapshot of all saveable parameter values
 * right after loading sm5mod.ini and before loading sm5mod.local.ini. */
void sm5_config_capture_base_snapshot(void);

/* Records main & local INI paths and whether sm5mod.local.ini was present at boot. */
void sm5_config_set_paths(const char *main_ini, const char *local_ini, int has_local_ini);
int  sm5_config_has_local_ini(void);
const char *sm5_config_get_save_target(void);

/* Applies environment variable overrides for all parameters with env_alias != NULL
 * and records which parameters were overridden by environment variables.
 * Returns number of parameters overridden. */
int      sm5_config_apply_env_overrides(void);
int      sm5_config_is_env_overridden(const struct sm5_param_s *p);
uint32_t sm5_config_env_override_count(void);

/* Saves all non-READONLY, non-NO_SAVE registered parameters to `ini_path`
 * atomically via dynamic buffer + MoveFileExA(MOVEFILE_REPLACE_EXISTING). */
int sm5_config_save_atomic(const char *ini_path);

/* Diff-mode atomic save: writes only parameters whose current formatted value
 * differs from the captured sm5mod.ini baseline snapshot (for sm5mod.local.ini). */
int sm5_config_save_diff_atomic(const char *local_ini_path);

/* Saves to sm5mod.local.ini (Diff mode) when local overrides are active,
 * or full atomic save to sm5mod.ini otherwise. */
int sm5_config_save_current(void);

/* Releases internal baseline snapshot heap memory on clean unload. */
void sm5_config_shutdown(int process_terminating);

#endif /* SM5_CONFIG_H */
