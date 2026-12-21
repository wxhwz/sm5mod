/* ============================================================================
 * fps_pacer.h - High-FPS Decoupled 60Hz Sim + 120/144/240Hz Interpolation
 *
 * Migrated & modularized from _gfxmod/b94_fps.c (retiring sm5fpsmod.dll):
 *   - fps_pacer.c       : 60Hz accumulator, smooth clock, QPC pacer, JIT input
 *   - fps_interp_cam.c  : 1P/2P camera lerp, 120Hz HUD projection, frustum pad
 *   - fps_interp_unit.c : SSE2 bone/skin matrix & CClothObject vertex lerp
 *   - fps_interp_fx.c   : Env time, PostFX, BattleHeap FX, ribbons, weather, stage dyn
 *   - fps_shadow_rate.c : Split Near every-frame + Far 60/30Hz shadow decoupling
 * ============================================================================ */
#ifndef SM5_FPS_PACER_H
#define SM5_FPS_PACER_H

#include "sm5_core.h"

void fps_pacer_register_params(void);
int  fps_pacer_install(void);
void fps_pacer_shutdown(int process_terminating);

#endif /* SM5_FPS_PACER_H */
