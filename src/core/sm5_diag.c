/* ============================================================================
 * sm5_diag.c - Earliest-Stage Crash Diagnostics, Rotating MiniDump &
 *              Game/WER Dump Suppression (Zero Idle Background Threads)
 *
 * Design highlights:
 *   1) Earliest protection: installed at the top of DllMain (under Early-Bird
 *      APC injection, BEFORE the host EXE entry point R_start / SafeDisc EP
 *      executes).
 *   2) SafeDisc packed-EXE & UEF-displacement resilience:
 *      - SafeDisc v4 shells (e.g. retail SM5_WIN.exe) spawn a child self-debugger
 *        (~e5.0001) that stays attached (ProcessDebugPort != 0, BeingDebugged=1),
 *        causing kernelbase!UnhandledExceptionFilter to skip SetUnhandledExceptionFilter
 *        entirely on all OS/hardware/C++ exceptions.
 *      - Installs a lightweight 5-byte detour on ntdll!NtRaiseException gated by
 *        a 3-instruction naked asm fast path (FirstChance != 0 -> zero-touch
 *        direct jump to trampoline; FirstChance == 0 -> 2nd-chance fatal handler).
 *      - Distinguishes SafeDisc's child ~e5.* self-debugger from real external
 *        debuggers (WinDbg/x64dbg/VS) so DisableGameDump=1 still terminates
 *        cleanly without WER dumps while real debuggers keep normal breaks.
 *   3) Game/WER dump suppression:
 *      - Patches the host EXE CRT's __CxxSetUnhandledExceptionFilter IAT call
 *        synchronously before R_start -> _initterm can clobber our UEF.
 *      - Patches _invoke_watson, __report_gsfailure, and abort so CRT fatal
 *        errors route into our crash reporter/dumper instead of calling
 *        SetUnhandledExceptionFilter(NULL) + UnhandledExceptionFilter (WER).
 *      - Suppresses Windows GP-fault box & WER LocalDumps (SetErrorMode +
 *        WerSetFlags with Win7 fallback + direct TerminateProcess after our
 *        report/dump finish, while still passing through to real debuggers).
 *   4) Stack-overflow, deadlock & heap-corruption safe:
 *      - Reserves 32 KiB thread stack guarantee on main/render threads.
 *      - Spawns a fresh on-demand 128 KiB worker thread ONLY during a crash
 *        (zero idle threads during normal gameplay) to run StackWalk64, write
 *        the detailed UTF-8 .log report using static-buffered Win32 WriteFile
 *        and ReadProcessMemory probing (zero TOCTOU), and invoke
 *        MiniDumpWriteDump on the frozen crashing thread.
 *      - Double-buffered module table & CAS-guarded pruning eliminate races.
 *   5) Bounded disk usage:
 *      - Rotates both crash_*.dmp and crash_*.log to Crash.MaxDumps (1..100),
 *        automatically deleting the oldest files whenever the cap is exceeded.
 *   6) Zero static imports beyond kernel32 / msvcrt: dbghelp.dll is loaded
 *      lazily outside DllMain; WerSetFlags / SetThreadStackGuarantee /
 *      RtlGetVersion / NtRaiseException are resolved from already-loaded
 *      kernel32 / ntdll.
 * ============================================================================ */
#include "sm5_diag.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_param.h"
#include "sm5_exe_detect.h"
#include "sm5_va.h"

#include <dbghelp.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* ---- Dynamic Win32 / DbgHelp Function Pointer Types ---- */
typedef BOOL (WINAPI *sm5_pfn_minidump_t)(
    HANDLE hProcess, DWORD ProcessId, HANDLE hFile, MINIDUMP_TYPE DumpType,
    PMINIDUMP_EXCEPTION_INFORMATION ExceptionParam,
    PMINIDUMP_USER_STREAM_INFORMATION UserStreamParam,
    PMINIDUMP_CALLBACK_INFORMATION CallbackParam);

typedef BOOL (WINAPI *sm5_pfn_stackwalk64_t)(
    DWORD MachineType, HANDLE hProcess, HANDLE hThread,
    LPSTACKFRAME64 StackFrame, PVOID ContextRecord,
    PREAD_PROCESS_MEMORY_ROUTINE64 ReadMemoryRoutine,
    PFUNCTION_TABLE_ACCESS_ROUTINE64 FunctionTableAccessRoutine,
    PGET_MODULE_BASE_ROUTINE64 GetModuleBaseRoutine,
    PTRANSLATE_ADDRESS_ROUTINE64 TranslateAddress);

typedef PVOID   (WINAPI *sm5_pfn_sym_ftable_t)(HANDLE hProcess, DWORD64 AddrBase);
typedef DWORD64 (WINAPI *sm5_pfn_sym_modbase_t)(HANDLE hProcess, DWORD64 dwAddr);
typedef DWORD   (WINAPI *sm5_pfn_sym_set_opts_t)(DWORD SymOptions);
typedef BOOL    (WINAPI *sm5_pfn_sym_init_t)(HANDLE hProcess, PCSTR UserSearchPath, BOOL fInvadeProcess);
typedef BOOL    (WINAPI *sm5_pfn_sym_cleanup_t)(HANDLE hProcess);
typedef HRESULT (WINAPI *sm5_pfn_wer_set_flags_t)(DWORD dwFlags);
typedef BOOL    (WINAPI *sm5_pfn_set_stack_guar_t)(PULONG StackSizeInBytes);
typedef LONG    (WINAPI *sm5_pfn_rtl_get_ver_t)(OSVERSIONINFOEXW *lpVersionInformation);
typedef LONG    (WINAPI *sm5_pfn_uef_t)(EXCEPTION_POINTERS *ExceptionInfo);
typedef LONG    (NTAPI  *sm5_pfn_nt_raise_exc_t)(EXCEPTION_RECORD *ExceptionRecord,
                                                 CONTEXT *ContextRecord,
                                                 BOOLEAN FirstChance);

#ifndef SM5_WER_NO_UI
#define SM5_WER_NO_UI                     0x00000020u
#define SM5_WER_DISABLE_SNAPSHOT_CRASH    0x00000080u
#endif

#ifndef IMAGE_FILE_MACHINE_I386
#define IMAGE_FILE_MACHINE_I386           0x014Cu
#endif

#ifndef SM5_SYMOPT_DEFERRED_LOADS
#define SM5_SYMOPT_DEFERRED_LOADS         0x00000004u
#define SM5_SYMOPT_NO_PUBLICS             0x00008000u
#endif

#define SM5_MAX_SNAP_MODS   192
#define SM5_MAX_PRUNE_FILES 512

typedef struct sm5_mod_entry_s {
    uintptr_t base;
    uint32_t  size;
    char      name[64];
    char      path[MAX_PATH];
} sm5_mod_entry_t;

typedef struct sm5_diag_cfg_s {
    int  enable;
    int  log_report;
    int  minidump;
    int  dump_type;          /* 0=mini, 1=standard, 2=full */
    int  max_dumps;          /* 1..100 */
    int  disable_game_dump;
    char dir[MAX_PATH];
} sm5_diag_cfg_t;

typedef struct sm5_crash_ctx_s {
    EXCEPTION_POINTERS *ep;
    DWORD               tid;
    HANDLE              h_thread;
    const char         *source;
    int                 from_crt_hook;
    SYSTEMTIME          local_time;
    SYSTEMTIME          utc_time;
    DWORD               uptime_ms;
    char                report_path[MAX_PATH];
    char                dump_path[MAX_PATH];
    int                 report_ok;
    int                 dump_ok;
    int                 dump_fallback_normal;
    DWORD               dump_err;
    uint64_t            dump_bytes;
} sm5_crash_ctx_t;

typedef struct sm5_file_item_s {
    FILETIME mtime;
    char     name[MAX_PATH];
} sm5_file_item_t;

typedef struct sm5_buf_writer_s {
    HANDLE hf;
    char   buf[4096];
    size_t pos;
    int    write_err;
} sm5_buf_writer_t;

/* ---- Module State ---- */
static sm5_diag_cfg_t g_diag_cfg = {
    1,              /* enable */
    1,              /* log_report */
    1,              /* minidump */
    1,              /* dump_type = standard */
    10,             /* max_dumps */
    1,              /* disable_game_dump */
    "logs\\crashes" /* dir */
};

static volatile int                 g_master_enabled  = 1;

/* Double-buffered module table for lock-free reads & tear-free concurrent snapshots */
static sm5_mod_entry_t              g_mods[2][SM5_MAX_SNAP_MODS];
static volatile LONG                g_mod_count[2]    = { 0, 0 };
static volatile LONG                g_mod_active_idx  = 0;
static volatile LONG                g_mod_snap_busy   = 0;

static volatile LONG                g_prune_busy      = 0;

static HMODULE                      g_hdbghelp        = NULL;
static sm5_pfn_minidump_t           g_pfn_minidump    = NULL;
static sm5_pfn_stackwalk64_t        g_pfn_stackwalk   = NULL;
static sm5_pfn_sym_ftable_t         g_pfn_sym_ftable  = NULL;
static sm5_pfn_sym_modbase_t        g_pfn_sym_modbase = NULL;
static sm5_pfn_sym_set_opts_t       g_pfn_sym_set_opt = NULL;
static sm5_pfn_sym_init_t           g_pfn_sym_init    = NULL;
static sm5_pfn_sym_cleanup_t        g_pfn_sym_cleanup = NULL;
static sm5_pfn_uef_t                g_pfn_real_uef    = NULL;

static LPTOP_LEVEL_EXCEPTION_FILTER g_prev_uef        = NULL;
static LPTOP_LEVEL_EXCEPTION_FILTER g_game_cxx_uef    = NULL;
static volatile LONG                g_uef_installed   = 0;
static volatile LONG                g_crt_hooked      = 0;
static volatile LONG                g_nt_raise_hooked = 0;
static uintptr_t                    g_nt_raise_va     = 0;
static uint8_t                      g_nt_raise_orig5[5];
static volatile LONG                g_safedisc_self_debug = 0;
static volatile DWORD               g_safedisc_dbg_pid    = 0;
static volatile LONG                g_crash_state     = 0; /* 0=idle, 1=capturing, 2=done */
static volatile LONG                g_crash_owner_tid = 0;
static volatile LONG                g_crash_worker_tid = 0;
static volatile DWORD               g_crash_exc_code  = 0;
static HANDLE                       g_crash_done_evt  = NULL;
static char                         g_early_mod_dir[MAX_PATH];
static sm5_crash_ctx_t              g_crash_ctx;
static sm5_buf_writer_t             g_report_bw;
static char                         g_recent_log_buf[16384];

/* Referenced directly from naked asm stub sm5_nt_raise_exc_stub */
void *g_sm5_diag_orig_nt_raise_exc __asm__("_g_sm5_diag_orig_nt_raise_exc") = NULL;

/* ---- Parameters ([Crash]) ---- */
static const char *const k_dump_type_names[] = {
    "mini", "standard", "full"
};

static void on_max_dumps_changed(const sm5_param_t *p)
{
    (void)p;
    sm5_diag_prune_now();
}

