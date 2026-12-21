/* ============================================================================
 * frame_loop.c - Single Main-Loop Dispatcher (CMainRoutine::RunFrameLoop)
 * ============================================================================ */
#include "frame_loop.h"
#include "sm5_hook.h"
#include "sm5_log.h"
#include "sm5_va.h"

#define FL_MAX_CBS 8

static int g_fl_installed = 0;

/* Dynamic resume/target addresses for multi-EXE portability (no hardcoded VAs in asm) */
static uint32_t __attribute__((used)) g_fl_tick_resume_va = 0;
static uint32_t __attribute__((used)) g_fl_draw_resume_va = 0;
static uint32_t __attribute__((used)) g_fl_present_fn_va  = 0;
static uint32_t __attribute__((used)) g_fl_submode_fn_va  = 0;

static fl_tick_driver_fn       g_tick_driver = NULL;
static fl_draw_cb_fn           g_before_draw[FL_MAX_CBS];
static int                     g_before_draw_n = 0;
static fl_draw_cb_fn           g_after_draw[FL_MAX_CBS];
static int                     g_after_draw_n = 0;
static fl_present_before_cb_fn g_before_present[FL_MAX_CBS];
static int                     g_before_present_n = 0;
static fl_present_after_cb_fn  g_after_present[FL_MAX_CBS];
static int                     g_after_present_n = 0;
static fl_submode_cb_fn        g_before_submode[FL_MAX_CBS];
static int                     g_before_submode_n = 0;
static fl_submode_cb_fn        g_after_submode[FL_MAX_CBS];
static int                     g_after_submode_n = 0;

/* ---- Registration API ---- */

void frame_loop_set_tick_driver(fl_tick_driver_fn driver)
{
    g_tick_driver = driver;
}

int frame_loop_add_before_draw(fl_draw_cb_fn cb)
{
    if (!cb || g_before_draw_n >= FL_MAX_CBS) return 0;
    g_before_draw[g_before_draw_n++] = cb;
    return 1;
}

int frame_loop_add_after_draw(fl_draw_cb_fn cb)
{
    if (!cb || g_after_draw_n >= FL_MAX_CBS) return 0;
    g_after_draw[g_after_draw_n++] = cb;
    return 1;
}

int frame_loop_add_before_present(fl_present_before_cb_fn cb)
{
    if (!cb || g_before_present_n >= FL_MAX_CBS) return 0;
    g_before_present[g_before_present_n++] = cb;
    return 1;
}

int frame_loop_add_after_present(fl_present_after_cb_fn cb)
{
    if (!cb || g_after_present_n >= FL_MAX_CBS) return 0;
    g_after_present[g_after_present_n++] = cb;
    return 1;
}

int frame_loop_add_before_submode(fl_submode_cb_fn cb)
{
    if (!cb || g_before_submode_n >= FL_MAX_CBS) return 0;
    g_before_submode[g_before_submode_n++] = cb;
    return 1;
}

int frame_loop_add_after_submode(fl_submode_cb_fn cb)
{
    if (!cb || g_after_submode_n >= FL_MAX_CBS) return 0;
    g_after_submode[g_after_submode_n++] = cb;
    return 1;
}

/* ---- Native vtable callers ---- */

void frame_loop_invoke_native_tick(void *main_routine)
{
    void **vft = *(void ***)main_routine;
    typedef void (__thiscall *pfn_tick_t)(void *);
    ((pfn_tick_t)vft[4])(main_routine);
}

static void fl_invoke_native_draw(void *main_routine)
{
    void **vft = *(void ***)main_routine;
    typedef void (__thiscall *pfn_draw_t)(void *);
    ((pfn_draw_t)vft[5])(main_routine);
}

/* ---- C Dispatchers ---- */

static void __cdecl __attribute__((used, noinline)) fl_dispatch_tick(void *main_routine)
{
    if (g_tick_driver) {
        g_tick_driver(main_routine);
    } else {
        frame_loop_invoke_native_tick(main_routine);
    }
}

