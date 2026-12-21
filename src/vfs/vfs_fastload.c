/* ============================================================================
 * vfs_fastload.c - Direct LINKDATA OVERLAPPED IO, Inline LZP2 & AsyncIO Pump
 *
 * Eliminates four compounding bottlenecks in SM5's stock LINKDATA loader:
 *   F1: 1 ms timer resolution (lazy winmm.dll) + Win11 throttle opt-out
 *   F2: Direct lock-free OVERLAPPED ReadFile + inline LZP2 decoder registered
 *       as Stage 2 on unified vfs_dispatch (R_LinkData_LoadEntry_S191)
 *   F3: Defense-in-depth Sleep(1)/Sleep(50) -> Sleep(0) in LoadEntry & Pump
 *   F4: Main-thread RG_AsyncIO_MainThreadHandshake_R282 pump inside
 *       RG_FrameTick_Update_R14's Sleep wait loop (eliminates ~190x 16.7ms stalls)
 * ============================================================================ */
#include "vfs_fastload.h"
#include "vfs_dispatch.h"
#include "sm5_core.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"
#include "sm5_va.h"
#include "sm5_offsets.h"
#include "sm5_exe_detect.h"
#include "sm5_io.h"
#include <string.h>

#define LZP2_MAGIC_U32      0x32505A4Cu /* "LZP2" */

/* Win11 ProcessPowerThrottling constants (resolved dynamically) */
#ifndef ProcessPowerThrottling
#define ProcessPowerThrottling 4
#endif
#define SM5_PPT_CURRENT_VERSION         1u
#define SM5_PPT_IGNORE_TIMER_RESOLUTION 0x00000004u

typedef struct sm5_ppt_state_s {
    ULONG Version;
    ULONG ControlMask;
    ULONG StateMask;
} sm5_ppt_state_t;

typedef BOOL     (WINAPI *pfn_set_proc_info_t)(HANDLE, int, LPVOID, DWORD);
typedef UINT     (WINAPI *pfn_time_period_t)(UINT);

static const uint8_t k_exp_sleep_load_1[2]  = { 0x6A, 0x01 };
static const uint8_t k_exp_sleep_load_50[2] = { 0x6A, 0x32 };
static const uint8_t k_exp_sleep_pump_1[2]  = { 0x6A, 0x01 };

/* ---- Parameters ---- */
static struct {
    int enable;
    int timer_1ms;
    int direct_io;
    int no_sleep;
    int sync_pump;
} g_fl_cfg = { 1, 1, 1, 1, 1 };

static const sm5_param_t k_fl_params[] = {
    { "FastLoad", "Enable",    "SM5RES_FASTLOAD",         "Enable FastLoad",
      "Master switch for direct LINKDATA IO, inline LZP2 & AsyncIO sync pump",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_fl_cfg.enable,    0, 1, 0, 1, 1, NULL, NULL, 0, NULL, NULL, NULL },
    { "FastLoad", "Timer1ms",  "SM5RES_FASTLOAD_TIMER",   "1ms Timer Resolution",
      "Set 1ms system timer and disable Win11 timer throttling",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_fl_cfg.timer_1ms, 0, 1, 0, 1, 1, NULL, NULL, 0, "FastLoad.Enable", NULL, NULL },
    { "FastLoad", "DirectIO",  "SM5RES_FASTLOAD_IO",      "Direct Overlapped IO",
      "Bypass stock 3-thread file queue with lock-free OVERLAPPED ReadFile + LZP2",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE,    SM5_PF_NONE, &g_fl_cfg.direct_io, 0, 1, 0, 1, 1, NULL, NULL, 0, "FastLoad.Enable", NULL, NULL },
    { "FastLoad", "NoSleep",   "SM5RES_FASTLOAD_NOSLEEP", "Zero Loader Sleep",
      "Patch Sleep(1)/Sleep(50) in LoadEntry & PumpWhileLoading to Sleep(0)",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_fl_cfg.no_sleep,  0, 1, 0, 1, 1, NULL, NULL, 0, "FastLoad.Enable", NULL, NULL },
    { "FastLoad", "SyncPump",  "SM5RES_FASTLOAD_SYNC",    "AsyncIO FrameTick Pump",
      "Service AsyncIO D3D9 handshakes immediately inside FrameTick wait loop",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE,    SM5_PF_NONE, &g_fl_cfg.sync_pump, 0, 1, 0, 1, 1, NULL, NULL, 0, "FastLoad.Enable", NULL, NULL },
};