static const sm5_param_t k_diag_params[] = {
    { "Crash", "Enable",          "SM5MOD_CRASH_HANDLER", "Crash Diagnostics",
      "Install earliest-stage crash handler (UEF + CRT interception + crash report)",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_diag_cfg.enable, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, NULL, NULL, NULL },
    { "Crash", "LogReport",       "SM5MOD_CRASH_LOG",     "Crash Error Log",
      "Write detailed crash_*.log report (registers, XMM, stack trace, hooks, recent log tail)",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE,    SM5_PF_NONE, &g_diag_cfg.log_report, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Crash.Enable", NULL, NULL },
    { "Crash", "Minidump",        "SM5MOD_DUMP",          "Crash MiniDump",
      "Capture crash_*.dmp minidump on unhandled exception or fatal CRT abort",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE,    SM5_PF_NONE, &g_diag_cfg.minidump, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Crash.Enable", NULL, NULL },
    { "Crash", "DumpType",        "SM5MOD_DUMP_TYPE",     "MiniDump Detail",
      "mini (tiny stack/modules), standard (globals + indirect memory + threads/handles), full (all RAM)",
      SM5_PARAM_ENUM, SM5_APPLY_LIVE,    SM5_PF_NONE, &g_diag_cfg.dump_type, 0,
      1.0, 0.0, 2.0, 1.0, NULL, k_dump_type_names, 3, "Crash.Minidump", NULL, NULL },
    { "Crash", "MaxDumps",        "SM5MOD_MAX_DUMPS",     "Max Retained Dumps",
      "Maximum crash dump/log files kept in crash folder; oldest files are deleted automatically (1-100)",
      SM5_PARAM_INT,  SM5_APPLY_LIVE,    SM5_PF_NONE, &g_diag_cfg.max_dumps, 0,
      10.0, 1.0, 100.0, 1.0, NULL, NULL, 0, "Crash.Enable", NULL, on_max_dumps_changed },
    { "Crash", "DisableGameDump", "SM5MOD_NO_GAME_DUMP",  "Disable Game/WER Dump",
      "Block game CRT UEF overwrite, Watson/GS/Abort WER dumps, and Windows CrashDumps",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_diag_cfg.disable_game_dump, 0,
      1.0, 0.0, 1.0, 1.0, NULL, NULL, 0, "Crash.Enable", NULL, NULL },
    { "Crash", "Dir",             "SM5MOD_CRASH_DIR",     "Crash Output Folder",
      "Folder for crash logs & dumps (relative to mod dir or absolute path)",
      SM5_PARAM_STRING, SM5_APPLY_LIVE,  SM5_PF_NO_BULK_RESET | SM5_PF_ADVANCED,
      g_diag_cfg.dir, sizeof(g_diag_cfg.dir),
      0.0, 0.0, 0.0, 0.0, "logs\\crashes", NULL, 0, "Crash.Enable", NULL, NULL },
};

void sm5_diag_register_params(void)
{
    sm5_param_register_list(k_diag_params, SM5_ARRAY_LEN(k_diag_params));
}

/* ---- TOCTOU-Safe Memory Reader (Uses ReadProcessMemory to Never Secondary-Fault) ---- */
static int safe_read_mem(uintptr_t addr, void *out, size_t len)
{
    SIZE_T nread = 0;
    if (!out || len == 0 || !sm5_is_user_ptr(addr))
        return 0;
    if (UINTPTR_MAX - addr < len || addr + len > 0xFFFE0000u)
        return 0;
    if (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)addr, out, len, &nread))
        return 0;
    return (nread == len) ? 1 : 0;
}

/* ---- Path & Directory Helpers (Zero Shell32 / Zero Heap) ---- */
static void resolve_crash_dir(char *out_dir, size_t out_cap)
{
    const char *base_dir = g_sm5_mod_dir[0] ? g_sm5_mod_dir : g_early_mod_dir;
    const char *cfg_dir  = g_diag_cfg.dir[0] ? g_diag_cfg.dir : "logs\\crashes";
    size_t len;

    if (!out_dir || out_cap == 0)
        return;
    out_dir[0] = '\0';

    if ((cfg_dir[0] && cfg_dir[1] == ':') || cfg_dir[0] == '\\' || cfg_dir[0] == '/') {
        lstrcpynA(out_dir, cfg_dir, (int)out_cap);
    } else if (base_dir[0]) {
        _snprintf(out_dir, out_cap, "%s\\%s", base_dir, cfg_dir);
        out_dir[out_cap - 1] = '\0';
    } else {
        lstrcpynA(out_dir, cfg_dir, (int)out_cap);
    }

    len = strlen(out_dir);
    while (len > 3u && (out_dir[len - 1u] == '\\' || out_dir[len - 1u] == '/')) {
        out_dir[--len] = '\0';
    }
}

static int ensure_dir_recursive(const char *dir)
{
    char tmp[MAX_PATH];
    size_t i, len;

    if (!dir || !dir[0])
        return 0;
    lstrcpynA(tmp, dir, (int)sizeof(tmp));
    len = strlen(tmp);
    if (len == 0)
        return 0;

    for (i = 0; i < len; i++) {
        if (tmp[i] == '/')
            tmp[i] = '\\';
    }
    for (i = 1; i < len; i++) {
        if (tmp[i] == '\\') {
            if (i == 2u && tmp[1] == ':')
                continue;
            if (i == 1u && tmp[0] == '\\')
                continue;
            tmp[i] = '\0';
            CreateDirectoryA(tmp, NULL);
            tmp[i] = '\\';
        }
    }
    if (CreateDirectoryA(tmp, NULL))
        return 1;
    return (GetLastError() == ERROR_ALREADY_EXISTS) ? 1 : 0;
}

/* ---- Crash File Rotation (CAS-Guarded, Handles >512 Files Cleanly) ---- */
static int cmp_file_item_oldest_first(const void *a, const void *b)
{
    const sm5_file_item_t *fa = (const sm5_file_item_t *)a;
    const sm5_file_item_t *fb = (const sm5_file_item_t *)b;
    if (fa->mtime.dwHighDateTime != fb->mtime.dwHighDateTime)
        return (fa->mtime.dwHighDateTime < fb->mtime.dwHighDateTime) ? -1 : 1;
    if (fa->mtime.dwLowDateTime != fb->mtime.dwLowDateTime)
        return (fa->mtime.dwLowDateTime < fb->mtime.dwLowDateTime) ? -1 : 1;
    return _stricmp(fa->name, fb->name);
}

static int prune_pattern(const char *dir, const char *pattern, int max_keep)
{
    /* Static array serialized by g_prune_busy avoids ~140 KiB stack usage. */
    static sm5_file_item_t s_items[SM5_MAX_PRUNE_FILES];
    char search[MAX_PATH];
    int total_deleted = 0;
    int pass;

    if (!dir || !dir[0] || !pattern || max_keep < 1)
        return 0;
    if (InterlockedCompareExchange(&g_prune_busy, 1, 0) != 0)
        return 0;

    _snprintf(search, sizeof(search), "%s\\%s", dir, pattern);
    search[sizeof(search) - 1] = '\0';

    /* Multi-pass handles directories with >SM5_MAX_PRUNE_FILES matching files. */
    for (pass = 0; pass < 16; pass++) {
        WIN32_FIND_DATAA fd;
        HANDLE hf = FindFirstFileA(search, &fd);
        int count = 0;
        int saw_more = 0;
        int pass_del = 0;
        int i, to_del;

        if (hf == INVALID_HANDLE_VALUE)
            break;

        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                continue;
            if (count < SM5_MAX_PRUNE_FILES) {
                s_items[count].mtime = fd.ftLastWriteTime;
                lstrcpynA(s_items[count].name, fd.cFileName, (int)sizeof(s_items[count].name));
                count++;
            } else {
                saw_more = 1;
                /* Replace newest item in s_items if this file is older so we
                 * always delete genuinely older files first even above 512. */
                {
                    int newest = 0;
                    sm5_file_item_t cand;
                    cand.mtime = fd.ftLastWriteTime;
                    lstrcpynA(cand.name, fd.cFileName, (int)sizeof(cand.name));
                    for (i = 1; i < SM5_MAX_PRUNE_FILES; i++) {
                        if (cmp_file_item_oldest_first(&s_items[i], &s_items[newest]) > 0)
                            newest = i;
                    }
                    if (cmp_file_item_oldest_first(&cand, &s_items[newest]) < 0)
                        s_items[newest] = cand;
                }
            }
        } while (FindNextFileA(hf, &fd));
        FindClose(hf);

        if (count <= max_keep && !saw_more)
            break;

        qsort(s_items, (size_t)count, sizeof(s_items[0]), cmp_file_item_oldest_first);
        to_del = saw_more ? (count - max_keep > 0 ? count - max_keep : 1) : (count - max_keep);
        for (i = 0; i < to_del; i++) {
            char full[MAX_PATH];
            _snprintf(full, sizeof(full), "%s\\%s", dir, s_items[i].name);
            full[sizeof(full) - 1] = '\0';
            if (DeleteFileA(full)) {
                pass_del++;
                total_deleted++;
            }
        }
        if (!saw_more || pass_del == 0)
            break;
    }

    InterlockedExchange(&g_prune_busy, 0);
    return total_deleted;
}

void sm5_diag_prune_now(void)
{
    char dir[MAX_PATH];
    int max_keep = g_diag_cfg.max_dumps;
    int del_dmp, del_log;

    if (!g_master_enabled || !g_diag_cfg.enable)
        return;
    if (max_keep < 1)   max_keep = 1;
    if (max_keep > 100) max_keep = 100;

    resolve_crash_dir(dir, sizeof(dir));
    if (!dir[0])
        return;

    del_dmp = prune_pattern(dir, "crash_*.dmp", max_keep);
    del_log = prune_pattern(dir, "crash_*.log", max_keep);
    if (del_dmp > 0 || del_log > 0) {
        SM5_LOGI("diag", "Pruned old crash files in %s (deleted %d .dmp, %d .log; cap=%d)",
                 dir, del_dmp, del_log, max_keep);
    }
}

/* ---- SafeDisc Self-Debugger (~e5.*) Detection ----
 * SafeDisc v4 shells (e.g. retail SM5_WIN.exe) spawn a child debugger (~e5.0001)
 * that stays attached for the entire lifetime of the process (BeingDebugged=1,
 * ProcessDebugPort!=0). Because Windows allows only one debugger per process,
 * a live child process named "~e5.*" proves the attached debugger is SafeDisc's
 * own wrapper rather than an external developer debugger (WinDbg/x64dbg/VS). */
static int refresh_safedisc_debugger_state(void)
{
    const sm5_exe_info_t *exe = sm5_exe_get_info();
    DWORD self_pid;
    HANDLE snap;
    PROCESSENTRY32 pe;
    DWORD found_pid = 0u;
    int enumerated = 0;

    if (!IsDebuggerPresent() || !exe || !exe->is_packed_shell) {
        InterlockedExchange(&g_safedisc_self_debug, 0);
        g_safedisc_dbg_pid = 0u;
        return 0;
    }

    self_pid = GetCurrentProcessId();
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        pe.dwSize = sizeof(pe);
        if (Process32First(snap, &pe)) {
            enumerated = 1;
            do {
                if (pe.th32ParentProcessID == self_pid &&
                    pe.szExeFile[0] == '~' &&
                    (pe.szExeFile[1] == 'e' || pe.szExeFile[1] == 'E') &&
                    pe.szExeFile[2] == '5' &&
                    pe.szExeFile[3] == '.') {
                    found_pid = pe.th32ProcessID;
                    break;
                }
            } while (Process32Next(snap, &pe));
        }
        CloseHandle(snap);
    }

    /* Preserve previously cached SafeDisc state if snapshot fails (e.g. 32-bit OOM). */
    if (!enumerated)
        return g_safedisc_self_debug ? 1 : 0;

    g_safedisc_dbg_pid = found_pid;
    InterlockedExchange(&g_safedisc_self_debug, found_pid ? 1 : 0);
    return found_pid ? 1 : 0;
}

static int is_external_debugger_attached(DWORD exc_code)
{
    const sm5_exe_info_t *exe;
    if (!IsDebuggerPresent())
        return 0;
    if (g_safedisc_self_debug)
        return 0;
    exe = sm5_exe_get_info();
    if (exe && exe->is_packed_shell &&
        exc_code != EXCEPTION_STACK_OVERFLOW &&
        exc_code != 0xC0000374u) {
        if (refresh_safedisc_debugger_state())
            return 0;
    }
    return 1;
}

/* ---- Safe PE Section Lookup (Distinguishes SafeDisc stxt* Shell Sections) ---- */
static int find_host_pe_section(uintptr_t host_base, uint32_t rva,
                                char *out_name, size_t out_cap)
{
    IMAGE_DOS_HEADER dos;
    IMAGE_NT_HEADERS32 nt;
    uintptr_t sec_va;
    uint16_t i, nsec;

    if (!out_name || out_cap == 0 || !sm5_is_user_ptr(host_base))
        return 0;
    out_name[0] = '\0';

    if (!safe_read_mem(host_base, &dos, sizeof(dos)) ||
        dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0 || dos.e_lfanew > 0x4000)
        return 0;
    if (!safe_read_mem(host_base + (uintptr_t)dos.e_lfanew, &nt, sizeof(nt)) ||
        nt.Signature != IMAGE_NT_SIGNATURE)
        return 0;

    nsec = nt.FileHeader.NumberOfSections;
    if (nsec == 0 || nsec > 64)
        return 0;
    sec_va = host_base + (uintptr_t)dos.e_lfanew +
             offsetof(IMAGE_NT_HEADERS32, OptionalHeader) +
             (uintptr_t)nt.FileHeader.SizeOfOptionalHeader;

    for (i = 0; i < nsec; i++) {
        IMAGE_SECTION_HEADER sh;
        uint32_t vsize;
        if (!safe_read_mem(sec_va + (uintptr_t)i * sizeof(sh), &sh, sizeof(sh)))
            break;
        vsize = (sh.Misc.VirtualSize > sh.SizeOfRawData)
                    ? sh.Misc.VirtualSize : sh.SizeOfRawData;
        if (vsize > 0u && rva >= sh.VirtualAddress && (rva - sh.VirtualAddress) < vsize) {
            size_t len = 0;
            while (len < 8u && len + 1u < out_cap && sh.Name[len] != '\0') {
                out_name[len] = (char)sh.Name[len];
                len++;
            }
            out_name[len] = '\0';
            return len > 0;
        }
    }
    return 0;
}

