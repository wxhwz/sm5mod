/* ============================================================================
 * frame_loop.h - Single Main-Loop Dispatcher (CMainRoutine::RunFrameLoop)
 *
 * Owns the 4 core main-loop hook sites so perf_engine, fps_pacer, and future
 * overlay/telemetry modules coexist with zero dual-hook conflicts:
 *   1) TickByMode    (va_main_tick_call,        TW 0x0040CED0, 9B)
 *   2) DrawByMode    (va_main_draw_call,        TW 0x0040D220, 7B)
 *   3) Present+Audio (va_main_present_call,     TW 0x0040CF40, 5B)
 *   4) SetSubMode    (va_main_set_submode_call, TW 0x0040D229, 5B)
 * ============================================================================ */
#ifndef SM5_FRAME_LOOP_H
#define SM5_FRAME_LOOP_H

#include "sm5_core.h"

/* Optional tick driver (registered by fps_pacer): takes ownership of calling
 * frame_loop_invoke_native_tick(self) 0..N times per render frame. */
typedef void (*fl_tick_driver_fn)(void *main_routine);

typedef void (*fl_draw_cb_fn)(void *main_routine);
typedef void (*fl_present_before_cb_fn)(void *dx9_dev);
typedef void (*fl_present_after_cb_fn)(void *dx9_dev, int video_rebuilt, int present_ret);
typedef void (*fl_submode_cb_fn)(void *main_routine, int old_mode, int req_mode);

int  frame_loop_install(void);
void frame_loop_shutdown(void);
int  frame_loop_is_installed(void);

/* Calls native CMainRoutine::TickByMode(self) via vtable[4]. */
void frame_loop_invoke_native_tick(void *main_routine);

/* Register callbacks (called during module init; max 8 per hook point). */
void frame_loop_set_tick_driver(fl_tick_driver_fn driver);
int  frame_loop_add_before_draw(fl_draw_cb_fn cb);
int  frame_loop_add_after_draw(fl_draw_cb_fn cb);
int  frame_loop_add_before_present(fl_present_before_cb_fn cb);
int  frame_loop_add_after_present(fl_present_after_cb_fn cb);
int  frame_loop_add_before_submode(fl_submode_cb_fn cb);
int  frame_loop_add_after_submode(fl_submode_cb_fn cb);

#endif /* SM5_FRAME_LOOP_H */