/* ---- Runtime state ---- */
static HMODULE           g_winmm_mod       = NULL;
static pfn_time_period_t g_time_end_period = NULL;
static int               g_timer_held      = 0;
static int               g_win11_unthrot   = 0;
static uint32_t          g_installed_mask  = 0u;
static uint32_t          g_entry_count     = 0u;
static uint32_t          g_lzp2_tbl_off    = 0u;

static CRITICAL_SECTION  g_io_cs;
static volatile LONG     g_io_cs_ready     = 0;
static HANDLE            g_bin_handle      = INVALID_HANDLE_VALUE;
static char              g_bin_path[MAX_PATH];

/* Diagnostic counters (logged on shutdown) */
static volatile LONG     g_stat_uncomp_hits = 0;
static volatile LONG     g_stat_lzp2_hits   = 0;
static volatile LONG     g_stat_lzp2_blocks = 0;
static volatile LONG     g_stat_fallbacks   = 0;
static volatile LONG     g_stat_io_errors   = 0;
static volatile LONG     g_stat_sync_pumps  = 0;
static volatile LONGLONG g_stat_bytes_out   = 0;
static volatile LONGLONG g_stat_io_qpc      = 0;
static LARGE_INTEGER     g_qpc_freq;

void vfs_fastload_register_params(void)
{
    sm5_param_register_list(k_fl_params, SM5_ARRAY_LEN(k_fl_params));
}

static void ensure_io_cs(void)
{
    if (g_io_cs_ready == 2) return;
    if (InterlockedCompareExchange(&g_io_cs_ready, 1, 0) == 0) {
        InitializeCriticalSection(&g_io_cs);
        __asm__ __volatile__("" ::: "memory");
        InterlockedExchange(&g_io_cs_ready, 2);
    } else {
        while (g_io_cs_ready != 2)
            Sleep(0);
    }
}

/* ---- F1: High-resolution timer (lazy winmm.dll) + Win11 opt-out ---- */
static void apply_timer_resolution(void)
{
    HMODULE h_k32;
    pfn_set_proc_info_t p_spi;

    if (!g_fl_cfg.enable || !g_fl_cfg.timer_1ms)
        return;

    if (!g_timer_held) {
        if (!g_winmm_mod)
            g_winmm_mod = LoadLibraryA("winmm.dll");
        if (g_winmm_mod) {
            pfn_time_period_t p_begin =
                (pfn_time_period_t)(void *)GetProcAddress(g_winmm_mod, "timeBeginPeriod");
            g_time_end_period =
                (pfn_time_period_t)(void *)GetProcAddress(g_winmm_mod, "timeEndPeriod");
            if (p_begin && p_begin(1u) == 0u)
                g_timer_held = 1;
        }
    }

    if (!g_win11_unthrot) {
        h_k32 = GetModuleHandleA("kernel32.dll");
        if (h_k32) {
            p_spi = (pfn_set_proc_info_t)(void *)GetProcAddress(h_k32, "SetProcessInformation");
            if (p_spi) {
                sm5_ppt_state_t st;
                memset(&st, 0, sizeof(st));
                st.Version     = SM5_PPT_CURRENT_VERSION;
                st.ControlMask = SM5_PPT_IGNORE_TIMER_RESOLUTION;
                st.StateMask   = 0u;
                if (p_spi(GetCurrentProcess(), ProcessPowerThrottling, &st, (DWORD)sizeof(st)))
                    g_win11_unthrot = 1;
            }
        }
    }
}