static int is_safedisc_shell_sec(const char *sec_name)
{
    return (sec_name &&
            (sec_name[0] == 's' || sec_name[0] == 'S') &&
            (sec_name[1] == 't' || sec_name[1] == 'T') &&
            (sec_name[2] == 'x' || sec_name[2] == 'X') &&
            (sec_name[3] == 't' || sec_name[3] == 'T')) ? 1 : 0;
}

/* ---- Double-Buffered Module Snapshot & Lock-Free Symbolization ---- */
void sm5_diag_snapshot_modules(void)
{
    HANDLE snap;
    MODULEENTRY32 me;
    LONG inactive, n = 0;

    if (!g_master_enabled || !g_diag_cfg.enable)
        return;

    refresh_safedisc_debugger_state();

    if (InterlockedCompareExchange(&g_mod_snap_busy, 1, 0) != 0)
        return;

    snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap != INVALID_HANDLE_VALUE) {
        inactive = 1 - g_mod_active_idx;
        me.dwSize = sizeof(me);
        if (Module32First(snap, &me)) {
            do {
                if (n < SM5_MAX_SNAP_MODS) {
                    g_mods[inactive][n].base = (uintptr_t)me.modBaseAddr;
                    g_mods[inactive][n].size = (uint32_t)me.modBaseSize;
                    lstrcpynA(g_mods[inactive][n].name, me.szModule,
                              (int)sizeof(g_mods[inactive][n].name));
                    lstrcpynA(g_mods[inactive][n].path, me.szExePath,
                              (int)sizeof(g_mods[inactive][n].path));
                    n++;
                }
            } while (Module32Next(snap, &me));
        }
        CloseHandle(snap);
        g_mod_count[inactive] = n;
        __asm__ __volatile__("" ::: "memory");
        InterlockedExchange(&g_mod_active_idx, inactive);
    }

    InterlockedExchange(&g_mod_snap_busy, 0);
}

static const sm5_mod_entry_t *find_mod_for_addr(uintptr_t addr, uint32_t *out_rva)
{
    LONG idx = g_mod_active_idx & 1;
    LONG n   = g_mod_count[idx];
    LONG i;
    if (n > SM5_MAX_SNAP_MODS)
        n = SM5_MAX_SNAP_MODS;
    for (i = 0; i < n; i++) {
        if (addr >= g_mods[idx][i].base &&
            addr < g_mods[idx][i].base + g_mods[idx][i].size) {
            if (out_rva)
                *out_rva = (uint32_t)(addr - g_mods[idx][i].base);
            return &g_mods[idx][i];
        }
    }
    if (out_rva)
        *out_rva = 0u;
    return NULL;
}

static DWORD64 WINAPI sm5_sym_get_modbase_cb(HANDLE hProcess, DWORD64 dwAddr)
{
    const sm5_mod_entry_t *mod;
    (void)hProcess;
    mod = find_mod_for_addr((uintptr_t)dwAddr, NULL);
    return mod ? (DWORD64)mod->base : 0u;
}

static void format_addr_sym(uintptr_t addr, char *out_buf, size_t out_cap)
{
    uint32_t rva = 0u;
    const sm5_mod_entry_t *mod = find_mod_for_addr(addr, &rva);
    const sm5_exe_info_t *exe = sm5_exe_get_info();
    char hook_desc[128];
    int has_hook = sm5_hook_describe_addr(addr, hook_desc, sizeof(hook_desc));
    uintptr_t host_base = (uintptr_t)GetModuleHandleA(NULL);
    uintptr_t ida_base = (exe && exe->profile && exe->profile->expected_base)
                             ? exe->profile->expected_base : 0x00400000u;

    if (mod) {
        if (mod->base == host_base) {
            char sec[16];
            int is_shell = (exe && exe->is_packed_shell &&
                            find_host_pe_section(host_base, rva, sec, sizeof(sec)) &&
                            is_safedisc_shell_sec(sec)) ? 1 : 0;
            if (is_shell && has_hook) {
                _snprintf(out_buf, out_cap, "%s+0x%06X (SafeDisc %s) [%s]",
                          mod->name, rva, sec, hook_desc);
            } else if (is_shell) {
                _snprintf(out_buf, out_cap, "%s+0x%06X (SafeDisc %s)",
                          mod->name, rva, sec);
            } else if (has_hook) {
                _snprintf(out_buf, out_cap, "%s+0x%06X (IDA 0x%08X) [%s]",
                          mod->name, rva, (unsigned)(ida_base + rva), hook_desc);
            } else {
                _snprintf(out_buf, out_cap, "%s+0x%06X (IDA 0x%08X)",
                          mod->name, rva, (unsigned)(ida_base + rva));
            }
        } else if (has_hook) {
            _snprintf(out_buf, out_cap, "%s+0x%06X [%s]", mod->name, rva, hook_desc);
        } else {
            _snprintf(out_buf, out_cap, "%s+0x%06X", mod->name, rva);
        }
    } else if (has_hook) {
        _snprintf(out_buf, out_cap, "<trampoline> [%s]", hook_desc);
    } else {
        _snprintf(out_buf, out_cap, "<unknown>");
    }
    out_buf[out_cap - 1] = '\0';
}

static int is_code_like_addr(uintptr_t addr)
{
    MEMORY_BASIC_INFORMATION mbi;
    if (!sm5_is_user_ptr(addr))
        return 0;
    if (sm5_hook_is_in_arena(addr))
        return 1;
    if (!find_mod_for_addr(addr, NULL))
        return 0;
    if (!VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi)))
        return 0;
    if (mbi.State != MEM_COMMIT)
        return 0;
    return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ |
                           PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) ? 1 : 0;
}

/* ---- Exception Code Names ---- */
static const char *exception_code_name(DWORD code)
{
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:         return "EXCEPTION_ACCESS_VIOLATION";
    case EXCEPTION_DATATYPE_MISALIGNMENT:    return "EXCEPTION_DATATYPE_MISALIGNMENT";
    case EXCEPTION_BREAKPOINT:               return "EXCEPTION_BREAKPOINT";
    case EXCEPTION_SINGLE_STEP:              return "EXCEPTION_SINGLE_STEP";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:    return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED";
    case EXCEPTION_FLT_DENORMAL_OPERAND:     return "EXCEPTION_FLT_DENORMAL_OPERAND";
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:       return "EXCEPTION_FLT_DIVIDE_BY_ZERO";
    case EXCEPTION_FLT_INEXACT_RESULT:       return "EXCEPTION_FLT_INEXACT_RESULT";
    case EXCEPTION_FLT_INVALID_OPERATION:    return "EXCEPTION_FLT_INVALID_OPERATION";
    case EXCEPTION_FLT_OVERFLOW:             return "EXCEPTION_FLT_OVERFLOW";
    case EXCEPTION_FLT_STACK_CHECK:          return "EXCEPTION_FLT_STACK_CHECK";
    case EXCEPTION_FLT_UNDERFLOW:            return "EXCEPTION_FLT_UNDERFLOW";
    case EXCEPTION_INT_DIVIDE_BY_ZERO:       return "EXCEPTION_INT_DIVIDE_BY_ZERO";
    case EXCEPTION_INT_OVERFLOW:             return "EXCEPTION_INT_OVERFLOW";
    case EXCEPTION_PRIV_INSTRUCTION:         return "EXCEPTION_PRIV_INSTRUCTION";
    case EXCEPTION_IN_PAGE_ERROR:            return "EXCEPTION_IN_PAGE_ERROR";
    case EXCEPTION_ILLEGAL_INSTRUCTION:      return "EXCEPTION_ILLEGAL_INSTRUCTION";
    case EXCEPTION_NONCONTINUABLE_EXCEPTION: return "EXCEPTION_NONCONTINUABLE_EXCEPTION";
    case EXCEPTION_STACK_OVERFLOW:           return "EXCEPTION_STACK_OVERFLOW";
    case EXCEPTION_INVALID_DISPOSITION:      return "EXCEPTION_INVALID_DISPOSITION";
    case EXCEPTION_GUARD_PAGE:               return "EXCEPTION_GUARD_PAGE";
    case EXCEPTION_INVALID_HANDLE:           return "EXCEPTION_INVALID_HANDLE";
    case 0xC000000Du:                        return "STATUS_INVALID_PARAMETER";
    case 0xC0000409u:                        return "STATUS_STACK_BUFFER_OVERRUN";
    case 0xC0000374u:                        return "STATUS_HEAP_CORRUPTION";
    case 0x40000015u:                        return "STATUS_FATAL_APP_EXIT";
    case 0xE06D7363u:                        return "CPP_EH_EXCEPTION";
    default:                                 return "UNKNOWN_EXCEPTION";
    }
}

static const char *exception_short_tag(DWORD code)
{
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:      return "AV";
    case EXCEPTION_STACK_OVERFLOW:        return "STKOVF";
    case EXCEPTION_INT_DIVIDE_BY_ZERO:    return "DIV0";
    case EXCEPTION_ILLEGAL_INSTRUCTION:   return "ILL";
    case EXCEPTION_IN_PAGE_ERROR:         return "INPAGE";
    case 0xC000000Du:                     return "INVPARAM";
    case 0xC0000409u:                     return "GSFAIL";
    case 0xC0000374u:                     return "HEAPCORR";
    case 0x40000015u:                     return "ABORT";
    case 0xE06D7363u:                     return "CPPEXC";
    default:                              return "EXC";
    }
}

static const char *av_op_name(ULONG_PTR op)
{
    switch (op) {
    case 0:  return "READ";
    case 1:  return "WRITE";
    case 8:  return "DEP_EXEC";
    default: return "UNKNOWN";
    }
}

static const char *protect_str(DWORD prot)
{
    switch (prot & 0xFFu) {
    case PAGE_NOACCESS:          return "NOACCESS";
    case PAGE_READONLY:          return "R--";
    case PAGE_READWRITE:         return "RW-";
    case PAGE_WRITECOPY:         return "RWC";
    case PAGE_EXECUTE:           return "--X";
    case PAGE_EXECUTE_READ:      return "R-X";
    case PAGE_EXECUTE_READWRITE: return "RWX";
    case PAGE_EXECUTE_WRITECOPY: return "RWCX";
    default:                     return "OTHER";
    }
}

/* ---- Static-Buffered Win32 Report Writer (Zero Heap / Zero CRT FILE*) ---- */
static void bw_flush(sm5_buf_writer_t *bw)
{
    DWORD written = 0;
    if (bw->hf != INVALID_HANDLE_VALUE && bw->pos > 0) {
        if (!WriteFile(bw->hf, bw->buf, (DWORD)bw->pos, &written, NULL) ||
            written != (DWORD)bw->pos) {
            bw->write_err = 1;
        }
        bw->pos = 0;
    }
}

static void bw_write_raw(sm5_buf_writer_t *bw, const char *s, size_t n)
{
    while (n > 0) {
        size_t avail = sizeof(bw->buf) - bw->pos;
        size_t chunk = (n < avail) ? n : avail;
        memcpy(bw->buf + bw->pos, s, chunk);
        bw->pos += chunk;
        s += chunk;
        n -= chunk;
        if (bw->pos == sizeof(bw->buf))
            bw_flush(bw);
    }
}

static void bw_printf(sm5_buf_writer_t *bw, const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = _vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);
    if (n < 0 || n >= (int)sizeof(line))
        n = (int)sizeof(line) - 1;
    if (n > 0)
        bw_write_raw(bw, line, (size_t)n);
}

