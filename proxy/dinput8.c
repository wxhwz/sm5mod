/* ============================================================================
 * proxy/dinput8.c - Zero-Config dinput8.dll Proxy Loader for _sm5mod
 *
 * Drop dinput8.dll into the game root directory alongside the _sm5mod\ folder
 * (or directly alongside sm5mod.dll) and launch the game EXE normally.
 *
 * Loader-lock safe pre-entry loading:
 *   1) Game EXE statically imports dinput8.dll -> Windows runs our DllMain
 *      before R_start (or SafeDisc EP) executes a single instruction.
 *   2) Inside DllMain we NEVER call LoadLibrary or CreateThread; we only patch
 *      the first 5 bytes of the host EXE's AddressOfEntryPoint to jump to our
 *      trampoline.
 *   3) Once Windows releases the Loader Lock and enters AddressOfEntryPoint on
 *      the main thread, our trampoline immediately restores the original 5 EP
 *      bytes, synchronously calls LoadLibraryW(sm5mod.dll) so all pre-WinMain
 *      hooks land before a single EXE instruction runs, and jumps to EP.
 *   4) All 6 standard dinput8.dll exports are forwarded transparently to
 *      %SystemRoot%\System32\dinput8.dll (WoW64 SysWOW64 on 64-bit Windows).
 *
 * sm5mod.dll search order:
 *   1) Environment variable SM5MOD_DLL (if set and exists)
 *   2) Optional <proxy_dir>\dinput8.ini -> [SM5Mod] DllPath=<abs_or_rel_path>
 *   3) <proxy_dir>\_sm5mod\sm5mod.dll  (default clean release layout)
 *   4) <proxy_dir>\sm5mod.dll          (flat layout)
 * ============================================================================ */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <stdint.h>

/* ---- Real System dinput8.dll Forwarding ---- */
typedef HRESULT (WINAPI *pfn_DirectInput8Create_t)(HINSTANCE, DWORD, const void *, void **, void *);
typedef HRESULT (WINAPI *pfn_DllCanUnloadNow_t)(void);
typedef HRESULT (WINAPI *pfn_DllGetClassObject_t)(const void *, const void *, void **);
typedef HRESULT (WINAPI *pfn_DllRegisterServer_t)(void);
typedef HRESULT (WINAPI *pfn_DllUnregisterServer_t)(void);
typedef const void *(WINAPI *pfn_GetdfDIJoystick_t)(void);

static INIT_ONCE                 g_real_once              = INIT_ONCE_STATIC_INIT;
static HMODULE                   g_real_dinput8           = NULL;
static pfn_DirectInput8Create_t  g_pfn_DirectInput8Create = NULL;
static pfn_DllCanUnloadNow_t     g_pfn_DllCanUnloadNow    = NULL;
static pfn_DllGetClassObject_t   g_pfn_DllGetClassObject  = NULL;
static pfn_DllRegisterServer_t   g_pfn_DllRegisterServer  = NULL;
static pfn_DllUnregisterServer_t g_pfn_DllUnregisterServer= NULL;
static pfn_GetdfDIJoystick_t     g_pfn_GetdfDIJoystick    = NULL;

/* ---- Proxy & Entry-Point Hook State ---- */
static HINSTANCE     g_proxy_hinst        = NULL;
static volatile LONG g_mod_load_attempted = 0;
static volatile LONG g_ep_patched         = 0;
static uint8_t       g_ep_orig[5];

/* Visible to naked inline asm trampoline */
uintptr_t __attribute__((used)) g_sm5_proxy_ep_addr = 0u;

static void copy_bytes(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--)
        *d++ = *s++;
}

static int file_exists_w(const wchar_t *path)
{
    DWORD attr;
    if (!path || !path[0])
        return 0;
    attr = GetFileAttributesW(path);
    return (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0u) ? 1 : 0;
}

static int get_proxy_dir_w(wchar_t *out_dir, DWORD cap)
{
    DWORD n, i;
    if (!g_proxy_hinst || !out_dir || cap < 4u)
        return 0;
    n = GetModuleFileNameW(g_proxy_hinst, out_dir, cap);
    if (n == 0u || n >= cap)
        return 0;
    for (i = n; i > 0u; i--) {
        if (out_dir[i - 1u] == L'\\' || out_dir[i - 1u] == L'/') {
            out_dir[i - 1u] = L'\0';
            return 1;
        }
    }
    return 0;
}

static int join_path_w(wchar_t *out, size_t cap, const wchar_t *dir, const wchar_t *rel)
{
    size_t dlen = 0u, rlen = 0u, i;
    while (dir[dlen]) dlen++;
    while (rel[rlen]) rlen++;
    if (dlen + 1u + rlen + 1u > cap)
        return 0;
    for (i = 0u; i < dlen; i++)
        out[i] = dir[i];
    out[dlen] = L'\\';
    for (i = 0u; i <= rlen; i++)
        out[dlen + 1u + i] = rel[i];
    return 1;
}

