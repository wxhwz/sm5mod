/* ============================================================================
 * sm5_diag.h - Earliest-Stage Crash Diagnostics, Rotating MiniDump &
 *              Game/WER Dump Suppression (Zero Idle Background Threads)
 * ============================================================================ */
#ifndef SM5_DIAG_H
#define SM5_DIAG_H

#include "sm5_core.h"

/* Registers [Crash] parameters into the unified sm5_param registry. */
void sm5_diag_register_params(void);

/* Loader-lock safe (called at the very start of DllMain before config load):
 * sets default crash directory, reserves main-thread stack guarantee for
 * stack-overflow survival, and installs the top-level UEF immediately. */
void sm5_diag_install_early(const char *mod_dir);

/* Loader-lock safe (called in DllMain right after config load):
 * applies SetErrorMode / WerSetFlags suppression and arms the 2nd-chance
 * ntdll!NtRaiseException backstop on recognized host EXEs (for SafeDisc ~e5.*
 * self-debugged shells & UEF displacement) if master_enabled && Crash.Enable,
 * or uninstalls UEF cleanly otherwise (strictly 0 binary patches when disabled
 * or on unsupported host EXEs). */
void sm5_diag_apply_early_config(int master_enabled);

/* Restores ntdll!NtRaiseException atomically if early boot aborts (e.g. unpack timeout). */
void sm5_diag_disarm_second_chance(void);

/* Installs the 7 verified game CRT IAT hooks (__CxxSetUnhandledExceptionFilter,
 * _invoke_watson, __report_gsfailure, abort) to prevent the game from
 * overwriting our UEF or triggering Windows Watson/WER dumps.
 * Called synchronously in DllMain (unpacked EXEs) or post-unpack in boot_thread.
 * Returns number of hooks installed. */
int  sm5_diag_early_init(void);

/* Called from boot_thread (outside loader lock): lazily loads dbghelp.dll,
 * snapshots loaded modules, ensures the crash output directory exists, and
 * prunes any excess crash dumps/logs beyond Crash.MaxDumps. */
void sm5_diag_init_runtime(void);

/* Re-asserts our UEF on top (e.g. after boot_thread / D3D9 device creation
 * in case GPU drivers or codecs touched SetUnhandledExceptionFilter). */
void sm5_diag_rearm_uef(void);

/* Refreshes the lock-free module snapshot used for crash address symbolization. */
void sm5_diag_snapshot_modules(void);

/* Prunes crash_*.dmp and crash_*.log in the active crash directory to MaxDumps. */
void sm5_diag_prune_now(void);

/* Clean shutdown on DLL_PROCESS_DETACH. */
void sm5_diag_shutdown(int proc_term);

#endif /* SM5_DIAG_H */