/* ---- Lazy DbgHelp Resolver (Never Called Under Loader Lock) ---- */
static void ensure_dbghelp_loaded(int allow_load_library)
{
    if (g_pfn_minidump)
        return;
    if (!g_hdbghelp) {
        g_hdbghelp = GetModuleHandleA("dbghelp.dll");
        if (!g_hdbghelp && allow_load_library)
            g_hdbghelp = LoadLibraryA("dbghelp.dll");
    }
    if (!g_hdbghelp)
        return;

    g_pfn_minidump    = (sm5_pfn_minidump_t)(void *)GetProcAddress(g_hdbghelp, "MiniDumpWriteDump");
    g_pfn_stackwalk   = (sm5_pfn_stackwalk64_t)(void *)GetProcAddress(g_hdbghelp, "StackWalk64");
    g_pfn_sym_ftable  = (sm5_pfn_sym_ftable_t)(void *)GetProcAddress(g_hdbghelp, "SymFunctionTableAccess64");
    g_pfn_sym_modbase = (sm5_pfn_sym_modbase_t)(void *)GetProcAddress(g_hdbghelp, "SymGetModuleBase64");
    g_pfn_sym_set_opt = (sm5_pfn_sym_set_opts_t)(void *)GetProcAddress(g_hdbghelp, "SymSetOptions");
    g_pfn_sym_init    = (sm5_pfn_sym_init_t)(void *)GetProcAddress(g_hdbghelp, "SymInitialize");
    g_pfn_sym_cleanup = (sm5_pfn_sym_cleanup_t)(void *)GetProcAddress(g_hdbghelp, "SymCleanup");
}

/* ---- Safely Decode MSVC x86 C++ Exception Type Name (0xE06D7363) ---- */
static void describe_cpp_exception(sm5_buf_writer_t *bw, const EXCEPTION_RECORD *er)
{
    uintptr_t obj_ptr, throw_info_ptr;
    uintptr_t cta_ptr = 0u, ct0_ptr = 0u, td_ptr = 0u;
    int32_t   n_types = 0;
    uint32_t  ti_buf[4];
    uint32_t  cta_buf[2];
    uint32_t  ct0_buf[2];
    char      tname[128];
    size_t    i;

    if (er->ExceptionCode != 0xE06D7363u || er->NumberParameters < 3)
        return;
    if (er->ExceptionInformation[0] != 0x19930520u)
        return;

    obj_ptr        = (uintptr_t)er->ExceptionInformation[1];
    throw_info_ptr = (uintptr_t)er->ExceptionInformation[2];
    bw_printf(bw, "C++ Throw  : obj=0x%08X throw_info=0x%08X\r\n",
              (unsigned)obj_ptr, (unsigned)throw_info_ptr);

    if (!safe_read_mem(throw_info_ptr, ti_buf, sizeof(ti_buf)))
        return;
    cta_ptr = (uintptr_t)ti_buf[3];
    if (!safe_read_mem(cta_ptr, cta_buf, sizeof(cta_buf)))
        return;
    n_types = (int32_t)cta_buf[0];
    if (n_types <= 0 || n_types > 64)
        return;
    ct0_ptr = (uintptr_t)cta_buf[1];
    if (!safe_read_mem(ct0_ptr, ct0_buf, sizeof(ct0_buf)))
        return;
    td_ptr = (uintptr_t)ct0_buf[1];
    if (!sm5_is_user_ptr(td_ptr) || UINTPTR_MAX - td_ptr < 0x09u)
        return;

    memset(tname, 0, sizeof(tname));
    for (i = 0; i + 1u < sizeof(tname); i++) {
        char ch = '\0';
        if (UINTPTR_MAX - td_ptr < 0x08u + i)
            break;
        if (!safe_read_mem(td_ptr + 0x08u + i, &ch, 1u))
            break;
        tname[i] = ch;
        if (ch == '\0')
            break;
    }
    if (tname[0])
        bw_printf(bw, "C++ Type   : %s\r\n", tname);
}

/* ---- Register Annotation (Module / Trampoline / Possible C++ VTable) ---- */
static void write_reg_line(sm5_buf_writer_t *bw, const char *name, uint32_t val)
{
    char sym[192];
    uintptr_t addr = (uintptr_t)val;
    uint32_t rva = 0u;
    uint32_t first_dw = 0u;

    if (find_mod_for_addr(addr, &rva) || sm5_hook_is_in_arena(addr)) {
        format_addr_sym(addr, sym, sizeof(sym));
        bw_printf(bw, "  %-4s = 0x%08X  -> %s\r\n", name, val, sym);
        return;
    }

    if (safe_read_mem(addr, &first_dw, sizeof(first_dw))) {
        uint32_t vft_rva = 0u;
        const sm5_mod_entry_t *vmod = find_mod_for_addr((uintptr_t)first_dw, &vft_rva);
        if (vmod && (first_dw & 3u) == 0u) {
            format_addr_sym((uintptr_t)first_dw, sym, sizeof(sym));
            bw_printf(bw, "  %-4s = 0x%08X  [*ptr=0x%08X -> %s]\r\n",
                      name, val, first_dw, sym);
            return;
        }
    }

    bw_printf(bw, "  %-4s = 0x%08X\r\n", name, val);
}

