/* ============================================================================
 * sm5launch.c - Unified Lightweight Early-Bird APC Launcher for _sm5mod
 *
 * Launches the host game process CREATE_SUSPENDED and queues LoadLibraryW onto
 * the main thread via NtQueueApcThread BEFORE the EXE entry point (R_start)
 * executes a single instruction — enabling earliest-stage crash protection,
 * CRT UEF guarding, DPI setup, and pre-WinMain binary patching.
 *
 *   sm5launch.exe --early <exe> [--dll <dll1>] [--dll <dll2>] ...
 *   sm5launch.exe --pid <pid|exe_name> [--dll <dll1>] ...
 *
 * If no --dll argument is supplied, defaults to sibling `sm5mod.dll`.
 * ============================================================================ */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

#define MAX_DLLS              16
#define LAUNCH_LOG_ROTATE_SZ  (256u * 1024u)

typedef LONG (NTAPI *pfn_nt_queue_apc_t)(HANDLE, PVOID, PVOID, PVOID, PVOID);

static char g_self_dir[MAX_PATH];
static char g_log_path[MAX_PATH];

static void rotate_log_if_large(void)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExA(g_log_path, GetFileExInfoStandard, &fad)) {
        if (fad.nFileSizeHigh > 0u || fad.nFileSizeLow >= LAUNCH_LOG_ROTATE_SZ) {
            char prev_path[MAX_PATH];
            _snprintf(prev_path, sizeof(prev_path), "%s\\sm5launch.prev.log", g_self_dir);
            prev_path[sizeof(prev_path) - 1] = '\0';
            MoveFileExA(g_log_path, prev_path, MOVEFILE_REPLACE_EXISTING);
        }
    }
}

static void logline(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    HANDLE hf;
    DWORD written = 0;
    int n;

    va_start(ap, fmt);
    n = _vsnprintf(buf, sizeof(buf) - 3, fmt, ap);
    va_end(ap);
    if (n < 0 || n > (int)sizeof(buf) - 3)
        n = (int)sizeof(buf) - 3;
    buf[n++] = '\r';
    buf[n++] = '\n';
    buf[n]   = '\0';

    fputs(buf, stdout);
    hf = CreateFileA(g_log_path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                     NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf != INVALID_HANDLE_VALUE) {
        SetFilePointer(hf, 0, NULL, FILE_END);
        WriteFile(hf, buf, (DWORD)n, &written, NULL);
        CloseHandle(hf);
    }
}

static const char *basename_of(const char *path)
{
    const char *s1 = strrchr(path, '\\');
    const char *s2 = strrchr(path, '/');
    const char *s  = (s1 > s2) ? s1 : s2;
    return s ? (s + 1) : path;
}

static const char *extract_dir_or_null(const char *exe_path, char *out_dir, size_t out_cap)
{
    char *s1, *s2, *slash;
    lstrcpynA(out_dir, exe_path, (int)out_cap);
    s1 = strrchr(out_dir, '\\');
    s2 = strrchr(out_dir, '/');
    slash = (s1 > s2) ? s1 : s2;
    if (!slash)
        return NULL;
    if (slash == out_dir + 2 && out_dir[1] == ':')
        slash[1] = '\0'; /* Preserve drive root e.g. "C:\" */
    else
        *slash = '\0';
    return out_dir;
}

static const char *describe_exit_code(DWORD ec)
{
    switch (ec) {
    case 0xC0000005u: return "EXCEPTION_ACCESS_VIOLATION";
    case 0xC00000FDu: return "EXCEPTION_STACK_OVERFLOW";
    case 0xC0000094u: return "EXCEPTION_INT_DIVIDE_BY_ZERO";
    case 0xC000001Du: return "EXCEPTION_ILLEGAL_INSTRUCTION";
    case 0xC000000Du: return "STATUS_INVALID_PARAMETER";
    case 0xC0000409u: return "STATUS_STACK_BUFFER_OVERRUN";
    case 0xC0000374u: return "STATUS_HEAP_CORRUPTION";
    case 0x40000015u: return "STATUS_FATAL_APP_EXIT";
    case 0xE06D7363u: return "CPP_EH_EXCEPTION";
    default:          return NULL;
    }
}

