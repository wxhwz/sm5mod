/* ============================================================================
 * vfs_dispatch.c - Unified Single-Point LINKDATA Entry Load Dispatcher
 *
 * Sole hook owner for R_LinkData_LoadEntry_S191 (TW: 0x004021D0, EN: 0x00402270).
 * Calling convention (IDA Tier A verified):
 *   void *__thiscall R_LinkData_LoadEntry_S191(
 *       void *p_archive, int entry_id, void *p_block,
 *       uint32_t entry_offset, uint32_t max_bytes); // ret 16
 *
 * Prologue (6B, cross-EXE identical):
 *   55        push ebp
 *   8B EC     mov  ebp, esp
 *   83 E4 F8  and  esp, 0FFFFFFF8h
 *
 * XMM liveness (IDA CFG + depth <= 10 LTCG verified across all 47 callers):
 *   0 live XMM registers at entry -> 0 runtime XMM save overhead.
 * ============================================================================ */
#include "vfs_dispatch.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_va.h"
#include "sm5_offsets.h"

#define VFS_DISPATCH_MAX_OBSERVERS 8u

/* Prologue of R_LinkData_LoadEntry_S191 (push ebp; mov ebp, esp; and esp, -8). */
static const uint8_t k_exp_load_entry[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8 };

/* Runtime state (g_installed: 0=idle, 1=installing, 2=active) */
static volatile LONG g_installed          = 0;
static volatile LONG g_override_handler   = 0;
static volatile LONG g_fastload_handler   = 0;
static volatile LONG g_post_cbs[VFS_DISPATCH_MAX_OBSERVERS];
static volatile LONG g_post_cb_active_cnt = 0;

/* Diagnostic counters */
static volatile LONG g_stat_calls         = 0;
static volatile LONG g_stat_override_hits = 0;
static volatile LONG g_stat_fastload_hits = 0;
static volatile LONG g_stat_vanilla_hits  = 0;
static volatile LONG g_stat_post_notifies = 0;

/* Symbols referenced directly by inline Intel-syntax assembly stubs */
void     *g_vfs_disp_tramp            = NULL;
uintptr_t g_vfs_disp_fn_blockheap_get = 0;
uintptr_t g_vfs_disp_fn_blockheap_alc = 0;

extern void  vfs_disp_detour_load_entry(void);
extern void *vfs_disp_call_orig_tramp(void *p_archive, int entry_id, void *p_block,
                                      uint32_t entry_offset, uint32_t max_bytes);
extern void *vfs_disp_call_blockheap_alloc16(uint32_t size);

void *__cdecl vfs_disp_load_entry_c(void *p_archive, int entry_id, void *p_block,
                                    uint32_t entry_offset, uint32_t max_bytes)
{
    vfs_load_handler_fn fn_override;
    vfs_load_handler_fn fn_fastload;
    void *result = NULL;
    int handled = 0;

    InterlockedIncrement(&g_stat_calls);

    /* Stage 1: Override handler (vfs_portpak) */
    fn_override = (vfs_load_handler_fn)(uintptr_t)__atomic_load_n(&g_override_handler, __ATOMIC_ACQUIRE);
    if (fn_override) {
        result = fn_override(p_archive, entry_id, p_block, entry_offset, max_bytes, &handled);
        if (handled) {
            InterlockedIncrement(&g_stat_override_hits);
            goto notify_observers;
        }
    }

    /* Stage 2: FastLoad direct OVERLAPPED IO + inline LZP2 */
    fn_fastload = (vfs_load_handler_fn)(uintptr_t)__atomic_load_n(&g_fastload_handler, __ATOMIC_ACQUIRE);
    if (fn_fastload) {
        result = fn_fastload(p_archive, entry_id, p_block, entry_offset, max_bytes, &handled);
        if (handled) {
            InterlockedIncrement(&g_stat_fastload_hits);
            goto notify_observers;
        }
    }

    /* Stage 3: Vanilla R_LinkData_LoadEntry_S191 trampoline */
    if (g_vfs_disp_tramp) {
        result = vfs_disp_call_orig_tramp(p_archive, entry_id, p_block, entry_offset, max_bytes);
        InterlockedIncrement(&g_stat_vanilla_hits);
    }

notify_observers:
    /* Stage 4: Post-load observers (e.g. hd_vfs_record_block) */
    if (result != NULL && __atomic_load_n(&g_post_cb_active_cnt, __ATOMIC_ACQUIRE) > 0) {
        uint32_t i;
        for (i = 0u; i < VFS_DISPATCH_MAX_OBSERVERS; i++) {
            vfs_post_load_cb_fn cb =
                (vfs_post_load_cb_fn)(uintptr_t)__atomic_load_n(&g_post_cbs[i], __ATOMIC_ACQUIRE);
            if (cb) {
                cb(result, entry_id);
                InterlockedIncrement(&g_stat_post_notifies);
            }
        }
    }

    return result;
}