/* ---- Write Complete Human & Machine Readable Crash Report ---- */
static int write_crash_report(sm5_crash_ctx_t *ctx)
{
    sm5_buf_writer_t *bw = &g_report_bw;
    const EXCEPTION_RECORD *er = ctx->ep->ExceptionRecord;
    const CONTEXT          *cx = ctx->ep->ContextRecord;
    const sm5_exe_info_t   *exe = sm5_exe_get_info();
    char exe_path[MAX_PATH];
    char sym[192];
    MEMORYSTATUSEX ms;
    OSVERSIONINFOEXW osv;
    sm5_pfn_rtl_get_ver_t pfn_rtl_ver;
    HANDLE hf;

    hf = CreateFileA(ctx->report_path, GENERIC_WRITE, FILE_SHARE_READ,
                     NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE)
        return 0;

    bw->hf        = hf;
    bw->pos       = 0;
    bw->write_err = 0;

    exe_path[0] = '\0';
    GetModuleFileNameA(NULL, exe_path, (DWORD)sizeof(exe_path));

    /* 1. Header & Environment */
    bw_printf(bw, "================================================================================\r\n");
    bw_printf(bw, "  _sm5mod CRASH REPORT (%s)\r\n", SM5_MOD_VERSION_STR);
    bw_printf(bw, "================================================================================\r\n");
    bw_printf(bw, "Local Time : %04u-%02u-%02u %02u:%02u:%02u.%03u\r\n",
              ctx->local_time.wYear, ctx->local_time.wMonth, ctx->local_time.wDay,
              ctx->local_time.wHour, ctx->local_time.wMinute, ctx->local_time.wSecond,
              ctx->local_time.wMilliseconds);
    bw_printf(bw, "UTC Time   : %04u-%02u-%02u %02u:%02u:%02u.%03uZ  (uptime %lu.%03lu s)\r\n",
              ctx->utc_time.wYear, ctx->utc_time.wMonth, ctx->utc_time.wDay,
              ctx->utc_time.wHour, ctx->utc_time.wMinute, ctx->utc_time.wSecond,
              ctx->utc_time.wMilliseconds,
              (unsigned long)(ctx->uptime_ms / 1000u),
              (unsigned long)(ctx->uptime_ms % 1000u));
    bw_printf(bw, "Trigger    : %s\r\n", ctx->source ? ctx->source : "UNHANDLED_EXCEPTION");
    if (g_safedisc_self_debug) {
        bw_printf(bw, "Process    : PID=%lu  Crashing TID=%lu  Debugger=0 (SafeDisc ~e5.* pid=%lu)\r\n",
                  (unsigned long)GetCurrentProcessId(),
                  (unsigned long)ctx->tid,
                  (unsigned long)g_safedisc_dbg_pid);
    } else {
        bw_printf(bw, "Process    : PID=%lu  Crashing TID=%lu  Debugger=%d\r\n",
                  (unsigned long)GetCurrentProcessId(),
                  (unsigned long)ctx->tid,
                  IsDebuggerPresent() ? 1 : 0);
    }
    bw_printf(bw, "Host EXE   : %s\r\n", exe_path[0] ? exe_path : "<unknown>");
    if (exe && exe->profile) {
        bw_printf(bw, "EXE Profile: %s [%s] base=0x%08X ts=0x%08X ep=0x%06X size=0x%08X LAA=%d packed=%d CP=%u\r\n",
                  exe->profile->display_name, exe->profile->lang_tag,
                  (unsigned)exe->image_base, exe->pe_timestamp, exe->entry_rva,
                  exe->size_of_image, exe->is_laa, exe->is_packed_shell,
                  exe->profile->ansi_codepage);
    } else if (exe && exe->image_base) {
        bw_printf(bw, "EXE Profile: <unmatched> base=0x%08X ts=0x%08X ep=0x%06X size=0x%08X LAA=%d\r\n",
                  (unsigned)exe->image_base, exe->pe_timestamp, exe->entry_rva,
                  exe->size_of_image, exe->is_laa);
    }

    memset(&osv, 0, sizeof(osv));
    osv.dwOSVersionInfoSize = sizeof(osv);
    pfn_rtl_ver = (sm5_pfn_rtl_get_ver_t)(void *)GetProcAddress(
        GetModuleHandleA("ntdll.dll"), "RtlGetVersion");
    if (pfn_rtl_ver && pfn_rtl_ver(&osv) == 0) {
        bw_printf(bw, "OS Version : Windows %lu.%lu (Build %lu)\r\n",
                  (unsigned long)osv.dwMajorVersion,
                  (unsigned long)osv.dwMinorVersion,
                  (unsigned long)osv.dwBuildNumber);
    }

    memset(&ms, 0, sizeof(ms));
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        double virt_tot  = (double)ms.ullTotalVirtual / (1024.0 * 1024.0);
        double virt_free = (double)ms.ullAvailVirtual / (1024.0 * 1024.0);
        double virt_used = virt_tot - virt_free;
        double phys_free = (double)ms.ullAvailPhys / (1024.0 * 1024.0);
        double phys_tot  = (double)ms.ullTotalPhys / (1024.0 * 1024.0);
        bw_printf(bw, "Memory     : 32-bit VA used %.1f / %.1f MB (avail %.1f MB) | Phys avail %.0f / %.0f MB\r\n",
                  virt_used, virt_tot, virt_free, phys_free, phys_tot);
    }
    bw_printf(bw, "Mod State  : sm5mod.dll base=%p | hooks=%u | arena=%u B | crt_guard=%ld | nt_raise=%ld\r\n",
              (void *)g_sm5_hinst, sm5_hook_count(), (unsigned)sm5_hook_arena_used(),
              (long)g_crt_hooked, (long)g_nt_raise_hooked);

    /* 2. Exception Details */
    bw_printf(bw, "\r\n---- EXCEPTION -----------------------------------------------------------------\r\n");
    format_addr_sym((uintptr_t)er->ExceptionAddress, sym, sizeof(sym));
    bw_printf(bw, "Code       : 0x%08lX (%s)\r\n",
              (unsigned long)er->ExceptionCode, exception_code_name(er->ExceptionCode));
    bw_printf(bw, "Flags      : 0x%08lX (%s)\r\n",
              (unsigned long)er->ExceptionFlags,
              (er->ExceptionFlags & EXCEPTION_NONCONTINUABLE) ? "NONCONTINUABLE" : "CONTINUABLE");
    bw_printf(bw, "Address    : 0x%08X  %s\r\n", (unsigned)(uintptr_t)er->ExceptionAddress, sym);

    if ((er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ||
         er->ExceptionCode == EXCEPTION_IN_PAGE_ERROR) && er->NumberParameters >= 2) {
        uintptr_t target = (uintptr_t)er->ExceptionInformation[1];
        const char *hint = "user-range";
        MEMORY_BASIC_INFORMATION mbi;
        char region_info[96];

        if (target == 0u)
            hint = "NULL pointer dereference";
        else if (target < 0x10000u)
            hint = "near-NULL (likely NULL struct + offset)";
        else if (target >= 0xFFFE0000u)
            hint = "high/kernel/negative address";

        region_info[0] = '\0';
        if (VirtualQuery((LPCVOID)target, &mbi, sizeof(mbi))) {
            if (mbi.State == MEM_FREE)
                _snprintf(region_info, sizeof(region_info), "MEM_FREE");
            else if (mbi.State == MEM_RESERVE)
                _snprintf(region_info, sizeof(region_info), "MEM_RESERVE");
            else
                _snprintf(region_info, sizeof(region_info), "MEM_COMMIT %s (base=0x%08X sz=0x%X)",
                          protect_str(mbi.Protect), (unsigned)(uintptr_t)mbi.BaseAddress,
                          (unsigned)mbi.RegionSize);
            region_info[sizeof(region_info) - 1] = '\0';
        }

        bw_printf(bw, "Fault Op   : %s at 0x%08X (%s%s%s)\r\n",
                  av_op_name(er->ExceptionInformation[0]),
                  (unsigned)target, hint,
                  region_info[0] ? "; " : "", region_info);
    }
    describe_cpp_exception(bw, er);

    /* 3. CPU Registers (GPR + Flags + Segments + XMM0..7) */
    bw_printf(bw, "\r\n---- CPU REGISTERS (x86) -------------------------------------------------------\r\n");
    write_reg_line(bw, "EIP", (uint32_t)cx->Eip);
    write_reg_line(bw, "EAX", (uint32_t)cx->Eax);
    write_reg_line(bw, "EBX", (uint32_t)cx->Ebx);
    write_reg_line(bw, "ECX", (uint32_t)cx->Ecx);
    write_reg_line(bw, "EDX", (uint32_t)cx->Edx);
    write_reg_line(bw, "ESI", (uint32_t)cx->Esi);
    write_reg_line(bw, "EDI", (uint32_t)cx->Edi);
    write_reg_line(bw, "EBP", (uint32_t)cx->Ebp);
    write_reg_line(bw, "ESP", (uint32_t)cx->Esp);
    bw_printf(bw, "  EFLAGS=0x%08lX [%s%s%s%s%s%s%s%s]  CS=%04lX DS=%04lX ES=%04lX FS=%04lX GS=%04lX SS=%04lX\r\n",
              (unsigned long)cx->EFlags,
              (cx->EFlags & 0x0001u) ? "CF " : "",
              (cx->EFlags & 0x0004u) ? "PF " : "",
              (cx->EFlags & 0x0010u) ? "AF " : "",
              (cx->EFlags & 0x0040u) ? "ZF " : "",
              (cx->EFlags & 0x0080u) ? "SF " : "",
              (cx->EFlags & 0x0400u) ? "DF " : "",
              (cx->EFlags & 0x0800u) ? "OF " : "",
              (cx->EFlags & 0x0200u) ? "IF"  : "",
              (unsigned long)(cx->SegCs & 0xFFFFu),
              (unsigned long)(cx->SegDs & 0xFFFFu),
              (unsigned long)(cx->SegEs & 0xFFFFu),
              (unsigned long)(cx->SegFs & 0xFFFFu),
              (unsigned long)(cx->SegGs & 0xFFFFu),
              (unsigned long)(cx->SegSs & 0xFFFFu));

    /* Exact bitmask check: on x86 CONTEXT_EXTENDED_REGISTERS = CONTEXT_i386 | 0x20. */
    if ((cx->ContextFlags & CONTEXT_EXTENDED_REGISTERS) == CONTEXT_EXTENDED_REGISTERS) {
        const uint8_t *fx = (const uint8_t *)cx->ExtendedRegisters;
        uint32_t mxcsr = 0;
        int xi;
        memcpy(&mxcsr, fx + 24, 4);
        bw_printf(bw, "  MXCSR = 0x%08X\r\n", mxcsr);
        for (xi = 0; xi < 8; xi++) {
            uint32_t u[4];
            float    f[4];
            memcpy(u, fx + 160 + xi * 16, 16);
            memcpy(f, fx + 160 + xi * 16, 16);
            bw_printf(bw, "  XMM%d  = %08X %08X %08X %08X  (%.4g, %.4g, %.4g, %.4g)\r\n",
                      xi, u[0], u[1], u[2], u[3],
                      (double)f[0], (double)f[1], (double)f[2], (double)f[3]);
        }
    }

    /* 4. Code Bytes Around Faulting EIP (wraparound & TOCTOU safe) */
    bw_printf(bw, "\r\n---- CODE BYTES AROUND EIP (0x%08X) -----------------------------------------\r\n",
              (unsigned)cx->Eip);
    {
        uintptr_t eip = (uintptr_t)cx->Eip;
        uint32_t off;
        uint8_t b = 0;

        bw_printf(bw, "  [-16..-1]:");
        for (off = 16u; off > 0u; off--) {
            if (eip >= off && safe_read_mem(eip - off, &b, 1u))
                bw_printf(bw, " %02X", b);
            else
                bw_printf(bw, " ??");
        }
        bw_printf(bw, "\r\n  [EIP..+31]:");
        for (off = 0u; off < 32u; off++) {
            if (UINTPTR_MAX - eip >= off && safe_read_mem(eip + off, &b, 1u))
                bw_printf(bw, " %02X", b);
            else
                bw_printf(bw, " ??");
        }
        bw_printf(bw, "\r\n");
    }

    /* 5. Call Stack Trace (StackWalk64 with SymInitialize / FPO + EBP fallback) */
    bw_printf(bw, "\r\n---- CALL STACK ----------------------------------------------------------------\r\n");
    if (g_pfn_stackwalk && ctx->h_thread) {
        CONTEXT walk_ctx = *cx;
        STACKFRAME64 sf;
        HANDLE hproc = GetCurrentProcess();
        int sym_inited = 0;
        uintptr_t prev_pc = 0u;
        DWORD64   prev_frame = 0u;
        int frame;

        if (g_pfn_sym_init && er->ExceptionCode != 0xC0000374u) {
            if (g_pfn_sym_set_opt)
                g_pfn_sym_set_opt(SM5_SYMOPT_DEFERRED_LOADS | SM5_SYMOPT_NO_PUBLICS);
            sym_inited = g_pfn_sym_init(hproc, NULL, TRUE) ? 1 : 0;
        }

        memset(&sf, 0, sizeof(sf));
        sf.AddrPC.Offset    = (DWORD64)(uintptr_t)walk_ctx.Eip;
        sf.AddrPC.Mode      = AddrModeFlat;
        sf.AddrFrame.Offset = (DWORD64)(uintptr_t)walk_ctx.Ebp;
        sf.AddrFrame.Mode   = AddrModeFlat;
        sf.AddrStack.Offset = (DWORD64)(uintptr_t)walk_ctx.Esp;
        sf.AddrStack.Mode   = AddrModeFlat;

        for (frame = 0; frame < 48; frame++) {
            uintptr_t pc;
            if (!g_pfn_stackwalk(IMAGE_FILE_MACHINE_I386,
                                 hproc, ctx->h_thread,
                                 &sf, &walk_ctx, NULL,
                                 sym_inited ? g_pfn_sym_ftable : NULL,
                                 sym_inited ? g_pfn_sym_modbase : sm5_sym_get_modbase_cb,
                                 NULL)) {
                break;
            }
            pc = (uintptr_t)sf.AddrPC.Offset;
            if (pc == 0u)
                break;
            if (frame > 0 && pc == prev_pc && sf.AddrFrame.Offset == prev_frame)
                break;
            prev_pc    = pc;
            prev_frame = sf.AddrFrame.Offset;

            format_addr_sym(pc, sym, sizeof(sym));
            bw_printf(bw, "  #%02d  0x%08X  %-56s  [EBP=%08X ESP=%08X args=%08X,%08X,%08X]\r\n",
                      frame, (unsigned)pc, sym,
                      (unsigned)sf.AddrFrame.Offset,
                      (unsigned)sf.AddrStack.Offset,
                      (unsigned)sf.Params[0],
                      (unsigned)sf.Params[1],
                      (unsigned)sf.Params[2]);
            if (sf.AddrReturn.Offset == 0u)
                break;
        }

        if (sym_inited && g_pfn_sym_cleanup)
            g_pfn_sym_cleanup(hproc);
    } else {
        /* Pure EBP frame-chain fallback when DbgHelp is unavailable */
        uintptr_t pc = (uintptr_t)cx->Eip;
        uintptr_t ebp = (uintptr_t)cx->Ebp;
        int frame;
        format_addr_sym(pc, sym, sizeof(sym));
        bw_printf(bw, "  #00  0x%08X  %s\r\n", (unsigned)pc, sym);
        for (frame = 1; frame < 32; frame++) {
            uintptr_t pair[2];
            uintptr_t next_ebp, ret_pc;
            if (!safe_read_mem(ebp, pair, sizeof(pair)))
                break;
            next_ebp = pair[0];
            ret_pc   = pair[1];
            if (!ret_pc)
                break;
            format_addr_sym(ret_pc, sym, sizeof(sym));
            bw_printf(bw, "  #%02d  0x%08X  %s  [EBP=%08X]\r\n",
                      frame, (unsigned)ret_pc, sym, (unsigned)next_ebp);
            if (next_ebp <= ebp || next_ebp - ebp > 0x100000u)
                break;
            ebp = next_ebp;
        }
    }

    /* 6. Raw Stack Scan (FPO / LTCG Resilient Return-Address Hints) */
    bw_printf(bw, "\r\n---- RAW STACK SCAN (ESP=0x%08X, +0x000..+0x0FC) -----------------------------\r\n",
              (unsigned)cx->Esp);
    {
        uintptr_t esp = (uintptr_t)cx->Esp;
        uint32_t i;
        for (i = 0; i < 64u; i++) {
            uint32_t off = i * 4u;
            uint32_t val = 0u;
            if (UINTPTR_MAX - esp < off || !safe_read_mem(esp + off, &val, sizeof(val))) {
                bw_printf(bw, "  [ESP+0x%03X] <unreadable>\r\n", (unsigned)off);
                break;
            }
            if (is_code_like_addr((uintptr_t)val)) {
                format_addr_sym((uintptr_t)val, sym, sizeof(sym));
                bw_printf(bw, "  [ESP+0x%03X] 0x%08X  <-- %s\r\n",
                          (unsigned)off, val, sym);
            } else if (i < 16u) {
                bw_printf(bw, "  [ESP+0x%03X] 0x%08X\r\n", (unsigned)off, val);
            }
        }
    }

    /* 7. Recent _sm5mod Log Tail */
    bw_printf(bw, "\r\n---- RECENT _sm5mod LOG TAIL ---------------------------------------------------\r\n");
    {
        uint32_t nlines = sm5_log_copy_recent(g_recent_log_buf, sizeof(g_recent_log_buf));
        if (nlines > 0 && g_recent_log_buf[0]) {
            bw_write_raw(bw, g_recent_log_buf, strlen(g_recent_log_buf));
        } else {
            bw_printf(bw, "  (no recent log entries)\r\n");
        }
    }

    /* 8. Loaded Modules */
    {
        LONG idx = g_mod_active_idx & 1;
        LONG n   = g_mod_count[idx];
        LONG i;
        if (n > SM5_MAX_SNAP_MODS)
            n = SM5_MAX_SNAP_MODS;
        bw_printf(bw, "\r\n---- LOADED MODULES (%ld) ------------------------------------------------------\r\n",
                  (long)n);
        for (i = 0; i < n; i++) {
            bw_printf(bw, "  0x%08X - 0x%08X  (%8u B)  %-24s  %s\r\n",
                      (unsigned)g_mods[idx][i].base,
                      (unsigned)(g_mods[idx][i].base + g_mods[idx][i].size),
                      g_mods[idx][i].size,
                      g_mods[idx][i].name,
                      g_mods[idx][i].path);
        }
    }

    bw_flush(bw);
    FlushFileBuffers(hf);
    CloseHandle(hf);
    return bw->write_err ? 0 : 1;
}

/* ---- Write MiniDump With OOM Auto-Fallback ---- */
static MINIDUMP_TYPE select_minidump_flags(int dump_type)
{
    switch (dump_type) {
    case 0: /* mini */
        return (MINIDUMP_TYPE)(MiniDumpNormal |
                               MiniDumpWithThreadInfo |
                               MiniDumpWithUnloadedModules);
    case 2: /* full */
        return (MINIDUMP_TYPE)(MiniDumpWithFullMemory |
                               MiniDumpWithHandleData |
                               MiniDumpWithThreadInfo |
                               MiniDumpWithUnloadedModules |
                               MiniDumpWithFullMemoryInfo);
    case 1: /* standard (default) */
    default:
        return (MINIDUMP_TYPE)(MiniDumpWithDataSegs |
                               MiniDumpWithIndirectlyReferencedMemory |
                               MiniDumpWithThreadInfo |
                               MiniDumpWithUnloadedModules |
                               MiniDumpWithHandleData);
    }
}

