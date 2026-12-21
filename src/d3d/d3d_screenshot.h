/* ============================================================================
 * d3d_screenshot.h - Zero-Idle-Cost D3D9 BackBuffer Async BMP Screenshot (S1)
 * ============================================================================ */
#ifndef D3D_SCREENSHOT_H
#define D3D_SCREENSHOT_H

#include "sm5_core.h"

void d3d_screenshot_register_params(void);
int  d3d_screenshot_is_enabled(void);
int  d3d_screenshot_include_overlay(void);

/* Passive WndProc hotkey observer (F12 / PrintScreen). */
void d3d_screenshot_on_wndmsg(UINT msg, WPARAM wp, LPARAM lp);

/* Called on render thread from PresentFrame dispatcher when requested. */
void d3d_screenshot_capture(void *ksg_dev);

#endif /* D3D_SCREENSHOT_H */