/* ---- Inline Intel-syntax x86 stubs (0 live XMM at 0x4021D0) ---- */
__asm__(
".text\n"

".globl _vfs_disp_detour_load_entry\n"
"_vfs_disp_detour_load_entry:\n"
"    push dword ptr [esp+16]\n"   /* max_bytes */
"    push dword ptr [esp+16]\n"   /* entry_offset */
"    push dword ptr [esp+16]\n"   /* p_block */
"    push dword ptr [esp+16]\n"   /* entry_id */
"    push ecx\n"                  /* p_archive */
"    call _vfs_disp_load_entry_c\n"
"    add  esp, 20\n"
"    ret  16\n"

".globl _vfs_disp_call_orig_tramp\n"
"_vfs_disp_call_orig_tramp:\n"
"    mov  ecx, dword ptr [esp+4]\n"   /* p_archive */
"    push dword ptr [esp+20]\n"       /* max_bytes */
"    push dword ptr [esp+20]\n"       /* entry_offset */
"    push dword ptr [esp+20]\n"       /* p_block */
"    push dword ptr [esp+20]\n"       /* entry_id */
"    call dword ptr [_g_vfs_disp_tramp]\n"
"    ret\n"

".globl _vfs_disp_call_blockheap_alloc16\n"
"_vfs_disp_call_blockheap_alloc16:\n"
"    call dword ptr [_g_vfs_disp_fn_blockheap_get]\n"
"    test eax, eax\n"
"    jz   .L_vfs_disp_bh_fail\n"
"    mov  ecx, eax\n"
"    mov  eax, dword ptr [esp+4]\n"
"    push 16\n"
"    call dword ptr [_g_vfs_disp_fn_blockheap_alc]\n"
"    ret\n"
".L_vfs_disp_bh_fail:\n"
"    xor  eax, eax\n"
"    ret\n"
);

/* ---- Shared game BlockHeap, vanilla loader & exit helpers ---- */
void *vfs_dispatch_call_vanilla(void *p_archive, int entry_id, void *p_block,
                                uint32_t entry_offset, uint32_t max_bytes)
{
    if (!g_vfs_disp_tramp || !p_archive)
        return NULL;
    return vfs_disp_call_orig_tramp(p_archive, entry_id, p_block, entry_offset, max_bytes);
}

void *vfs_dispatch_blockheap_alloc16(uint32_t size)
{
    if (!g_vfs_disp_fn_blockheap_get)
        g_vfs_disp_fn_blockheap_get = g_va.vfs.fn_blockheap_get;
    if (!g_vfs_disp_fn_blockheap_alc)
        g_vfs_disp_fn_blockheap_alc = g_va.vfs.fn_blockheap_alloc;
    if (!g_vfs_disp_fn_blockheap_get || !g_vfs_disp_fn_blockheap_alc)
        return NULL;
    return vfs_disp_call_blockheap_alloc16(size);
}

void vfs_dispatch_blockheap_free(void *p_block)
{
    typedef void (__cdecl *pfn_free_t)(void *);
    if (g_va.vfs.fn_blockheap_free && p_block) {
        pfn_free_t fn = (pfn_free_t)g_va.vfs.fn_blockheap_free;
        fn(p_block);
    }
}

int vfs_dispatch_game_is_exiting(void)
{
    typedef uint8_t  (__cdecl *pfn_exit_t)(void);
    typedef uint8_t *(__cdecl *pfn_gs_t)(void);

    if (g_va.vfs.fn_get_exit_flag) {
        pfn_exit_t fn_exit = (pfn_exit_t)g_va.vfs.fn_get_exit_flag;
        if (fn_exit() != 0u)
            return 1;
    }
    if (g_va.platform.fn_global_state_get) {
        pfn_gs_t fn_gs = (pfn_gs_t)g_va.platform.fn_global_state_get;
        uint8_t *gs = fn_gs();
        if (sm5_is_valid_ptr(gs) && gs[SM5_OFF_GS_EXIT_REQ] != 0u)
            return 1;
    }
    return 0;
}