static int write_crash_minidump(sm5_crash_ctx_t *ctx)
{
    MINIDUMP_EXCEPTION_INFORMATION mei;
    EXCEPTION_POINTERS safe_ep;
    EXCEPTION_RECORD   safe_er;
    CONTEXT            safe_cx;
    MINIDUMP_TYPE flags;
    LARGE_INTEGER fsz;
    HANDLE hf;
    BOOL ok;

    if (!g_pfn_minidump)
        return 0;

    hf = CreateFileA(ctx->dump_path, GENERIC_WRITE, 0, NULL,
                     CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        ctx->dump_err = GetLastError();
        return 0;
    }

    mei.ThreadId          = ctx->tid;
    mei.ExceptionPointers = ctx->ep;
    mei.ClientPointers    = FALSE;

    /* MSVC 2005 CRT fatal paths (_invoke_watson / __report_gsfailure / abort)
     * synthesize a partial stack CONTEXT (ContextFlags=0x10001, uninitialized
     * FloatSave/ExtendedRegisters and dirty upper 16 bits in segment DWORDs),
     * which can cause DbgHelp!MiniDumpWriteDump to fail with ERROR_INVALID_FUNCTION.
     * Build a clean, zero-initialized CONTEXT copy when from_crt_hook is set. */
    if (ctx->from_crt_hook && ctx->ep && ctx->ep->ExceptionRecord && ctx->ep->ContextRecord) {
        const CONTEXT *src = ctx->ep->ContextRecord;
        safe_er = *ctx->ep->ExceptionRecord;
        if (safe_er.NumberParameters > EXCEPTION_MAXIMUM_PARAMETERS)
            safe_er.NumberParameters = EXCEPTION_MAXIMUM_PARAMETERS;
        if (safe_er.ExceptionRecord && !sm5_is_user_ptr((uintptr_t)safe_er.ExceptionRecord))
            safe_er.ExceptionRecord = NULL;

        memset(&safe_cx, 0, sizeof(safe_cx));
        safe_cx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_SEGMENTS;
        safe_cx.SegGs  = src->SegGs  & 0xFFFFu;
        safe_cx.SegFs  = src->SegFs  & 0xFFFFu;
        safe_cx.SegEs  = src->SegEs  & 0xFFFFu;
        safe_cx.SegDs  = src->SegDs  & 0xFFFFu;
        safe_cx.SegCs  = src->SegCs  & 0xFFFFu;
        safe_cx.SegSs  = src->SegSs  & 0xFFFFu;
        safe_cx.Edi    = src->Edi;
        safe_cx.Esi    = src->Esi;
        safe_cx.Ebx    = src->Ebx;
        safe_cx.Edx    = src->Edx;
        safe_cx.Ecx    = src->Ecx;
        safe_cx.Eax    = src->Eax;
        safe_cx.Ebp    = src->Ebp;
        safe_cx.Eip    = src->Eip;
        safe_cx.EFlags = src->EFlags;
        safe_cx.Esp    = src->Esp;
        if ((src->ContextFlags & CONTEXT_FLOATING_POINT) == CONTEXT_FLOATING_POINT) {
            safe_cx.FloatSave = src->FloatSave;
            safe_cx.ContextFlags |= CONTEXT_FLOATING_POINT;
        }
        if ((src->ContextFlags & CONTEXT_EXTENDED_REGISTERS) == CONTEXT_EXTENDED_REGISTERS) {
            memcpy(safe_cx.ExtendedRegisters, src->ExtendedRegisters, sizeof(safe_cx.ExtendedRegisters));
            safe_cx.ContextFlags |= CONTEXT_EXTENDED_REGISTERS;
        }
        safe_ep.ExceptionRecord = &safe_er;
        safe_ep.ContextRecord   = &safe_cx;
        mei.ExceptionPointers   = &safe_ep;
    }

    ctx->dump_fallback_normal = 0;
    ctx->dump_err = 0u;
    flags = select_minidump_flags(g_diag_cfg.dump_type);
    ok = g_pfn_minidump(GetCurrentProcess(), GetCurrentProcessId(),
                        hf, flags, &mei, NULL, NULL);
    if (!ok)
        ctx->dump_err = GetLastError();
    if (!ok && flags != MiniDumpNormal) {
        /* Retry with minimal MiniDumpNormal (e.g. during 32-bit OOM). */
        SetFilePointer(hf, 0, NULL, FILE_BEGIN);
        SetEndOfFile(hf);
        ok = g_pfn_minidump(GetCurrentProcess(), GetCurrentProcessId(),
                            hf, MiniDumpNormal, &mei, NULL, NULL);
        if (ok) {
            ctx->dump_fallback_normal = 1;
            ctx->dump_err = 0u;
        } else {
            ctx->dump_err = GetLastError();
        }
    }
    if (!ok) {
        /* Last-resort fallback: omit ExceptionParam if DbgHelp rejects a synthetic
         * exception record, still preserving full thread/stack/module memory. */
        SetFilePointer(hf, 0, NULL, FILE_BEGIN);
        SetEndOfFile(hf);
        ok = g_pfn_minidump(GetCurrentProcess(), GetCurrentProcessId(),
                            hf, MiniDumpNormal, NULL, NULL, NULL);
        if (ok) {
            ctx->dump_fallback_normal = 1;
            ctx->dump_err = 0u;
        } else {
            ctx->dump_err = GetLastError();
        }
    }

    if (ok) {
        fsz.QuadPart = 0;
        if (GetFileSizeEx(hf, &fsz) && fsz.QuadPart >= 0)
            ctx->dump_bytes = (uint64_t)fsz.QuadPart;
        FlushFileBuffers(hf);
    }
    CloseHandle(hf);
    if (!ok) {
        DeleteFileA(ctx->dump_path);
        return 0;
    }
    return 1;
}

/* ---- Crash Worker Thread Body (Runs on Clean 128 KiB Stack) ---- */
static void sm5_crash_worker_body(sm5_crash_ctx_t *ctx)
{
    char dir[MAX_PATH];
    char stem[144];
    const EXCEPTION_RECORD *er = ctx->ep->ExceptionRecord;
    const CONTEXT          *cx = ctx->ep->ContextRecord;
    char fault_sym[192];
    int max_keep = g_diag_cfg.max_dumps;
    int allow_load_lib = (er->ExceptionCode != 0xC0000374u) ? 1 : 0;

    if (max_keep < 1)   max_keep = 1;
    if (max_keep > 100) max_keep = 100;

    /* Best-effort module snapshot refresh & dbghelp lazy fallback.
     * On STATUS_HEAP_CORRUPTION (0xC0000374), avoid TH32CS_SNAPMODULE when we
     * already have a cached module list (it acquires LdrpLoaderLock & allocates
     * heap); still probe ~e5.* once if SafeDisc self-debug was not cached yet. */
    if (er->ExceptionCode == 0xC0000374u && g_mod_count[g_mod_active_idx & 1] > 0) {
        if (!g_safedisc_self_debug)
            refresh_safedisc_debugger_state();
    } else {
        sm5_diag_snapshot_modules();
    }
    if (g_diag_cfg.minidump || g_diag_cfg.log_report)
        ensure_dbghelp_loaded(allow_load_lib);

    resolve_crash_dir(dir, sizeof(dir));
    ensure_dir_recursive(dir);

    _snprintf(stem, sizeof(stem), "crash_%04u%02u%02u_%02u%02u%02u_%03u_pid%lu_%s",
              ctx->local_time.wYear, ctx->local_time.wMonth, ctx->local_time.wDay,
              ctx->local_time.wHour, ctx->local_time.wMinute, ctx->local_time.wSecond,
              ctx->local_time.wMilliseconds,
              (unsigned long)GetCurrentProcessId(),
              exception_short_tag(er->ExceptionCode));
    stem[sizeof(stem) - 1] = '\0';

    _snprintf(ctx->report_path, sizeof(ctx->report_path), "%s\\%s.log", dir, stem);
    ctx->report_path[sizeof(ctx->report_path) - 1] = '\0';
    _snprintf(ctx->dump_path, sizeof(ctx->dump_path), "%s\\%s.dmp", dir, stem);
    ctx->dump_path[sizeof(ctx->dump_path) - 1] = '\0';

    /* 1. Write detailed text crash report first (survives even if dump OOMs). */
    if (g_diag_cfg.log_report)
        ctx->report_ok = write_crash_report(ctx);

    /* 2. Write MiniDump (with automatic MiniDumpNormal fallback). */
    if (g_diag_cfg.minidump)
        ctx->dump_ok = write_crash_minidump(ctx);

    /* 3. Enforce MaxDumps rotation (delete oldest files above cap). */
    prune_pattern(dir, "crash_*.dmp", max_keep);
    prune_pattern(dir, "crash_*.log", max_keep);

    /* 4. Emit concise crash summary to sm5mod.log (deadlock-safe TryEnter mode). */
    sm5_log_set_terminating();
    format_addr_sym((uintptr_t)er->ExceptionAddress, fault_sym, sizeof(fault_sym));
    SM5_LOGE("diag", "=== FATAL CRASH [%s] code=0x%08lX (%s) addr=0x%08X (%s) tid=%lu ===",
             ctx->source ? ctx->source : "UEF",
             (unsigned long)er->ExceptionCode,
             exception_code_name(er->ExceptionCode),
             (unsigned)(uintptr_t)er->ExceptionAddress,
             fault_sym,
             (unsigned long)ctx->tid);
    SM5_LOGE("diag", "EAX=%08lX EBX=%08lX ECX=%08lX EDX=%08lX ESI=%08lX EDI=%08lX EBP=%08lX ESP=%08lX EIP=%08lX",
             (unsigned long)cx->Eax, (unsigned long)cx->Ebx,
             (unsigned long)cx->Ecx, (unsigned long)cx->Edx,
             (unsigned long)cx->Esi, (unsigned long)cx->Edi,
             (unsigned long)cx->Ebp, (unsigned long)cx->Esp,
             (unsigned long)cx->Eip);
    if (ctx->report_ok)
        SM5_LOGE("diag", "Crash log written : %s", ctx->report_path);
    if (ctx->dump_ok) {
        const char *dtype = ctx->dump_fallback_normal
                                ? "mini-fallback"
                                : ((g_diag_cfg.dump_type >= 0 && g_diag_cfg.dump_type < 3)
                                       ? k_dump_type_names[g_diag_cfg.dump_type] : "standard");
        SM5_LOGE("diag", "Crash dump written: %s (%llu bytes, type=%s, cap=%d)",
                 ctx->dump_path, (unsigned long long)ctx->dump_bytes, dtype, max_keep);
    } else if (g_diag_cfg.minidump) {
        SM5_LOGE("diag", "Crash dump FAILED (dbghelp=%p err=0x%08lX)",
                 (void *)g_hdbghelp, (unsigned long)ctx->dump_err);
    }
    sm5_log_flush();
}

static DWORD WINAPI sm5_crash_worker_proc(LPVOID arg)
{
    InterlockedExchange(&g_crash_worker_tid, (LONG)GetCurrentThreadId());
    sm5_crash_worker_body((sm5_crash_ctx_t *)arg);
    InterlockedExchange(&g_crash_worker_tid, 0);
    return 0;
}

/* ---- Unified Crash Dispatcher (Keep Stack Frame Minimal for Stack Overflow!) ----
 * origin: 0 = top-level UEF, 1 = CRT fatal hook, 2 = 2nd-chance NtRaiseException */
