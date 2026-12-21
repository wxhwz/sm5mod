/* ============================================================================
 * perf_engine.h - General Vanilla CPU / D3D9 Performance Optimizations
 *
 * Independent of fps_pacer (works at 60fps even when Modules.FPS = 0):
 *   1) Affinity unlock (bypass SetThreadAffinityMask(GetCurrentThread(), 1))
 *   2) Dynamic VB/IB Lock D3DLOCK_NOOVERWRITE ring + Effect VB D3DLOCK_DISCARD
 *   3) Optional VSync override (0=vanilla, 1=force off, 2=force on)
 *   4) Battle-scoped D3D9 CBaseDevice::m_bMultithreaded lockless fast-path
 *   5) SSE2 kernels: Matrix4_Multiply, Matrix4_Transpose,
 *      CLSPShadowMapper::AppendClippedCasterPoints & ProjectPointsToBounds
 *   6) 6-site ID3DXConstantTable direct D3D9 SetVSCF/SetPSCF bypass cache
 *   7) B72: RG_ksg2_CDX9TexContext_ApplyFilterMode_R189 hoist + per-Present memo
 * ============================================================================ */
#ifndef SM5_PERF_ENGINE_H
#define SM5_PERF_ENGINE_H

#include "sm5_core.h"

void perf_engine_register_params(void);
int  perf_engine_install(void);
int  perf_engine_install_filter_dedup(void);
void perf_engine_shutdown(int proc_term);

/* Clear D3DX constant-table lookup cache (called on DeviceLost / mode change). */
void perf_d3dx_cache_clear(void);

#endif /* SM5_PERF_ENGINE_H */
