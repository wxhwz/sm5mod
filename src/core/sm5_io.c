/* ============================================================================
 * sm5_io.c - Thread-safe positional pread and atomic file replacement
 * ============================================================================ */
#include "sm5_io.h"
#include <stdio.h>
#include <string.h>

#define SM5_IO_EVENT_POOL_CAP 8

static CRITICAL_SECTION g_ev_cs;
static volatile LONG    g_ev_cs_ready = 0;
static HANDLE           g_ev_pool[SM5_IO_EVENT_POOL_CAP];
static int              g_ev_count    = 0;

static void ensure_ev_cs(void)
{
    if (g_ev_cs_ready == 2)
        return;
    if (InterlockedCompareExchange(&g_ev_cs_ready, 1, 0) == 0) {
        InitializeCriticalSection(&g_ev_cs);
        InterlockedExchange(&g_ev_cs_ready, 2);
    } else {
        while (g_ev_cs_ready != 2)
            Sleep(0);
    }
}

static HANDLE acquire_io_event(void)
{
    HANDLE ev = NULL;
    ensure_ev_cs();
    EnterCriticalSection(&g_ev_cs);
    if (g_ev_count > 0)
        ev = g_ev_pool[--g_ev_count];
    LeaveCriticalSection(&g_ev_cs);
    if (!ev)
        ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    return ev;
}

static void release_io_event(HANDLE ev)
{
    if (!ev)
        return;
    EnterCriticalSection(&g_ev_cs);
    if (g_ev_count < SM5_IO_EVENT_POOL_CAP) {
        g_ev_pool[g_ev_count++] = ev;
        ev = NULL;
    }
    LeaveCriticalSection(&g_ev_cs);
    if (ev)
        CloseHandle(ev);
}

int sm5_io_pread_exact(HANDLE hf, uint64_t offset, void *dst, uint32_t len)
{
    uint8_t *p = (uint8_t *)dst;
    uint32_t rem = len;

    if (hf == INVALID_HANDLE_VALUE || (!dst && len > 0u))
        return 0;

    while (rem > 0u) {
        OVERLAPPED ov;
        DWORD got = 0;
        memset(&ov, 0, sizeof(ov));
        ov.Offset     = (DWORD)(offset & 0xFFFFFFFFu);
        ov.OffsetHigh = (DWORD)(offset >> 32);
        if (!ReadFile(hf, p, rem, &got, &ov) || got == 0u)
            return 0;
        p      += got;
        offset += got;
        rem    -= got;
    }
    return 1;
}

int sm5_io_pread_overlapped_exact(HANDLE hf, uint64_t offset, void *dst, uint32_t len)
{
    uint8_t *p = (uint8_t *)dst;
    uint32_t done = 0u;
    HANDLE ev;
    int ok = 1;

    if (hf == INVALID_HANDLE_VALUE || (!dst && len > 0u))
        return 0;
    if (len == 0u)
        return 1;

    ev = acquire_io_event();
    if (!ev)
        return 0;

    while (done < len) {
        OVERLAPPED ov;
        DWORD got = 0u;
        uint64_t cur = offset + (uint64_t)done;
        uint32_t chunk = len - done;
        if (chunk > (16u * 1024u * 1024u))
            chunk = 16u * 1024u * 1024u;

        memset(&ov, 0, sizeof(ov));
        ov.Offset     = (DWORD)(cur & 0xFFFFFFFFULL);
        ov.OffsetHigh = (DWORD)(cur >> 32);
        ov.hEvent     = ev;
        ResetEvent(ev);

        if (!ReadFile(hf, p + done, chunk, &got, &ov)) {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                if (!GetOverlappedResult(hf, &ov, &got, TRUE)) {
                    ok = 0;
                    break;
                }
            } else {
                ok = 0;
                break;
            }
        }
        if (got == 0u) {
            ok = 0;
            break;
        }
        done += got;
    }

    release_io_event(ev);
    return ok;
}

void sm5_io_shutdown(int process_terminating)
{
    int i;
    if (process_terminating)
        return;
    if (g_ev_cs_ready != 2)
        return;
    EnterCriticalSection(&g_ev_cs);
    for (i = 0; i < g_ev_count; i++) {
        if (g_ev_pool[i]) {
            CloseHandle(g_ev_pool[i]);
            g_ev_pool[i] = NULL;
        }
    }
    g_ev_count = 0;
    LeaveCriticalSection(&g_ev_cs);
}

int sm5_io_write_atomic(const char *dst_path, const void *buf, uint32_t len)
{
    char tmp_path[MAX_PATH];
    HANDLE hf;
    DWORD written = 0;
    BOOL ok;

    if (!dst_path || !dst_path[0] || (!buf && len > 0u))
        return 0;

    _snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", dst_path);
    tmp_path[sizeof(tmp_path) - 1] = '\0';

    hf = CreateFileA(tmp_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                     FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE)
        return 0;

    ok = (len == 0u) ? TRUE : (WriteFile(hf, buf, len, &written, NULL) && written == len);
    if (ok)
        FlushFileBuffers(hf);
    CloseHandle(hf);

    if (!ok) {
        DeleteFileA(tmp_path);
        return 0;
    }

    if (!MoveFileExA(tmp_path, dst_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileA(tmp_path);
        return 0;
    }
    return 1;
}

int sm5_io_write_atomic_w(const wchar_t *dst_path, const void *buf, uint32_t len)
{
    wchar_t tmp_path[2 * MAX_PATH + 48];
    size_t n;
    HANDLE hf;
    DWORD written = 0;
    BOOL ok;

    if (!dst_path || !dst_path[0] || (!buf && len > 0u))
        return 0;

    n = wcslen(dst_path);
    if (n + 5u > SM5_ARRAY_LEN(tmp_path))
        return 0;
    memcpy(tmp_path, dst_path, n * sizeof(wchar_t));
    memcpy(tmp_path + n, L".tmp", 5u * sizeof(wchar_t));

    hf = CreateFileW(tmp_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                     FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE)
        return 0;

    ok = (len == 0u) ? TRUE : (WriteFile(hf, buf, len, &written, NULL) && written == len);
    if (ok)
        FlushFileBuffers(hf);
    CloseHandle(hf);

    if (!ok) {
        DeleteFileW(tmp_path);
        return 0;
    }

    if (!MoveFileExW(tmp_path, dst_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp_path);
        return 0;
    }
    return 1;
}