static void __cdecl __attribute__((used, noinline)) fl_dispatch_draw(void *main_routine)
{
    int i;
    for (i = 0; i < g_before_draw_n; i++)
        g_before_draw[i](main_routine);

    fl_invoke_native_draw(main_routine);

    /* Reverse (LIFO) order so inner wrappers (e.g. perf_engine D3D-MT) unwind first */
    for (i = g_after_draw_n - 1; i >= 0; i--)
        g_after_draw[i](main_routine);
}

static void __cdecl __attribute__((used, noinline)) fl_dispatch_before_present(void *dx9_dev)
{
    int i;
    for (i = 0; i < g_before_present_n; i++)
        g_before_present[i](dx9_dev);
}

static void __cdecl __attribute__((used, noinline)) fl_dispatch_after_present(void *dx9_dev, int present_ret)
{
    int i, rebuilt = 0;
    if (g_va.fixes.dat_video_rebuilt_flag)
        rebuilt = (*(volatile uint8_t *)(uintptr_t)g_va.fixes.dat_video_rebuilt_flag != 0) ? 1 : 0;
    for (i = 0; i < g_after_present_n; i++)
        g_after_present[i](dx9_dev, rebuilt, present_ret);
}

static void __cdecl __attribute__((used, noinline)) fl_dispatch_before_submode(void *main_routine, int old_mode, int req_mode)
{
    int i;
    for (i = 0; i < g_before_submode_n; i++)
        g_before_submode[i](main_routine, old_mode, req_mode);
}

static void __cdecl __attribute__((used, noinline)) fl_dispatch_after_submode(void *main_routine, int old_mode, int req_mode)
{
    int i;
    for (i = 0; i < g_after_submode_n; i++)
        g_after_submode[i](main_routine, old_mode, req_mode);
}

/* ---- Naked Assembly Stubs (IDA-verified: 0 live XMM across all 4 sites) ---- */

static void __attribute__((naked)) fl_stub_tick(void)
{
    __asm__ __volatile__ (
        "push esi\n"
        "call _fl_dispatch_tick\n"
        "add  esp, 4\n"
        "jmp  dword ptr [_g_fl_tick_resume_va]\n"
    );
}

static void __attribute__((naked)) fl_stub_draw(void)
{
    __asm__ __volatile__ (
        "push ebx\n"
        "call _fl_dispatch_draw\n"
        "add  esp, 4\n"
        "jmp  dword ptr [_g_fl_draw_resume_va]\n"
    );
}

/* 0x40CF40: __thiscall(ecx=dxdev, [esp+4]=p_lock_owner) ret 4, edx:eax 64-bit return */
static void __attribute__((naked)) fl_stub_present(void)
{
    __asm__ __volatile__ (
        "push ecx\n"
        "push ecx\n"
        "call _fl_dispatch_before_present\n"
        "add  esp, 4\n"
        "mov  ecx, [esp]\n"
        "mov  eax, [esp+8]\n"
        "push eax\n"
        "call dword ptr [_g_fl_present_fn_va]\n"
        "pop  ecx\n"
        "push edx\n"
        "push eax\n"
        "push eax\n"
        "push ecx\n"
        "call _fl_dispatch_after_present\n"
        "add  esp, 8\n"
        "pop  eax\n"
        "pop  edx\n"
        "ret  4\n"
    );
}

/* 0x40D229: __usercall SetSubMode(edi=self, esi=req_mode) ret */
static void __attribute__((naked)) fl_stub_submode(void)
{
    __asm__ __volatile__ (
        "mov  eax, [edi+0x10]\n"
        "push eax\n"
        "push esi\n"
        "push edi\n"
        "push esi\n"
        "push eax\n"
        "push edi\n"
        "call _fl_dispatch_before_submode\n"
        "add  esp, 12\n"
        "mov  edi, [esp+0]\n"
        "mov  esi, [esp+4]\n"
        "call dword ptr [_g_fl_submode_fn_va]\n"
        "mov  eax, [esp+0]\n"
        "mov  ecx, [esp+8]\n"
        "mov  edx, [esp+4]\n"
        "push edx\n"
        "push ecx\n"
        "push eax\n"
        "call _fl_dispatch_after_submode\n"
        "add  esp, 12\n"
        "pop  edi\n"
        "pop  esi\n"
        "add  esp, 4\n"
        "ret\n"
    );
}