/* ---- F2: Lock-free OVERLAPPED LINKDATA reader + fast inline LZP2 ---- */
static HANDLE get_archive_handle(const char *path, int *out_temp)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    *out_temp = 0;

    if (!path || !path[0])
        return INVALID_HANDLE_VALUE;

    EnterCriticalSection(&g_io_cs);
    if (g_bin_handle != INVALID_HANDLE_VALUE && _stricmp(g_bin_path, path) == 0) {
        h = g_bin_handle;
        LeaveCriticalSection(&g_io_cs);
        return h;
    }
    if (g_bin_handle == INVALID_HANDLE_VALUE) {
        HANDLE nh = CreateFileA(path, GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                                NULL);
        if (nh != INVALID_HANDLE_VALUE) {
            g_bin_handle = nh;
            lstrcpynA(g_bin_path, path, (int)sizeof(g_bin_path));
            h = nh;
        }
        LeaveCriticalSection(&g_io_cs);
        return h;
    }
    LeaveCriticalSection(&g_io_cs);

    h = CreateFileA(path, GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                    NULL);
    if (h != INVALID_HANDLE_VALUE)
        *out_temp = 1;
    return h;
}

/* Byte-for-byte equivalent of RG_LinkData_Lzp2DecompressBlock_S191 (0x00520FA0). */
static int lzp2_decompress_block(uint8_t *dst, uint32_t dst_cap,
                                 const uint8_t *src_blk, uint32_t src_blk_len,
                                 uint32_t *out_written)
{
    const uint8_t *p = src_blk + 16u;
    const uint8_t *src_end = src_blk + src_blk_len;
    uint8_t *d = dst;
    uint8_t *d_end = dst + dst_cap;

    while (p < src_end) {
        uint8_t ctrl = *p++;
        if (ctrl == 0u)
            break;
        if (ctrl & 0x80u) {
            uint32_t lo, dist, cnt;
            const uint8_t *s;
            if (p >= src_end)
                return 0;
            lo   = (uint32_t)*p++;
            dist = (lo | (((uint32_t)(ctrl & 7u)) << 8)) + 1u;
            cnt  = (((uint32_t)ctrl >> 3) & 0xFu) + 3u;
            if ((uint32_t)(d - dst) < dist || (uint32_t)(d_end - d) < cnt)
                return 0;
            s = d - dist;
            if (dist >= cnt) {
                memcpy(d, s, cnt);
                d += cnt;
            } else {
                while (cnt--)
                    *d++ = *s++;
            }
        } else if (ctrl & 0x40u) {
            uint32_t lo, run;
            uint8_t fill;
            if (p + 2 > src_end)
                return 0;
            lo   = (uint32_t)p[0];
            fill = p[1];
            p   += 2;
            run  = (((uint32_t)(ctrl & 0x3Fu)) << 8) + lo + 4u;
            if ((uint32_t)(d_end - d) < run)
                return 0;
            memset(d, fill, run);
            d += run;
        } else {
            uint32_t lit = (uint32_t)ctrl;
            if ((uint32_t)(src_end - p) < lit || (uint32_t)(d_end - d) < lit)
                return 0;
            memcpy(d, p, lit);
            p += lit;
            d += lit;
        }
    }

    if (out_written)
        *out_written = (uint32_t)(d - dst);
    return 1;
}

static int is_indexed_cache_enabled(void)
{
    typedef const uint8_t *(__cdecl *pfn_icache_t)(void);
    const uint8_t *cfg;
    if (!g_va.vfs.fn_indexed_cache_get)
        return 0;
    cfg = ((pfn_icache_t)g_va.vfs.fn_indexed_cache_get)();
    return (cfg && cfg[SM5_OFF_ICACHE_ENABLED] != 0u) ? 1 : 0;
}

/* Stage 2 handler registered with vfs_dispatch (R_LinkData_LoadEntry_S191).
 * Mirrors vanilla prologue bounds, offset clamping, exit check, and BlockHeap
 * allocation, then fulfills uncompressed & LZP2 entries via lock-free OVERLAPPED IO. */
