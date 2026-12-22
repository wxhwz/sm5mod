/* ============================================================================
 * ui_resolution.h - Unbound Resolution List, Zero-Flash Options Commit & Cfg
 * ============================================================================ */
#ifndef UI_RESOLUTION_H
#define UI_RESOLUTION_H

#include "sm5_core.h"

void ui_res_register_params(void);
int  ui_res_install(void);

/* Current applied backbuffer size & windowed persistence sync. */
void ui_res_get_applied_size(int *out_w, int *out_h);
void ui_res_sync_windowed_setting(int windowed);
int  ui_res_is_ready(void);

#endif /* UI_RESOLUTION_H */
