/* ============================================================================
 * ui_game_gfx_lock.h - Lock Vanilla In-Game Graphics & Texture Filter Options
 *
 * Enforces optimal built-in PC graphics settings in GSG_KsgTableSet[56..65]:
 *   - Quality Preset: Custom (3)     - Character Display: Max (0)
 *   - View Distance:  Farthest (0)   - LOD:               High (0)
 *   - Texture:        High (0)       - Dynamic Shadows:   ON (0)
 *   - Bloom:          ON (0)         - Shader:            High (0)
 *   - Texture Filter: High (0)       - Vanilla AA:        OFF (1)
 *
 * Zero gameplay per-frame overhead: hooks fire only at boot device init,
 * save.dat load, and while browsing Display / Graphics Options menus.
 * ============================================================================ */
#ifndef SM5_UI_GAME_GFX_LOCK_H
#define SM5_UI_GAME_GFX_LOCK_H

void ui_game_gfx_lock_register_params(void);

/* Pre-WinMain lightweight hooks (RG_App_InitDeviceConfig & RG_Save_Read).
 * Loader-lock safe; returns number of hooks installed. */
int  ui_game_gfx_lock_early_init(void);

/* Post-boot options-menu hooks (Display AA/Filter, Graphics row lock/reset).
 * Returns 1 if at least one hook is active, 0 otherwise. */
int  ui_game_gfx_lock_install(void);

#endif /* SM5_UI_GAME_GFX_LOCK_H */