static LONG sm5_diag_handle_crash(EXCEPTION_POINTERS *ep, const char *source, int origin)
{
    DWORD exc_code = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionCode : 0xC0000001u;
    DWORD cur_tid  = GetCurrentThreadId();
    int   is_primary = 0;

    if (!g_master_enabled || !g_diag_cfg.enable) {
        if (origin == 1 && g_pfn_real_uef) {
            SetUnhandledExceptionFilter(NULL);
            return g_pfn_real_uef(ep);
        }
        if (origin == 0 && g_prev_uef && g_prev_uef != (LPTOP_LEVEL_EXCEPTION_FILTER)0)
            return g_prev_uef(ep);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    if (InterlockedCompareExchange(&g_crash_state, 1, 0) == 0) {
        is_primary = 1;
        g_crash_exc_code = exc_code;
        InterlockedExchange(&g_crash_owner_tid, (LONG)cur_tid);

        if (ep && ep->ExceptionRecord && ep->ContextRecord) {
            HANDLE h_worker;
            DWORD  worker_tid = 0u;
            DWORD  wait_ms = (g_diag_cfg.dump_type == 2) ? 120000u : 25000u;

            memset(&g_crash_ctx, 0, sizeof(g_crash_ctx));
            g_crash_ctx.ep            = ep;
            g_crash_ctx.tid           = cur_tid;
            g_crash_ctx.source        = source;
            g_crash_ctx.from_crt_hook = (origin == 1) ? 1 : 0;
            g_crash_ctx.uptime_ms     = sm5_log_uptime_ms();
            GetLocalTime(&g_crash_ctx.local_time);
            GetSystemTime(&g_crash_ctx.utc_time);

            DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                            GetCurrentProcess(), &g_crash_ctx.h_thread,
                            THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION,
                            FALSE, 0);

            /* Spawn suspended so g_crash_worker_tid is published BEFORE the worker
             * executes DLL_THREAD_ATTACH (prevents mutual deadlock if worker faults early). */
            h_worker = CreateThread(NULL, 128u * 1024u, sm5_crash_worker_proc,
                                    &g_crash_ctx, CREATE_SUSPENDED, &worker_tid);
            if (h_worker) {
                DWORD wr;
                InterlockedExchange(&g_crash_worker_tid, (LONG)worker_tid);
                ResumeThread(h_worker);
                wr = WaitForSingleObject(h_worker, wait_ms);
                CloseHandle(h_worker);
                if (wr == WAIT_OBJECT_0) {
                    InterlockedExchange(&g_crash_worker_tid, 0);
                    if (g_crash_ctx.h_thread) {
                        CloseHandle(g_crash_ctx.h_thread);
                        g_crash_ctx.h_thread = NULL;
                    }
                }
            } else {
                if (exc_code != EXCEPTION_STACK_OVERFLOW) {
                    sm5_crash_worker_body(&g_crash_ctx);
                } else {
                    sm5_log_set_terminating();
                    SM5_LOGE("diag", "FATAL STACK_OVERFLOW (CreateThread failed; skipping deep walk)");
                    sm5_log_flush();
                }
                if (g_crash_ctx.h_thread) {
                    CloseHandle(g_crash_ctx.h_thread);
                    g_crash_ctx.h_thread = NULL;
                }
            }
        }
        InterlockedExchange(&g_crash_state, 2);
        if (g_crash_done_evt)
            SetEvent(g_crash_done_evt);
    } else {
        /* Break recursive crash inside crash worker or primary thread immediately. */
        if ((LONG)cur_tid == g_crash_worker_tid)
            ExitThread(exc_code);
        if ((LONG)cur_tid != g_crash_owner_tid && g_crash_done_evt)
            WaitForSingleObject(g_crash_done_evt, 120000u);
    }

    /* Suppress Windows Error Reporting / WER LocalDumps & game Watson dumps when
     * DisableGameDump=1 and no external developer debugger is attached
     * (SafeDisc's ~e5.* child self-debugger does not count as an external debugger). */
    if (g_diag_cfg.disable_game_dump && !is_external_debugger_attached(exc_code)) {
        if (!is_primary && (LONG)cur_tid != g_crash_owner_tid)
            Sleep(500u); /* Let primary thread terminate with primary exception code. */
        TerminateProcess(GetCurrentProcess(), g_crash_exc_code ? g_crash_exc_code : exc_code);
        return EXCEPTION_EXECUTE_HANDLER;
    }

    /* Passthrough (DisableGameDump=0 or real external debugger attached):
     * Preserve MSVC CRT invariant by clearing UEF before calling kernel32!UEF. */
    if (origin == 1 && g_pfn_real_uef) {
        SetUnhandledExceptionFilter(NULL);
        return g_pfn_real_uef(ep);
    }
    /* Only chain previous UEF filters from the primary top-level UEF invocation
     * (never from inside NtRaiseException(FirstChance=0) or on recursive re-entry). */
    if (is_primary && origin == 0) {
        if (!g_diag_cfg.disable_game_dump && g_game_cxx_uef && g_game_cxx_uef != (LPTOP_LEVEL_EXCEPTION_FILTER)0) {
            LONG rc = g_game_cxx_uef(ep);
            if (rc != EXCEPTION_CONTINUE_SEARCH)
                return rc;
        }
        if (g_prev_uef && g_prev_uef != (LPTOP_LEVEL_EXCEPTION_FILTER)0)
            return g_prev_uef(ep);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static LONG WINAPI __attribute__((force_align_arg_pointer))
sm5_uef_handler(EXCEPTION_POINTERS *ep)
{
    return sm5_diag_handle_crash(ep, "UNHANDLED_EXCEPTION", 0);
}

/* ---- Second-Chance NtRaiseException Backstop (SafeDisc ~e5.* & UEF-Clobber Proof) ----
 * When a packed SafeDisc EXE runs under its ~e5.0001 self-debugger, Windows
 * kernelbase!UnhandledExceptionFilter sees ProcessDebugPort != 0 and skips
 * SetUnhandledExceptionFilter completely. KiUserExceptionDispatcher then calls
 * ntdll!ZwRaiseException(er, cx, FirstChance=FALSE) ONLY after every VEH and
 * SEH handler on the thread has declined the exception.
 *
 * The naked gate checks [esp+12] (FirstChance):
 *   - FirstChance != 0: 3-instruction fast path (cmp/je/jmp [tramp]; 0 reg/XMM/stack touch).
 *   - FirstChance == 0: enters sm5_diag_second_chance_c for guaranteed fatal capture. */
static LONG NTAPI __attribute__((used, force_align_arg_pointer))
sm5_diag_second_chance_c(EXCEPTION_RECORD *er, CONTEXT *cx, BOOLEAN first_chance)
    __asm__("_sm5_diag_second_chance_c");

static LONG NTAPI __attribute__((used, force_align_arg_pointer))
sm5_diag_second_chance_c(EXCEPTION_RECORD *er, CONTEXT *cx, BOOLEAN first_chance)
{
    DWORD exc_code = er ? er->ExceptionCode : 0xC0000001u;
    DWORD cur_tid  = GetCurrentThreadId();
    void *orig_ptr;

    /* Break recursive crash inside our crash worker thread immediately so the
     * primary crashing thread is never deadlocked or killed prematurely. */
    if ((LONG)cur_tid == g_crash_worker_tid)
        ExitThread(exc_code);

    if (g_master_enabled && g_diag_cfg.enable && er && cx) {
        const sm5_exe_info_t *exe = sm5_exe_get_info();
        int ext_dbg = is_external_debugger_attached(exc_code);
        /* Allow early-unpack stack overflow / heap corruption on packed SafeDisc
         * shells through to the 128 KiB worker (which safely probes ~e5.*). */
        int allow_packed_unprobed = (exe && exe->is_packed_shell &&
                                     (exc_code == EXCEPTION_STACK_OVERFLOW ||
                                      exc_code == 0xC0000374u) &&
                                     !g_safedisc_self_debug) ? 1 : 0;

        if (!ext_dbg || allow_packed_unprobed) {
            if (g_crash_state != 2) {
                EXCEPTION_POINTERS ep;
                ep.ExceptionRecord = er;
                ep.ContextRecord   = cx;
                sm5_diag_handle_crash(&ep, "UNHANDLED_EXCEPTION (2nd-chance)", 2);
            } else if (g_diag_cfg.disable_game_dump && !is_external_debugger_attached(exc_code)) {
                if ((LONG)cur_tid != g_crash_owner_tid)
                    Sleep(500u);
                TerminateProcess(GetCurrentProcess(), g_crash_exc_code ? g_crash_exc_code : exc_code);
            }
        }
    }

    orig_ptr = *(void *volatile *)&g_sm5_diag_orig_nt_raise_exc;
    if (orig_ptr) {
        sm5_pfn_nt_raise_exc_t orig_fn = (sm5_pfn_nt_raise_exc_t)orig_ptr;
        return orig_fn(er, cx, first_chance);
    }
    return (LONG)0xC0000001L;
}

static void __attribute__((naked)) sm5_nt_raise_exc_stub(void)
{
    __asm__ __volatile__ (
        "cmp byte ptr [esp + 12], 0\n\t"
        "je 1f\n\t"
        "jmp dword ptr [_g_sm5_diag_orig_nt_raise_exc]\n\t"
        "1:\n\t"
        "jmp _sm5_diag_second_chance_c\n\t"
    );
}

static int install_second_chance_hook(void)
{
    HMODULE h_nt;
    uintptr_t va;
    const uint8_t *p;

    if (InterlockedCompareExchange(&g_nt_raise_hooked, 1, 0) != 0)
        return 1;

    h_nt = GetModuleHandleA("ntdll.dll");
    if (!h_nt) {
        InterlockedExchange(&g_nt_raise_hooked, 0);
        return 0;
    }
    va = (uintptr_t)(void *)GetProcAddress(h_nt, "NtRaiseException");
    if (!sm5_is_user_ptr(va)) {
        InterlockedExchange(&g_nt_raise_hooked, 0);
        return 0;
    }

    /* Verify standard 32-bit x86 / WOW64 syscall stub:
     *   +0: B8 xx xx xx xx  (mov eax, <syscall_number>)  [5 bytes]
     *   +5: BA/B9/E8/33/8D/64 (Win7/8/10/11 native x86 & WOW64 stubs) */
    p = (const uint8_t *)va;
    if (p[0] != 0xB8u ||
        (p[5] != 0xBAu && p[5] != 0xB9u && p[5] != 0xE8u &&
         p[5] != 0x33u && p[5] != 0x8Du && p[5] != 0x64u)) {
        SM5_LOGW("diag", "NtRaiseException @ 0x%08X has unexpected prologue (%02X ... %02X); skipping 2nd-chance hook",
                 (unsigned)va, p[0], p[5]);
        InterlockedExchange(&g_nt_raise_hooked, 0);
        return 0;
    }

    if (!sm5_hook_init()) {
        InterlockedExchange(&g_nt_raise_hooked, 0);
        return 0;
    }

    memcpy(g_nt_raise_orig5, p, 5u);
    /* Pass &g_sm5_diag_orig_nt_raise_exc directly so sm5_hook_install_detour
     * publishes the trampoline BEFORE writing the live jump at NtRaiseException. */
    if (!sm5_hook_install_detour(va, NULL, NULL, 5u,
                                 (void *)sm5_nt_raise_exc_stub,
                                 &g_sm5_diag_orig_nt_raise_exc,
                                 "diag.nt_raise_exception")) {
        InterlockedExchange(&g_nt_raise_hooked, 0);
        return 0;
    }

    g_nt_raise_va = va;
    __asm__ __volatile__("" ::: "memory");
    SM5_LOGD("diag", "2nd-chance NtRaiseException guard armed @ 0x%08X (tramp=%p)",
             (unsigned)va, g_sm5_diag_orig_nt_raise_exc);
    return 1;
}

static void remove_second_chance_hook(void)
{
    DWORD old_prot = 0, tmp_prot = 0;
    if (!g_nt_raise_hooked || !g_nt_raise_va)
        return;
    if (VirtualProtect((LPVOID)g_nt_raise_va, 8u, PAGE_EXECUTE_READWRITE, &old_prot)) {
        if ((g_nt_raise_va & 7u) == 0u) {
            /* Atomic 8-byte cmpxchg8b restore preserves bytes [5..7] without torn fetches. */
            volatile int64_t *dst64 = (volatile int64_t *)g_nt_raise_va;
            int64_t cur64, new64;
            uint8_t buf[8];
            do {
                cur64 = *dst64;
                memcpy(buf, &cur64, 8u);
                memcpy(buf, g_nt_raise_orig5, 5u);
                memcpy(&new64, buf, 8u);
            } while (__sync_val_compare_and_swap(dst64, cur64, new64) != cur64);
        } else {
            memcpy((void *)g_nt_raise_va, g_nt_raise_orig5, 5u);
        }
        FlushInstructionCache(GetCurrentProcess(), (LPCVOID)g_nt_raise_va, 5u);
        VirtualProtect((LPVOID)g_nt_raise_va, 8u, old_prot, &tmp_prot);
    }
    /* Intentionally keep g_sm5_diag_orig_nt_raise_exc non-NULL: the trampoline
     * arena is never freed, so any in-flight thread inside sm5_nt_raise_exc_stub
     * completes its indirect jump cleanly instead of dereferencing NULL. */
    g_nt_raise_va = 0u;
    InterlockedExchange(&g_nt_raise_hooked, 0);
}

/* ---- Game CRT Interception Hooks (7 Verified IAT Call Sites) ---- */
static LPTOP_LEVEL_EXCEPTION_FILTER WINAPI __attribute__((force_align_arg_pointer))
sm5_diag_hook_cxx_set_uef(LPTOP_LEVEL_EXCEPTION_FILTER filter)
{
    g_game_cxx_uef = filter;
    SM5_LOGD("diag", "Intercepted game CRT __CxxSetUnhandledExceptionFilter(0x%08X) -> kept sm5mod UEF",
             (unsigned)(uintptr_t)filter);
    return sm5_uef_handler;
}

static LPTOP_LEVEL_EXCEPTION_FILTER WINAPI __attribute__((force_align_arg_pointer))
sm5_diag_hook_crt_clear_uef(LPTOP_LEVEL_EXCEPTION_FILTER filter)
{
    (void)filter;
    /* Do NOT allow _invoke_watson / __report_gsfailure / abort to clear our UEF
     * before our crash handler runs. */
    return sm5_uef_handler;
}

static LONG WINAPI __attribute__((force_align_arg_pointer))
sm5_diag_hook_watson_uef(EXCEPTION_POINTERS *ep)
{
    return sm5_diag_handle_crash(ep, "CRT_INVALID_PARAMETER (_invoke_watson)", 1);
}

static LONG WINAPI __attribute__((force_align_arg_pointer))
sm5_diag_hook_gsfail_uef(EXCEPTION_POINTERS *ep)
{
    return sm5_diag_handle_crash(ep, "CRT_GS_STACK_OVERRUN (__report_gsfailure)", 1);
}

static LONG WINAPI __attribute__((force_align_arg_pointer))
sm5_diag_hook_abort_uef(EXCEPTION_POINTERS *ep)
{
    return sm5_diag_handle_crash(ep, "CRT_ABORT (abort/terminate)", 1);
}

/* ---- OS / Stack Guarantee / WER Suppression Helpers (Loader-Lock Safe) ---- */
static void ensure_thread_stack_guarantee(void)
{
    HMODULE h_k32 = GetModuleHandleA("kernel32.dll");
    if (h_k32) {
        sm5_pfn_set_stack_guar_t pfn_guar =
            (sm5_pfn_set_stack_guar_t)(void *)GetProcAddress(h_k32, "SetThreadStackGuarantee");
        if (pfn_guar) {
            ULONG guar_bytes = 32u * 1024u;
            pfn_guar(&guar_bytes);
        }
    }
}

static void apply_os_dump_suppression(void)
{
    HMODULE h_k32 = GetModuleHandleA("kernel32.dll");
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    if (h_k32) {
        sm5_pfn_wer_set_flags_t pfn_wer =
            (sm5_pfn_wer_set_flags_t)(void *)GetProcAddress(h_k32, "WerSetFlags");
        if (pfn_wer) {
            HRESULT hr = pfn_wer(SM5_WER_NO_UI | SM5_WER_DISABLE_SNAPSHOT_CRASH);
            if (FAILED(hr)) {
                /* Win7 rejects DISABLE_SNAPSHOT_CRASH (Win8.1+); fall back to NO_UI. */
                pfn_wer(SM5_WER_NO_UI);
            }
        }
    }
}

/* ---- Public Lifecycle Entry Points ---- */
void sm5_diag_install_early(const char *mod_dir)
{
    HMODULE h_k32 = GetModuleHandleA("kernel32.dll");
    if (mod_dir && mod_dir[0])
        lstrcpynA(g_early_mod_dir, mod_dir, (int)sizeof(g_early_mod_dir));

    if (!g_crash_done_evt)
        g_crash_done_evt = CreateEventA(NULL, TRUE, FALSE, NULL);

    ensure_thread_stack_guarantee();
    if (h_k32)
        g_pfn_real_uef = (sm5_pfn_uef_t)(void *)GetProcAddress(h_k32, "UnhandledExceptionFilter");

    if (!g_uef_installed) {
        LPTOP_LEVEL_EXCEPTION_FILTER prev = SetUnhandledExceptionFilter(sm5_uef_handler);
        if (prev != sm5_uef_handler)
            g_prev_uef = prev;
        g_uef_installed = 1;
    }
}

void sm5_diag_apply_early_config(int master_enabled)
{
    const sm5_exe_info_t *exe = sm5_exe_get_info();
    g_master_enabled = master_enabled ? 1 : 0;

    if (!g_master_enabled || !g_diag_cfg.enable) {
        if (g_uef_installed) {
            SetUnhandledExceptionFilter(g_prev_uef);
            g_uef_installed = 0;
        }
        return;
    }
    if (!g_uef_installed) {
        LPTOP_LEVEL_EXCEPTION_FILTER prev = SetUnhandledExceptionFilter(sm5_uef_handler);
        if (prev != sm5_uef_handler)
            g_prev_uef = prev;
        g_uef_installed = 1;
    }
    if (g_diag_cfg.disable_game_dump) {
        apply_os_dump_suppression();
    }
    /* Arm 2nd-chance NtRaiseException backstop synchronously in DllMain for
     * recognized host EXEs BEFORE packed SafeDisc shells spawn ~e5.0001
     * (ProcessDebugPort != 0 skips UEF). Unsupported EXEs stay at 0 binary patches. */
    if (exe && exe->profile) {
        install_second_chance_hook();
    }
}

void sm5_diag_disarm_second_chance(void)
{
    remove_second_chance_hook();
}

int sm5_diag_early_init(void)
{
    int hooked = 0;
    uintptr_t iat_suef = g_va.diag.iat_set_uef;
    uintptr_t iat_uef  = g_va.diag.iat_uef;

    if (!g_master_enabled || !g_diag_cfg.enable)
        return 0;
    if (InterlockedCompareExchange(&g_crt_hooked, 1, 0) != 0)
        return 0;

    if (g_va.diag.va_cxx_set_uef_call) {
        if (sm5_hook_patch_iat_call6(g_va.diag.va_cxx_set_uef_call,
                                     (void *)sm5_diag_hook_cxx_set_uef,
                                     iat_suef, "diag.cxx_set_uef"))
            hooked++;
    }
    if (g_va.diag.va_watson_clear_uef) {
        if (sm5_hook_patch_iat_call6(g_va.diag.va_watson_clear_uef,
                                     (void *)sm5_diag_hook_crt_clear_uef,
                                     iat_suef, "diag.watson_clear_uef"))
            hooked++;
    }
    if (g_va.diag.va_watson_call_uef) {
        if (sm5_hook_patch_iat_call6(g_va.diag.va_watson_call_uef,
                                     (void *)sm5_diag_hook_watson_uef,
                                     iat_uef, "diag.watson_call_uef"))
            hooked++;
    }
    if (g_va.diag.va_gsfail_clear_uef) {
        if (sm5_hook_patch_iat_call6(g_va.diag.va_gsfail_clear_uef,
                                     (void *)sm5_diag_hook_crt_clear_uef,
                                     iat_suef, "diag.gsfail_clear_uef"))
            hooked++;
    }
    if (g_va.diag.va_gsfail_call_uef) {
        if (sm5_hook_patch_iat_call6(g_va.diag.va_gsfail_call_uef,
                                     (void *)sm5_diag_hook_gsfail_uef,
                                     iat_uef, "diag.gsfail_call_uef"))
            hooked++;
    }
    if (g_va.diag.va_abort_clear_uef) {
        if (sm5_hook_patch_iat_call6(g_va.diag.va_abort_clear_uef,
                                     (void *)sm5_diag_hook_crt_clear_uef,
                                     iat_suef, "diag.abort_clear_uef"))
            hooked++;
    }
    if (g_va.diag.va_abort_call_uef) {
        if (sm5_hook_patch_iat_call6(g_va.diag.va_abort_call_uef,
                                     (void *)sm5_diag_hook_abort_uef,
                                     iat_uef, "diag.abort_call_uef"))
            hooked++;
    }

    if (hooked == 0)
        InterlockedExchange(&g_crt_hooked, 0);

    SM5_LOGI("diag", "Early CRT crash guard active (%d/7 hooks; disable_game_dump=%d)",
             hooked, g_diag_cfg.disable_game_dump);
    return hooked;
}

void sm5_diag_rearm_uef(void)
{
    LPTOP_LEVEL_EXCEPTION_FILTER prev;
    if (!g_master_enabled || !g_diag_cfg.enable)
        return;
    ensure_thread_stack_guarantee();
    prev = SetUnhandledExceptionFilter(sm5_uef_handler);
    if (prev && prev != sm5_uef_handler) {
        /* If the game CRT's __CxxSetUnhandledExceptionFilter raced ahead on a
         * packed EXE before sm5_diag_early_init() patched 0x6B83DE, remember it
         * so DisableGameDump=0 passthrough still honors the game's filter. */
        const sm5_exe_info_t *exe = sm5_exe_get_info();
        if (!g_game_cxx_uef && exe && exe->image_base && exe->size_of_image &&
            (uintptr_t)prev >= exe->image_base &&
            (uintptr_t)prev < exe->image_base + exe->size_of_image) {
            g_game_cxx_uef = prev;
        }
        SM5_LOGD("diag", "Re-armed sm5mod UEF (displaced 0x%08X)",
                 (unsigned)(uintptr_t)prev);
    }
    g_uef_installed = 1;
}

void sm5_diag_init_runtime(void)
{
    char dir[MAX_PATH];
    LONG idx;

    if (!g_master_enabled || !g_diag_cfg.enable) {
        SM5_LOGI("diag", "Crash diagnostics disabled (master=%d Crash.Enable=%d)",
                 g_master_enabled, g_diag_cfg.enable);
        return;
    }

    sm5_diag_rearm_uef();
    sm5_diag_snapshot_modules();

    if (g_diag_cfg.minidump || g_diag_cfg.log_report)
        ensure_dbghelp_loaded(1);

    resolve_crash_dir(dir, sizeof(dir));
    ensure_dir_recursive(dir);
    sm5_diag_prune_now();

    idx = g_mod_active_idx & 1;
    SM5_LOGI("diag", "Crash diagnostics ready (log=%d dump=%d[%s] max=%d disable_game_dump=%d nt_raise=%ld safedisc_dbg=%lu dir=%s mods=%ld dbghelp=%s)",
             g_diag_cfg.log_report,
             g_diag_cfg.minidump,
             (g_diag_cfg.dump_type >= 0 && g_diag_cfg.dump_type < 3)
                 ? k_dump_type_names[g_diag_cfg.dump_type] : "standard",
             g_diag_cfg.max_dumps,
             g_diag_cfg.disable_game_dump,
             (long)g_nt_raise_hooked,
             (unsigned long)g_safedisc_dbg_pid,
             dir,
             (long)g_mod_count[idx],
             g_pfn_minidump ? "ok" : "unavailable");
}

void sm5_diag_shutdown(int proc_term)
{
    if (proc_term)
        return;
    remove_second_chance_hook();
    if (g_uef_installed) {
        SetUnhandledExceptionFilter(g_prev_uef);
        g_uef_installed = 0;
    }
    if (g_crash_done_evt) {
        CloseHandle(g_crash_done_evt);
        g_crash_done_evt = NULL;
    }
    /* Never call FreeLibrary(g_hdbghelp) inside DllMain(DLL_PROCESS_DETACH)
     * to avoid loader-lock violations; simply clear function pointers. */
    g_hdbghelp        = NULL;
    g_pfn_minidump    = NULL;
    g_pfn_stackwalk   = NULL;
    g_pfn_sym_ftable  = NULL;
    g_pfn_sym_modbase = NULL;
    g_pfn_sym_set_opt = NULL;
    g_pfn_sym_init    = NULL;
    g_pfn_sym_cleanup = NULL;
}