static int is_abs_path_w(const wchar_t *p)
{
    if (!p || !p[0])
        return 0;
    if ((p[0] == L'\\' && p[1] == L'\\') || p[0] == L'\\' || p[0] == L'/')
        return 1;
    if (((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z')) && p[1] == L':')
        return 1;
    return 0;
}

static void sm5_proxy_load_mod_once(void)
{
    wchar_t proxy_dir[MAX_PATH];
    wchar_t cand[MAX_PATH];
    wchar_t cfg_val[MAX_PATH];
    wchar_t ini_path[MAX_PATH];
    DWORD env_len;

    if (InterlockedCompareExchange(&g_mod_load_attempted, 1, 0) != 0)
        return;

    /* Already injected (e.g. launched via sm5launch.exe) -> do nothing. */
    if (GetModuleHandleW(L"sm5mod.dll") != NULL)
        return;

    /* 1) Optional SM5MOD_DLL environment variable override */
    env_len = GetEnvironmentVariableW(L"SM5MOD_DLL", cand, MAX_PATH);
    if (env_len > 0u && env_len < MAX_PATH && file_exists_w(cand)) {
        LoadLibraryW(cand);
        return;
    }

    if (!get_proxy_dir_w(proxy_dir, MAX_PATH))
        return;

    /* 2) Optional <proxy_dir>\dinput8.ini -> [SM5Mod] DllPath=... */
    if (join_path_w(ini_path, MAX_PATH, proxy_dir, L"dinput8.ini") && file_exists_w(ini_path)) {
        DWORD n = GetPrivateProfileStringW(L"SM5Mod", L"DllPath", L"", cfg_val, MAX_PATH, ini_path);
        if (n > 0u && n < MAX_PATH) {
            if (is_abs_path_w(cfg_val)) {
                if (file_exists_w(cfg_val)) {
                    LoadLibraryW(cfg_val);
                    return;
                }
            } else if (join_path_w(cand, MAX_PATH, proxy_dir, cfg_val) && file_exists_w(cand)) {
                LoadLibraryW(cand);
                return;
            }
        }
    }

    /* 3) Default clean release layout: <proxy_dir>\_sm5mod\sm5mod.dll */
    if (join_path_w(cand, MAX_PATH, proxy_dir, L"_sm5mod\\sm5mod.dll") && file_exists_w(cand)) {
        LoadLibraryW(cand);
        return;
    }

    /* 4) Flat layout fallback: <proxy_dir>\sm5mod.dll */
    if (join_path_w(cand, MAX_PATH, proxy_dir, L"sm5mod.dll") && file_exists_w(cand)) {
        LoadLibraryW(cand);
        return;
    }
}

static void restore_ep_bytes(void)
{
    DWORD old_prot = 0u;
    if (g_sm5_proxy_ep_addr == 0u || InterlockedExchange(&g_ep_patched, 0) == 0)
        return;
    if (VirtualProtect((void *)g_sm5_proxy_ep_addr, 5u, PAGE_EXECUTE_READWRITE, &old_prot)) {
        copy_bytes((void *)g_sm5_proxy_ep_addr, g_ep_orig, 5u);
        VirtualProtect((void *)g_sm5_proxy_ep_addr, 5u, old_prot, &old_prot);
        FlushInstructionCache(GetCurrentProcess(), (void *)g_sm5_proxy_ep_addr, 5u);
    }
}

void __attribute__((used)) sm5_proxy_on_entry(void)
{
    /* Restore pristine EXE entry point bytes BEFORE loading sm5mod.dll or running EXE code. */
    restore_ep_bytes();
    sm5_proxy_load_mod_once();
}

static void __attribute__((naked)) sm5_proxy_ep_trampoline(void)
{
    /* Align ESP to 16 bytes for -msse2/-mfpmath=sse C code; restore all regs/flags before EP. */
    __asm__ __volatile__(
        "pushfd\n\t"
        "pushad\n\t"
        "mov ebp, esp\n\t"
        "and esp, -16\n\t"
        "cld\n\t"
        "call _sm5_proxy_on_entry\n\t"
        "mov esp, ebp\n\t"
        "popad\n\t"
        "popfd\n\t"
        "jmp dword ptr [_g_sm5_proxy_ep_addr]\n\t"
    );
}

static void install_ep_hook_in_dllmain(void)
{
    HMODULE host;
    const IMAGE_DOS_HEADER *dos;
    const IMAGE_NT_HEADERS32 *nt;
    uintptr_t ep;
    uintptr_t rel;
    uint8_t jmp[5];
    DWORD old_prot = 0u;

    /* If sm5mod.dll is already loaded (e.g. via sm5launch.exe), skip EP hook. */
    if (GetModuleHandleW(L"sm5mod.dll") != NULL)
        return;

    host = GetModuleHandleW(NULL);
    if (!host)
        return;

    dos = (const IMAGE_DOS_HEADER *)host;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000)
        return;

    nt = (const IMAGE_NT_HEADERS32 *)((const uint8_t *)host + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC ||
        nt->OptionalHeader.AddressOfEntryPoint == 0u ||
        nt->OptionalHeader.SizeOfImage < 5u ||
        nt->OptionalHeader.AddressOfEntryPoint > nt->OptionalHeader.SizeOfImage - 5u)
        return;

    ep = (uintptr_t)host + (uintptr_t)nt->OptionalHeader.AddressOfEntryPoint;
    g_sm5_proxy_ep_addr = ep;

    rel = (uintptr_t)&sm5_proxy_ep_trampoline - (ep + 5u);
    jmp[0] = 0xE9u;
    copy_bytes(&jmp[1], &rel, 4u);

    if (VirtualProtect((void *)ep, 5u, PAGE_EXECUTE_READWRITE, &old_prot)) {
        copy_bytes(g_ep_orig, (const void *)ep, 5u);
        copy_bytes((void *)ep, jmp, 5u);
        VirtualProtect((void *)ep, 5u, old_prot, &old_prot);
        FlushInstructionCache(GetCurrentProcess(), (void *)ep, 5u);
        InterlockedExchange(&g_ep_patched, 1);
    }
}

static BOOL CALLBACK init_real_dinput8_cb(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    wchar_t sys_dir[MAX_PATH];
    wchar_t full_path[MAX_PATH];
    UINT n;
    (void)once;
    (void)param;
    (void)ctx;

    n = GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (n == 0u || n >= MAX_PATH)
        return TRUE;
    if (!join_path_w(full_path, MAX_PATH, sys_dir, L"dinput8.dll"))
        return TRUE;

    g_real_dinput8 = LoadLibraryW(full_path);
    if (g_real_dinput8) {
        g_pfn_DirectInput8Create  = (pfn_DirectInput8Create_t)(void *)GetProcAddress(g_real_dinput8, "DirectInput8Create");
        g_pfn_DllCanUnloadNow     = (pfn_DllCanUnloadNow_t)(void *)GetProcAddress(g_real_dinput8, "DllCanUnloadNow");
        g_pfn_DllGetClassObject   = (pfn_DllGetClassObject_t)(void *)GetProcAddress(g_real_dinput8, "DllGetClassObject");
        g_pfn_DllRegisterServer   = (pfn_DllRegisterServer_t)(void *)GetProcAddress(g_real_dinput8, "DllRegisterServer");
        g_pfn_DllUnregisterServer = (pfn_DllUnregisterServer_t)(void *)GetProcAddress(g_real_dinput8, "DllUnregisterServer");
        g_pfn_GetdfDIJoystick     = (pfn_GetdfDIJoystick_t)(void *)GetProcAddress(g_real_dinput8, "GetdfDIJoystick");
    }
    return TRUE;
}

static void ensure_real_dinput8(void)
{
    InitOnceExecuteOnce(&g_real_once, init_real_dinput8_cb, NULL, NULL);
}

/* ---- Exported Forwarders (mapped via proxy/dinput8.def) ---- */
HRESULT WINAPI proxy_DirectInput8Create(HINSTANCE hinst, DWORD dwVersion,
                                        const void *riidltf, void **ppvOut, void *punkOuter)
{
    /* Safety fallback if dinput8.dll was loaded dynamically after EXE entry point. */
    sm5_proxy_load_mod_once();
    ensure_real_dinput8();
    if (!g_pfn_DirectInput8Create)
        return E_FAIL;
    return g_pfn_DirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter);
}

HRESULT WINAPI proxy_DllCanUnloadNow(void)
{
    ensure_real_dinput8();
    if (!g_pfn_DllCanUnloadNow)
        return S_FALSE;
    return g_pfn_DllCanUnloadNow();
}

HRESULT WINAPI proxy_DllGetClassObject(const void *rclsid, const void *riid, void **ppv)
{
    ensure_real_dinput8();
    if (!g_pfn_DllGetClassObject)
        return E_FAIL;
    return g_pfn_DllGetClassObject(rclsid, riid, ppv);
}

HRESULT WINAPI proxy_DllRegisterServer(void)
{
    ensure_real_dinput8();
    if (!g_pfn_DllRegisterServer)
        return E_FAIL;
    return g_pfn_DllRegisterServer();
}

HRESULT WINAPI proxy_DllUnregisterServer(void)
{
    ensure_real_dinput8();
    if (!g_pfn_DllUnregisterServer)
        return E_FAIL;
    return g_pfn_DllUnregisterServer();
}

const void *WINAPI proxy_GetdfDIJoystick(void)
{
    ensure_real_dinput8();
    if (!g_pfn_GetdfDIJoystick)
        return NULL;
    return g_pfn_GetdfDIJoystick();
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_proxy_hinst = inst;
        DisableThreadLibraryCalls(inst);
        install_ep_hook_in_dllmain();
    } else if (reason == DLL_PROCESS_DETACH) {
        /* Never call FreeLibrary(g_real_dinput8) under loader lock; only restore
         * any unconsumed EP patch if this DLL is dynamically unloaded. */
        if (reserved == NULL)
            restore_ep_bytes();
    }
    return TRUE;
}
