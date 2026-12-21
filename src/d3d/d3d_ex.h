/* ============================================================================
 * d3d_ex.h - Direct3D 9Ex + D3DSWAPEFFECT_FLIPEX + Managed->Default Layer
 *            and Unified PresentFrame Pre-Present Callback Slot
 * ============================================================================ */
#ifndef D3D_EX_H
#define D3D_EX_H

#include "sm5_core.h"

#define D3D_PRESENT_WORK_SHOT      (1L << 0)
#define D3D_PRESENT_WORK_ALT_ENTER (1L << 1)

/* Reserved overlay render callback (invoked on render thread inside PresentFrame
 * AFTER clean screenshot and BEFORE PresentEx so RTSS stays on top). */
typedef void (*d3d_overlay_present_cb_t)(void *id3d_dev, void *ksg_dev);

void d3d_ex_register_params(void);

/* Loader-lock-safe early install (E1/E2/E4 on already-unpacked EXE). */
int  d3d_ex_early_init(void);

/* Full install in boot_thread (E1-E4 + PresentFrame pre-present dispatcher). */
int  d3d_ex_install(int need_present_hook);

/* Request one-shot render-thread work before the next PresentEx. */
void d3d_ex_request_present_work(LONG bit);
int  d3d_ex_is_present_hooked(void);

/* Register/unregister Phase 7 in-game overlay menu render callback. */
void d3d_ex_set_overlay_cb(d3d_overlay_present_cb_t cb);

/* Notify on WM_DESTROY so FLIPEX skips dead-HWND PresentEx calls immediately. */
void  d3d_ex_on_window_destroy(HWND hWnd);

/* Returns the currently active IDirect3DDevice9* if already created, else NULL. */
void *d3d_ex_get_active_device(void);

/* Returns non-zero if D3D9Ex is enabled in config or already active. */
int   d3d_ex_is_enabled(void);

/* Lock-free count of emulated D3DPOOL_MANAGED 2D textures whose VRAM has not yet
 * been written or zero-initialized (0 during normal steady-state rendering). */
extern volatile LONG g_d3d_ex_mtex_uninit;

/* Lazy zero-init for an emulated D3DPOOL_MANAGED 2D texture bound to SetTexture()
 * before its first LockRect/UnlockRect (restores vanilla D3D9's zero-initialized
 * managed-texture contract without eager load-time overhead). */
void  d3d_ex_ensure_tex_initialized(void *dev, void *tex);

/* Shared serialization lock for IDirect3DDevice9 vtable VirtualProtect patching
 * (shared between d3d_ex.c slots 23..27 and d3d_hub.c slots 37..109 on the same 4KB page). */
void  d3d_ex_vtable_lock(void);
void  d3d_ex_vtable_unlock(void);

#endif /* D3D_EX_H */