static void *fastload_try_load(void *p_archive, int entry_id, void *p_block,
                               uint32_t entry_offset, uint32_t max_bytes,
                               int *out_handled)
{
    const uint8_t  *arch;
    const uint32_t *ent;
    uint32_t entry_size, entry_bin, comp_size, blk_tbl_off;
    uint32_t eff_offset, n_bytes_left, bin_offset;
    const uint8_t *tbl_base = NULL;
    uint8_t *dst;
    int allocated = 0;
    HANDLE h;
    int temp_handle = 0;
    LARGE_INTEGER t0, t1;

    *out_handled = 0;

    if (!g_fl_cfg.enable || !g_fl_cfg.direct_io || !p_archive) {
        InterlockedIncrement(&g_stat_fallbacks);
        return NULL;
    }
    if (entry_id < 0 || (uint32_t)entry_id >= g_entry_count) {
        InterlockedIncrement(&g_stat_fallbacks);
        return NULL;
    }
    if (vfs_dispatch_game_is_exiting()) {
        *out_handled = 1;
        return NULL;
    }
    if (is_indexed_cache_enabled()) {
        InterlockedIncrement(&g_stat_fallbacks);
        return NULL;
    }

    arch = (const uint8_t *)p_archive;
    ent  = (const uint32_t *)(arch + SM5_OFF_ARCH_ENTRIES + (uint32_t)entry_id * SM5_ARCH_ENTRY_STRIDE);
    entry_size  = ent[0];
    entry_bin   = ent[1];
    comp_size   = ent[2];
    blk_tbl_off = ent[3];

    if (comp_size != 0u && (entry_offset != 0u || max_bytes != 0u)) {
        InterlockedIncrement(&g_stat_fallbacks);
        return NULL;
    }

    eff_offset = entry_offset;
    if (eff_offset >= entry_size)
        eff_offset = 0u;
    n_bytes_left = entry_size - eff_offset;
    if (max_bytes != 0u && n_bytes_left >= max_bytes)
        n_bytes_left = max_bytes;
    bin_offset = entry_bin + eff_offset;

    if (comp_size != 0u) {
        tbl_base = *(const uint8_t * const *)(arch + g_lzp2_tbl_off);
        if (!tbl_base) {
            InterlockedIncrement(&g_stat_fallbacks);
            return NULL;
        }
    }

    QueryPerformanceCounter(&t0);

    h = get_archive_handle((const char *)(arch + SM5_OFF_ARCH_PATH), &temp_handle);
    if (h == INVALID_HANDLE_VALUE) {
        InterlockedIncrement(&g_stat_fallbacks);
        return NULL;
    }

    dst = (uint8_t *)p_block;
    if (!dst) {
        dst = (uint8_t *)vfs_dispatch_blockheap_alloc16(n_bytes_left);
        if (!dst) {
            if (temp_handle)
                CloseHandle(h);
            *out_handled = 1;
            return NULL;
        }
        allocated = 1;
    }

    if (comp_size == 0u) {
        int ok = 1;
        if (n_bytes_left > 0u) {
            ok = sm5_io_pread_overlapped_exact(h, (uint64_t)bin_offset, dst, n_bytes_left);
        }
        if (temp_handle)
            CloseHandle(h);
        if (!ok) {
            if (allocated)
                vfs_dispatch_blockheap_free(dst);
            InterlockedIncrement(&g_stat_io_errors);
            return NULL;
        }
        QueryPerformanceCounter(&t1);
        InterlockedIncrement(&g_stat_uncomp_hits);
        InterlockedExchangeAdd64(&g_stat_bytes_out, (LONGLONG)n_bytes_left);
        InterlockedExchangeAdd64(&g_stat_io_qpc, (LONGLONG)(t1.QuadPart - t0.QuadPart));
        *out_handled = 1;
        return dst;
    } else {
        const uint32_t *blk_sizes = (const uint32_t *)(tbl_base + blk_tbl_off);
        uint8_t *comp_buf;
        int used_valloc = 0;
        uint32_t src_off = 0u, dst_off = 0u, n_blks = 0u;
        int ok = 1;

        if (comp_size <= (256u * 1024u)) {
            comp_buf = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, comp_size);
        } else {
            comp_buf = (uint8_t *)VirtualAlloc(NULL, comp_size,
                                               MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            used_valloc = 1;
        }
        if (!comp_buf) {
            if (temp_handle)
                CloseHandle(h);
            if (allocated)
                vfs_dispatch_blockheap_free(dst);
            InterlockedIncrement(&g_stat_fallbacks);
            return NULL;
        }

        if (!sm5_io_pread_overlapped_exact(h, (uint64_t)bin_offset, comp_buf, comp_size))
            ok = 0;
        if (temp_handle)
            CloseHandle(h);

        if (ok) {
            uint32_t i;
            for (i = 0u; ; i++) {
                uint32_t blk_sz = blk_sizes[i];
                uint32_t magic, blk_uncomp, written = 0u;
                if (blk_sz == 0u)
                    break;
                if (blk_sz < 16u || src_off > comp_size || blk_sz > comp_size - src_off) {
                    ok = 0;
                    break;
                }
                memcpy(&magic,      comp_buf + src_off + 0u, 4u);
                memcpy(&blk_uncomp, comp_buf + src_off + 8u, 4u);
                if (magic != LZP2_MAGIC_U32 ||
                    dst_off > n_bytes_left ||
                    blk_uncomp > n_bytes_left - dst_off) {
                    ok = 0;
                    break;
                }
                if (!lzp2_decompress_block(dst + dst_off,
                                           blk_uncomp,
                                           comp_buf + src_off,
                                           blk_sz,
                                           &written)) {
                    ok = 0;
                    break;
                }
                dst_off += blk_uncomp;
                src_off += (blk_sz + 2047u) & ~2047u;
                n_blks++;
            }
        }

        if (used_valloc)
            VirtualFree(comp_buf, 0, MEM_RELEASE);
        else
            HeapFree(GetProcessHeap(), 0, comp_buf);

        if (!ok) {
            if (allocated)
                vfs_dispatch_blockheap_free(dst);
            InterlockedIncrement(&g_stat_io_errors);
            return NULL;
        }

        QueryPerformanceCounter(&t1);
        InterlockedIncrement(&g_stat_lzp2_hits);
        InterlockedExchangeAdd(&g_stat_lzp2_blocks, (LONG)n_blks);
        InterlockedExchangeAdd64(&g_stat_bytes_out, (LONGLONG)dst_off);
        InterlockedExchangeAdd64(&g_stat_io_qpc, (LONGLONG)(t1.QuadPart - t0.QuadPart));
        *out_handled = 1;
        return dst;
    }
}

