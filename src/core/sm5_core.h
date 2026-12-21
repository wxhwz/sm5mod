/* ============================================================================
 * sm5_core.h - Core types, 4GB LAA pointer checks, and XMM-safe asm macros
 * ============================================================================ */
#ifndef SM5_CORE_H
#define SM5_CORE_H

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define SM5_MOD_NAME_STR     "SM5MOD"
#define SM5_MOD_VERSION_STR  "0.2.2"
#define SM5_MOD_AUTHOR_STR   "wxhwz"
#define SM5_MOD_GITHUB_URL   "https://github.com/wxhwz/sm5mod"
#define SM5_MOD_MAGIC        "SM5MOD1"

#define SM5_ARRAY_LEN(a)     (sizeof(a) / sizeof((a)[0]))
#define SM5_LIKELY(x)        __builtin_expect(!!(x), 1)
#define SM5_UNLIKELY(x)      __builtin_expect(!!(x), 0)

/* 4GB Large-Address-Aware (LAA) safe user-mode pointer check on 32-bit x86.
 * Replaces legacy < 0x7FFF0000u checks that broke above 2GB in SM5_hd_laa.exe. */
static inline int sm5_is_user_ptr(uintptr_t addr)
{
    return (addr >= 0x00010000u && addr < 0xFFFE0000u);
}

static inline int sm5_is_valid_ptr(const void *p)
{
    return sm5_is_user_ptr((uintptr_t)p);
}

/* Readable memory check (slow path only - never call in per-draw hot loops). */
static inline int sm5_is_readable(const void *p, size_t n)
{
    MEMORY_BASIC_INFORMATION mbi;
    uintptr_t cur = (uintptr_t)p;
    uintptr_t end;

    if (!sm5_is_user_ptr(cur) || n == 0)
        return 0;
    end = cur + n;
    if (end < cur || end > 0xFFFE0000u)
        return 0;

    while (cur < end) {
        uintptr_t reg_end;
        if (!VirtualQuery((LPCVOID)cur, &mbi, sizeof(mbi)))
            return 0;
        if (mbi.State != MEM_COMMIT)
            return 0;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))
            return 0;
        if (!(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                             PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                             PAGE_EXECUTE_WRITECOPY)))
            return 0;
        reg_end = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (reg_end <= cur)
            return 0;
        cur = reg_end;
    }
    return 1;
}

/* XMM0-XMM7 preservation macros for naked/inline asm stubs that call C code
 * compiled with -msse2 -mfpmath=sse.
 *
 * Use ONLY when IDA CFG + multi-level LTCG liveness analysis shows live XMM
 * registers at the hook site (or on a cold path of a pure-integer leaf whose
 * callers across multi-language EXEs may hold XMM live). On hot paths with a
 * small proven-live subset (e.g., single XMM7), save only that subset.
 * Uses unaligned movups (shorter encoding, no FP<->INT domain-crossing stall). */
#define SM5_ASM_SAVE_XMM             \
    "sub esp, 0x80\n"                \
    "movups [esp+0x00], xmm0\n"      \
    "movups [esp+0x10], xmm1\n"      \
    "movups [esp+0x20], xmm2\n"      \
    "movups [esp+0x30], xmm3\n"      \
    "movups [esp+0x40], xmm4\n"      \
    "movups [esp+0x50], xmm5\n"      \
    "movups [esp+0x60], xmm6\n"      \
    "movups [esp+0x70], xmm7\n"

#define SM5_ASM_RESTORE_XMM          \
    "movups xmm0, [esp+0x00]\n"      \
    "movups xmm1, [esp+0x10]\n"      \
    "movups xmm2, [esp+0x20]\n"      \
    "movups xmm3, [esp+0x30]\n"      \
    "movups xmm4, [esp+0x40]\n"      \
    "movups xmm5, [esp+0x50]\n"      \
    "movups xmm6, [esp+0x60]\n"      \
    "movups xmm7, [esp+0x70]\n"      \
    "add esp, 0x80\n"

/* Convert a CP_ACP ANSI path string to UTF-8 (for FFmpeg / sm5codecs.dll APIs).
 * Returns 1 on success, 0 on failure (utf8 is always NUL-terminated if utf8_cap > 0). */
static inline int sm5_ansi_to_utf8(const char *ansi, char *utf8, size_t utf8_cap)
{
    wchar_t wbuf[MAX_PATH * 2];
    int wn, u8n;
    if (!utf8 || utf8_cap == 0) return 0;
    utf8[0] = '\0';
    if (!ansi || !ansi[0]) return 0;

    wn = MultiByteToWideChar(CP_ACP, 0, ansi, -1, wbuf, (int)(sizeof(wbuf) / sizeof(wbuf[0])));
    if (wn <= 0) return 0;
    u8n = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, utf8, (int)utf8_cap, NULL, NULL);
    if (u8n <= 0) {
        utf8[0] = '\0';
        return 0;
    }
    return 1;
}

/* Global module path helpers (populated in main.c before boot) */
extern HINSTANCE g_sm5_hinst;
extern char      g_sm5_mod_dir[MAX_PATH];   /* Directory containing sm5mod.dll (no trailing slash) */
extern char      g_sm5_game_dir[MAX_PATH];  /* Directory containing host game exe (no trailing slash) */

#endif /* SM5_CORE_H */