/* ---- Install / Shutdown ---- */

static int fl_patch_jmp_nop(const char *tag, uintptr_t va, size_t len,
                            const void *target, const uint8_t *expect, size_t exp_len)
{
    uint8_t buf[16];
    int32_t rel;
    if (len < 5u || len > sizeof(buf)) return 0;
    if (expect && exp_len > 0 && !sm5_hook_verify_masked(va, expect, NULL, exp_len)) {
        SM5_LOGE("frame_loop", "%s: verify failed @ 0x%08X", tag, (unsigned)va);
        return 0;
    }
    rel = (int32_t)((uintptr_t)target - (va + 5u));
    buf[0] = 0xE9u;
    memcpy(buf + 1, &rel, 4u);
    if (len > 5u) memset(buf + 5, 0x90, len - 5u);
    return sm5_hook_write_bytes(va, buf, len, tag, SM5_HOOK_FLAG_NONE);
}

int frame_loop_install(void)
{
    static const uint8_t k_exp_tick[9] = { 0x8B,0x06,0x8B,0x50,0x10,0x8B,0xCE,0xFF,0xD2 };
    static const uint8_t k_exp_draw[7] = { 0x8B,0x42,0x14,0x8B,0xCB,0xFF,0xD0 };
    int ok = 1;

    if (g_fl_installed) return 1;

    if (!g_va.fixes.va_main_tick_call || !g_va.fixes.va_main_draw_call ||
        !g_va.fixes.va_main_present_call || !g_va.fixes.fn_present_audio ||
        !g_va.fixes.va_main_set_submode_call || !g_va.fixes.fn_set_submode) {
        SM5_LOGW("frame_loop", "Missing frame_loop VAs in active profile; skipped");
        return 0;
    }

    g_fl_tick_resume_va = (uint32_t)(g_va.fixes.va_main_tick_call + 9u);
    g_fl_draw_resume_va = (uint32_t)(g_va.fixes.va_main_draw_call + 7u);
    g_fl_present_fn_va  = (uint32_t)g_va.fixes.fn_present_audio;
    g_fl_submode_fn_va  = (uint32_t)g_va.fixes.fn_set_submode;

    ok &= fl_patch_jmp_nop("frame_loop.tick",
                           g_va.fixes.va_main_tick_call, 9u,
                           (const void *)fl_stub_tick, k_exp_tick, 9u);
    ok &= fl_patch_jmp_nop("frame_loop.draw",
                           g_va.fixes.va_main_draw_call, 7u,
                           (const void *)fl_stub_draw, k_exp_draw, 7u);
    ok &= sm5_hook_patch_rel_call(g_va.fixes.va_main_present_call,
                                  (void *)fl_stub_present,
                                  g_va.fixes.fn_present_audio, NULL,
                                  "frame_loop.present");
    ok &= sm5_hook_patch_rel_call(g_va.fixes.va_main_set_submode_call,
                                  (void *)fl_stub_submode,
                                  g_va.fixes.fn_set_submode, NULL,
                                  "frame_loop.submode");

    if (ok) {
        g_fl_installed = 1;
        SM5_LOGI("frame_loop",
                 "Installed 4 main-loop hooks (tick=0x%08X draw=0x%08X present=0x%08X submode=0x%08X)",
                 (unsigned)g_va.fixes.va_main_tick_call,
                 (unsigned)g_va.fixes.va_main_draw_call,
                 (unsigned)g_va.fixes.va_main_present_call,
                 (unsigned)g_va.fixes.va_main_set_submode_call);
    } else {
        SM5_LOGE("frame_loop", "One or more main-loop hooks failed to install");
    }
    return ok;
}

void frame_loop_shutdown(void)
{
    g_tick_driver = NULL;
    g_before_draw_n = 0;
    g_after_draw_n = 0;
    g_before_present_n = 0;
    g_after_present_n = 0;
    g_before_submode_n = 0;
    g_after_submode_n = 0;
    g_fl_installed = 0;
}

int frame_loop_is_installed(void)
{
    return g_fl_installed;
}