/* ---- F4: Main-thread AsyncIO D3D9 handshake pump inside FrameTick wait ---- */
static inline void call_asyncio_handshake(void *p_async_io)
{
    /* RG_AsyncIO_MainThreadHandshake_R282 (TW: 0x004028D0): void __usercall(ctx@esi) */
    uintptr_t fn = g_va.vfs.fn_asyncio_handshake;
    __asm__ __volatile__(
        "call %1\n\t"
        :
        : "S"(p_async_io), "r"(fn)
        : "eax", "ecx", "edx", "memory", "cc",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7"
    );
}

static void WINAPI hook_frametick_sleep(DWORD ms)
{
    if (g_fl_cfg.enable && g_fl_cfg.sync_pump &&
        g_va.vfs.dat_asyncio_ptr && g_va.vfs.fn_asyncio_handshake) {
        volatile uint8_t *p_async = *(volatile uint8_t * const *)g_va.vfs.dat_asyncio_ptr;
        if (p_async != NULL &&
            *(void * const *)(p_async + SM5_OFF_ASYNC_WORKER_TASK) != NULL &&
            p_async[SM5_OFF_ASYNC_STOP_REQ] == 0u) {
            if (p_async[SM5_OFF_ASYNC_WAIT_FLAG] != 0u) {
                call_asyncio_handshake((void *)p_async);
                InterlockedIncrement(&g_stat_sync_pumps);
                return;
            }
            __asm__ __volatile__("pause" ::: "memory");
            SwitchToThread();
            return;
        }
    }
    Sleep(ms);
}