static int module_loaded(DWORD pid, const char *mod_name)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
    MODULEENTRY32 me;
    int found = 0;

    if (snap == INVALID_HANDLE_VALUE)
        return 0;
    me.dwSize = sizeof(me);
    if (Module32First(snap, &me)) {
        do {
            if (lstrcmpiA(me.szModule, mod_name) == 0) {
                found = 1;
                break;
            }
        } while (Module32Next(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

static DWORD find_pid(const char *spec)
{
    char *endp = NULL;
    DWORD direct = (DWORD)strtoul(spec, &endp, 10);
    HANDLE snap;
    PROCESSENTRY32 pe;
    DWORD pid = 0;

    if (endp && *endp == '\0' && direct != 0u)
        return direct;

    snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return 0u;
    pe.dwSize = sizeof(pe);
    if (Process32First(snap, &pe)) {
        do {
            if (lstrcmpiA(pe.szExeFile, spec) == 0) {
                pid = pe.th32ProcessID;
                break;
            }
        } while (Process32Next(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

static LPVOID write_remote_wide_path(HANDLE hproc, const char *ansi_path)
{
    wchar_t wpath[MAX_PATH];
    int wlen = MultiByteToWideChar(CP_ACP, 0, ansi_path, -1, wpath, MAX_PATH);
    SIZE_T byte_len, written = 0;
    LPVOID remote;

    if (wlen <= 0)
        return NULL;
    byte_len = (SIZE_T)wlen * sizeof(wchar_t);
    remote = VirtualAllocEx(hproc, NULL, byte_len, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote)
        return NULL;
    if (!WriteProcessMemory(hproc, remote, wpath, byte_len, &written) || written != byte_len) {
        VirtualFreeEx(hproc, remote, 0, MEM_RELEASE);
        return NULL;
    }
    return remote;
}

static int launch_early(const char *exe_path, char dlls[MAX_DLLS][MAX_PATH], int n_dlls)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    char full_exe[MAX_PATH];
    char cmd[MAX_PATH * 2];
    char cwd_buf[MAX_PATH];
    const char *cwd;
    FARPROC loadlib_w;
    pfn_nt_queue_apc_t queue_apc;
    int i, elapsed_ms = 0;
    int loaded = 0;
    int exited_early = 0;

    if (GetFullPathNameA(exe_path, MAX_PATH, full_exe, NULL) == 0u)
        lstrcpynA(full_exe, exe_path, MAX_PATH);

    _snprintf(cmd, sizeof(cmd), "\"%s\"", full_exe);
    cmd[sizeof(cmd) - 1] = '\0';
    cwd = extract_dir_or_null(full_exe, cwd_buf, sizeof(cwd_buf));

    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));

    logline("[launch] early CWD=[%s] EXE=[%s] dlls=%d", cwd ? cwd : "<inherit>", full_exe, n_dlls);
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED,
                        NULL, cwd, &si, &pi)) {
        logline("[launch] ERR CreateProcess failed err=%lu", (unsigned long)GetLastError());
        return 1;
    }

    loadlib_w = GetProcAddress(GetModuleHandleA("kernel32.dll"), "LoadLibraryW");
    queue_apc = (pfn_nt_queue_apc_t)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueueApcThread");
    if (!loadlib_w || !queue_apc) {
        logline("[launch] ERR resolve LoadLibraryW/NtQueueApcThread failed");
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return 1;
    }

    /* Note: remote wide-path pages (one 4 KiB page per DLL) are intentionally kept
     * allocated in the target process because APC LoadLibraryW runs asynchronously
     * after ResumeThread and freeing prematurely would UAF the APC argument. */
    for (i = 0; i < n_dlls; i++) {
        LPVOID remote = write_remote_wide_path(pi.hProcess, dlls[i]);
        LONG st;
        if (!remote) {
            logline("[launch] ERR remote write [%s] err=%lu", dlls[i], (unsigned long)GetLastError());
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return 1;
        }
        st = queue_apc(pi.hThread, (PVOID)loadlib_w, remote, NULL, NULL);
        logline("[launch] APC[%d] %s -> status=0x%08lX", i, dlls[i], (unsigned long)st);
        if (st != 0) {
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return 1;
        }
    }

    ResumeThread(pi.hThread);

    while (elapsed_ms < 10000) {
        DWORD step_ms = (elapsed_ms < 2000) ? 20u : 100u;
        int all_ok = 1;
        for (i = 0; i < n_dlls; i++) {
            if (!module_loaded(pi.dwProcessId, basename_of(dlls[i]))) {
                all_ok = 0;
                break;
            }
        }
        if (all_ok) {
            logline("[launch] All %d DLL(s) loaded in pid=%lu after %d ms",
                    n_dlls, (unsigned long)pi.dwProcessId, elapsed_ms);
            loaded = 1;
            break;
        }
        if (WaitForSingleObject(pi.hProcess, step_ms) == WAIT_OBJECT_0) {
            DWORD ec = 0;
            const char *ec_name;
            GetExitCodeProcess(pi.hProcess, &ec);
            ec_name = describe_exit_code(ec);
            if (ec_name) {
                logline("[launch] ERR target crashed early ec=0x%08lX (%s) - check %s\\logs\\crashes & sm5mod.log",
                        (unsigned long)ec, ec_name, g_self_dir);
            } else {
                logline("[launch] ERR target exited early before DLL load ec=0x%08lX", (unsigned long)ec);
            }
            exited_early = 1;
            break;
        }
        elapsed_ms += (int)step_ms;
    }

    if (!loaded && !exited_early) {
        logline("[launch] ERR timed out waiting 10000 ms for DLL(s) to load in pid=%lu",
                (unsigned long)pi.dwProcessId);
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return loaded ? 0 : 1;
}

static int inject_running(DWORD pid, char dlls[MAX_DLLS][MAX_PATH], int n_dlls)
{
    HANDLE hp = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                            PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
                            FALSE, pid);
    FARPROC loadlib_w;
    int i, ok = 0;

    if (!hp) {
        logline("[launch] ERR OpenProcess(pid=%lu) err=%lu", (unsigned long)pid, (unsigned long)GetLastError());
        return 1;
    }
    loadlib_w = GetProcAddress(GetModuleHandleA("kernel32.dll"), "LoadLibraryW");
    if (!loadlib_w) {
        logline("[launch] ERR resolve LoadLibraryW failed");
        CloseHandle(hp);
        return 1;
    }

    for (i = 0; i < n_dlls; i++) {
        LPVOID remote = write_remote_wide_path(hp, dlls[i]);
        HANDLE th;
        DWORD wait_rc, hmod = 0;
        if (!remote) {
            logline("[launch] ERR remote write [%s] err=%lu", dlls[i], (unsigned long)GetLastError());
            continue;
        }
        th = CreateRemoteThread(hp, NULL, 0, (LPTHREAD_START_ROUTINE)(void *)loadlib_w, remote, 0, NULL);
        if (!th) {
            logline("[launch] ERR CreateRemoteThread [%s] err=%lu", dlls[i], (unsigned long)GetLastError());
            VirtualFreeEx(hp, remote, 0, MEM_RELEASE);
            continue;
        }
        wait_rc = WaitForSingleObject(th, 10000);
        if (wait_rc == WAIT_OBJECT_0) {
            GetExitCodeThread(th, &hmod);
            VirtualFreeEx(hp, remote, 0, MEM_RELEASE);
            logline("[launch] Inject[%d] pid=%lu %s -> hmod=0x%08lX",
                    i, (unsigned long)pid, dlls[i], (unsigned long)hmod);
            if (hmod != 0u && hmod != STILL_ACTIVE)
                ok++;
        } else {
            /* Do NOT free `remote` if remote LoadLibraryW thread is still running! */
            logline("[launch] ERR Inject[%d] pid=%lu %s timed out (wait=0x%08lX)",
                    i, (unsigned long)pid, dlls[i], (unsigned long)wait_rc);
        }
        CloseHandle(th);
    }
    CloseHandle(hp);
    return (ok == n_dlls) ? 0 : 1;
}

int main(int argc, char **argv)
{
    char dlls[MAX_DLLS][MAX_PATH];
    int  n_dlls = 0;
    const char *early_exe = NULL;
    const char *pid_spec  = NULL;
    char *slash;
    int i;

    GetModuleFileNameA(NULL, g_self_dir, MAX_PATH);
    slash = strrchr(g_self_dir, '\\');
    if (slash) *slash = '\0';
    _snprintf(g_log_path, sizeof(g_log_path), "%s\\sm5launch.log", g_self_dir);
    g_log_path[sizeof(g_log_path) - 1] = '\0';
    rotate_log_if_large();

    for (i = 1; i < argc; i++) {
        if (lstrcmpiA(argv[i], "--early") == 0 && i + 1 < argc) {
            early_exe = argv[++i];
        } else if (lstrcmpiA(argv[i], "--pid") == 0 && i + 1 < argc) {
            pid_spec = argv[++i];
        } else if (lstrcmpiA(argv[i], "--dll") == 0 && i + 1 < argc) {
            if (n_dlls < MAX_DLLS) {
                char full_dll[MAX_PATH];
                if (GetFullPathNameA(argv[++i], MAX_PATH, full_dll, NULL) > 0u)
                    lstrcpynA(dlls[n_dlls++], full_dll, MAX_PATH);
                else
                    lstrcpynA(dlls[n_dlls++], argv[i], MAX_PATH);
            }
        }
    }

    if (n_dlls == 0) {
        _snprintf(dlls[0], MAX_PATH, "%s\\sm5mod.dll", g_self_dir);
        dlls[0][MAX_PATH - 1] = '\0';
        n_dlls = 1;
    }

    for (i = 0; i < n_dlls; i++) {
        if (GetFileAttributesA(dlls[i]) == INVALID_FILE_ATTRIBUTES) {
            logline("[launch] ERR DLL not found: %s", dlls[i]);
            return 1;
        }
    }

    if (early_exe)
        return launch_early(early_exe, dlls, n_dlls);

    if (pid_spec) {
        DWORD pid = find_pid(pid_spec);
        if (!pid) {
            logline("[launch] ERR process not found: %s", pid_spec);
            return 1;
        }
        return inject_running(pid, dlls, n_dlls);
    }

    printf("Usage:\n"
           "  sm5launch.exe --early <game.exe> [--dll <dll1>] [--dll <dll2> ...]\n"
           "  sm5launch.exe --pid <pid|exe_name> [--dll <dll1> ...]\n");
    return 1;
}