/* ---- Lifecycle & Registration ---- */
int vfs_dispatch_install(void)
{
    LONG st = __atomic_load_n(&g_installed, __ATOMIC_ACQUIRE);
    if (st == 2)
        return 1;

    if (InterlockedCompareExchange(&g_installed, 1, 0) != 0) {
        while (__atomic_load_n(&g_installed, __ATOMIC_ACQUIRE) == 1)
            Sleep(0);
        return __atomic_load_n(&g_installed, __ATOMIC_ACQUIRE) == 2;
    }

    if (!g_va.vfs.fn_load_entry) {
        InterlockedExchange(&g_installed, 0);
        SM5_LOGW("vfs", "vfs_dispatch skipped (fn_load_entry missing in active EXE profile)");
        return 0;
    }

    g_vfs_disp_fn_blockheap_get = g_va.vfs.fn_blockheap_get;
    g_vfs_disp_fn_blockheap_alc = g_va.vfs.fn_blockheap_alloc;

    if (!sm5_hook_install_detour(g_va.vfs.fn_load_entry,
                                 k_exp_load_entry, NULL, 6u,
                                 (void *)vfs_disp_detour_load_entry,
                                 &g_vfs_disp_tramp,
                                 "vfs.dispatch.load_entry")) {
        InterlockedExchange(&g_installed, 0);
        SM5_LOGE("vfs", "vfs_dispatch failed to hook fn_load_entry @ 0x%08X",
                 (unsigned)g_va.vfs.fn_load_entry);
        return 0;
    }

    InterlockedExchange(&g_installed, 2);
    SM5_LOGI("vfs", "Unified VFS dispatcher ACTIVE @ 0x%08X (single-point LoadEntry)",
             (unsigned)g_va.vfs.fn_load_entry);
    return 1;
}

int vfs_dispatch_is_installed(void)
{
    return __atomic_load_n(&g_installed, __ATOMIC_ACQUIRE) == 2;
}

int vfs_dispatch_set_override_handler(vfs_load_handler_fn fn)
{
    if (fn && !vfs_dispatch_install())
        return 0;
    InterlockedExchange(&g_override_handler, (LONG)(uintptr_t)fn);
    return 1;
}

int vfs_dispatch_set_fastload_handler(vfs_load_handler_fn fn)
{
    if (fn && !vfs_dispatch_install())
        return 0;
    InterlockedExchange(&g_fastload_handler, (LONG)(uintptr_t)fn);
    return 1;
}

int vfs_dispatch_add_post_load(vfs_post_load_cb_fn cb)
{
    uint32_t i;
    LONG val;

    if (!cb)
        return 0;
    if (!vfs_dispatch_install())
        return 0;

    val = (LONG)(uintptr_t)cb;
    for (i = 0u; i < VFS_DISPATCH_MAX_OBSERVERS; i++) {
        if (InterlockedCompareExchange(&g_post_cbs[i], 0, 0) == val)
            return 1;
    }
    for (i = 0u; i < VFS_DISPATCH_MAX_OBSERVERS; i++) {
        if (InterlockedCompareExchange(&g_post_cbs[i], val, 0) == 0) {
            InterlockedIncrement(&g_post_cb_active_cnt);
            return 1;
        }
    }
    SM5_LOGW("vfs", "vfs_dispatch post-load observer table full (max=%u)",
             VFS_DISPATCH_MAX_OBSERVERS);
    return 0;
}

void vfs_dispatch_remove_post_load(vfs_post_load_cb_fn cb)
{
    uint32_t i;
    LONG val;

    if (!cb)
        return;
    val = (LONG)(uintptr_t)cb;
    for (i = 0u; i < VFS_DISPATCH_MAX_OBSERVERS; i++) {
        if (InterlockedCompareExchange(&g_post_cbs[i], 0, val) == val) {
            InterlockedDecrement(&g_post_cb_active_cnt);
            return;
        }
    }
}

void vfs_dispatch_shutdown(int process_terminating)
{
    if (__atomic_load_n(&g_installed, __ATOMIC_ACQUIRE) == 2) {
        SM5_LOGI("vfs", "Dispatch stats: calls=%ld override=%ld fastload=%ld vanilla=%ld post_cb=%ld",
                 (long)g_stat_calls, (long)g_stat_override_hits,
                 (long)g_stat_fastload_hits, (long)g_stat_vanilla_hits,
                 (long)g_stat_post_notifies);
    }

    if (process_terminating)
        return;

    InterlockedExchange(&g_override_handler, 0);
    InterlockedExchange(&g_fastload_handler, 0);
    {
        uint32_t i;
        for (i = 0u; i < VFS_DISPATCH_MAX_OBSERVERS; i++)
            InterlockedExchange(&g_post_cbs[i], 0);
        InterlockedExchange(&g_post_cb_active_cnt, 0);
    }
}