int vfs_fastload_install(void)
{
    const sm5_exe_info_t *exe = sm5_exe_get_info();
    const sm5_exe_profile_t *prof = exe ? exe->profile : NULL;
    int count = 0;

    if (!g_fl_cfg.enable) {
        SM5_LOGI("fastload", "Disabled by config (FastLoad.Enable=0)");
        return 0;
    }
    if (!prof)
        return 0;

    QueryPerformanceFrequency(&g_qpc_freq);
    ensure_io_cs();
    g_entry_count  = prof->linkdata_entry_count;
    g_lzp2_tbl_off = prof->linkdata_lzp2_tbl_off;

    apply_timer_resolution();

    /* F2: Direct LINKDATA OVERLAPPED + inline LZP2 via unified vfs_dispatch */
    if (g_va.vfs.fn_load_entry && g_va.vfs.fn_blockheap_get &&
        g_va.vfs.fn_blockheap_alloc && g_va.vfs.fn_blockheap_free &&
        g_entry_count > 0u && g_lzp2_tbl_off > 0u &&
        !(g_installed_mask & (1u << 0))) {
        if (vfs_dispatch_set_fastload_handler(fastload_try_load)) {
            g_installed_mask |= (1u << 0);
            count++;
        }
    }

    /* F3: Defense-in-depth Sleep(1)/Sleep(50) -> Sleep(0) */
    if (g_fl_cfg.no_sleep) {
        static const uint8_t k_push0[2] = { 0x6A, 0x00 };
        if (g_va.vfs.va_sleep_load_1 && !(g_installed_mask & (1u << 1)) &&
            sm5_hook_patch_masked(g_va.vfs.va_sleep_load_1, k_exp_sleep_load_1, NULL,
                                  k_push0, 2u, "FL-F3a LoadEntrySleep1")) {
            g_installed_mask |= (1u << 1);
            count++;
        }
        if (g_va.vfs.va_sleep_load_50 && !(g_installed_mask & (1u << 2)) &&
            sm5_hook_patch_masked(g_va.vfs.va_sleep_load_50, k_exp_sleep_load_50, NULL,
                                  k_push0, 2u, "FL-F3b LoadEntrySleep50")) {
            g_installed_mask |= (1u << 2);
            count++;
        }
        if (g_va.vfs.va_sleep_pump_1 && !(g_installed_mask & (1u << 3)) &&
            sm5_hook_patch_masked(g_va.vfs.va_sleep_pump_1, k_exp_sleep_pump_1, NULL,
                                  k_push0, 2u, "FL-F3c PumpWhileLoadSleep1")) {
            g_installed_mask |= (1u << 3);
            count++;
        }
    }

    /* F4: Main-thread AsyncIO sync pump inside FrameTick Sleep */
    if (g_va.vfs.va_frametick_sleep && !(g_installed_mask & (1u << 4))) {
        if (sm5_hook_patch_iat_call6(g_va.vfs.va_frametick_sleep,
                                     (void *)hook_frametick_sleep,
                                     g_va.vfs.iat_sleep,
                                     "FL-F4 FrameTickSyncPump")) {
            g_installed_mask |= (1u << 4);
            count++;
        }
    }

    SM5_LOGI("fastload", "Active: %d patches (mask=0x%02X timer1ms=%d win11Unthrot=%d entries=%u lzp2Off=0x%X)",
             count, g_installed_mask, g_timer_held, g_win11_unthrot,
             g_entry_count, g_lzp2_tbl_off);
    return count;
}

void vfs_fastload_shutdown(int process_terminating)
{
    double io_ms = 0.0;
    if (g_qpc_freq.QuadPart > 0)
        io_ms = (double)g_stat_io_qpc * 1000.0 / (double)g_qpc_freq.QuadPart;

    if (g_installed_mask != 0u || g_timer_held) {
        SM5_LOGI("fastload", "Stats: uncomp=%ld lzp2=%ld(blks=%ld) out=%.2fMB io=%.1fms syncPumps=%ld fb=%ld err=%ld",
                 (long)g_stat_uncomp_hits, (long)g_stat_lzp2_hits,
                 (long)g_stat_lzp2_blocks,
                 (double)g_stat_bytes_out / (1024.0 * 1024.0),
                 io_ms, (long)g_stat_sync_pumps,
                 (long)g_stat_fallbacks, (long)g_stat_io_errors);
    }

    /* On process termination (DllMain DLL_PROCESS_DETACH with reserved != NULL),
     * worker threads may have been forcefully killed while holding g_io_cs, and
     * cross-DLL calls (winmm timeEndPeriod) are unsafe under Loader Lock. */
    if (process_terminating)
        return;

    vfs_dispatch_set_fastload_handler(NULL);

    if (g_io_cs_ready == 2) {
        EnterCriticalSection(&g_io_cs);
        if (g_bin_handle != INVALID_HANDLE_VALUE) {
            CloseHandle(g_bin_handle);
            g_bin_handle = INVALID_HANDLE_VALUE;
        }
        LeaveCriticalSection(&g_io_cs);
    }

    if (g_timer_held && g_time_end_period) {
        g_time_end_period(1u);
        g_timer_held = 0;
    }
}
