/* ============================================================================
 * sm5_log.c - Thread-safe rotating file logger
 * ============================================================================ */
#include "sm5_log.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

volatile int g_sm5_log_level = SM5_LOG_INFO;

#define SM5_LOG_RING_LINES    48u
#define SM5_LOG_RING_LINE_CAP 256u

static CRITICAL_SECTION g_log_cs;
static int              g_log_cs_init     = 0;
static volatile int     g_log_terminating = 0;
static HANDLE           g_log_file        = INVALID_HANDLE_VALUE;
static DWORD            g_log_t0          = 0;
static char             g_log_last[512];
static char             g_log_ring[SM5_LOG_RING_LINES][SM5_LOG_RING_LINE_CAP];
static volatile uint32_t g_log_ring_total = 0;

static const char *level_tag(int level)
{
    switch (level) {
    case SM5_LOG_ERR:   return "ERR";
    case SM5_LOG_WARN:  return "WRN";
    case SM5_LOG_INFO:  return "INF";
    case SM5_LOG_DEBUG: return "DBG";
    default:            return "TRC";
    }
}

void sm5_log_init(const char *mod_dir)
{
    char cur_path[MAX_PATH];
    char prev_path[MAX_PATH];

    if (!g_log_cs_init) {
        InitializeCriticalSection(&g_log_cs);
        g_log_cs_init = 1;
    }
    g_log_t0 = GetTickCount();
    g_log_last[0] = '\0';
    g_log_ring_total = 0;

    if (!mod_dir || !mod_dir[0])
        return;

    _snprintf(cur_path,  sizeof(cur_path),  "%s\\sm5mod.log",      mod_dir);
    _snprintf(prev_path, sizeof(prev_path), "%s\\sm5mod.prev.log", mod_dir);
    cur_path[sizeof(cur_path) - 1]   = '\0';
    prev_path[sizeof(prev_path) - 1] = '\0';

    MoveFileExA(cur_path, prev_path, MOVEFILE_REPLACE_EXISTING);

    g_log_file = CreateFileA(cur_path, GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE,
                             NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

void sm5_log_set_terminating(void)
{
    g_log_terminating = 1;
}

void sm5_log_close(void)
{
    if (!g_log_cs_init)
        return;
    if (g_log_terminating) {
        if (!TryEnterCriticalSection(&g_log_cs))
            return;
    } else {
        EnterCriticalSection(&g_log_cs);
    }
    if (g_log_file != INVALID_HANDLE_VALUE) {
        CloseHandle(g_log_file);
        g_log_file = INVALID_HANDLE_VALUE;
    }
    LeaveCriticalSection(&g_log_cs);
}

void sm5_log_set_level(int level)
{
    if (level < SM5_LOG_ERR)   level = SM5_LOG_ERR;
    if (level > SM5_LOG_TRACE) level = SM5_LOG_TRACE;
    g_sm5_log_level = level;
}

void sm5_log_write(int level, const char *domain, const char *fmt, ...)
{
    char msg[1536];
    char line[1792];
    va_list ap;
    int mlen, llen;
    DWORD elapsed, tid, written = 0;

    if (!g_log_cs_init || g_log_file == INVALID_HANDLE_VALUE)
        return;

    va_start(ap, fmt);
    mlen = _vsnprintf(msg, sizeof(msg) - 1, fmt, ap);
    va_end(ap);
    if (mlen < 0) mlen = (int)sizeof(msg) - 1;
    msg[mlen] = '\0';

    elapsed = GetTickCount() - g_log_t0;
    tid = GetCurrentThreadId();
    llen = _snprintf(line, sizeof(line) - 3, "[%6lu.%03lu][%5lu][%s][%-8s] %s",
                     (unsigned long)(elapsed / 1000u),
                     (unsigned long)(elapsed % 1000u),
                     (unsigned long)tid,
                     level_tag(level),
                     domain ? domain : "core",
                     msg);
    if (llen < 0 || llen > (int)sizeof(line) - 3)
        llen = (int)sizeof(line) - 3;
    line[llen++] = '\r';
    line[llen++] = '\n';
    line[llen]   = '\0';

    if (g_log_terminating) {
        if (!TryEnterCriticalSection(&g_log_cs))
            return;
    } else {
        EnterCriticalSection(&g_log_cs);
    }
    lstrcpynA(g_log_last, msg, (int)sizeof(g_log_last));
    {
        uint32_t slot = g_log_ring_total % SM5_LOG_RING_LINES;
        int copy_len = (llen >= 2) ? (llen - 2) : llen;
        if (copy_len >= (int)SM5_LOG_RING_LINE_CAP)
            copy_len = (int)SM5_LOG_RING_LINE_CAP - 1;
        if (copy_len > 0)
            memcpy(g_log_ring[slot], line, (size_t)copy_len);
        g_log_ring[slot][copy_len > 0 ? copy_len : 0] = '\0';
        __asm__ __volatile__("" ::: "memory");
        g_log_ring_total++;
    }
    if (g_log_file != INVALID_HANDLE_VALUE)
        WriteFile(g_log_file, line, (DWORD)llen, &written, NULL);
    LeaveCriticalSection(&g_log_cs);
}

const char *sm5_log_last_line(void)
{
    return g_log_last;
}

void sm5_log_flush(void)
{
    if (!g_log_cs_init)
        return;
    if (!TryEnterCriticalSection(&g_log_cs))
        return;
    if (g_log_file != INVALID_HANDLE_VALUE)
        FlushFileBuffers(g_log_file);
    LeaveCriticalSection(&g_log_cs);
}

uint32_t sm5_log_copy_recent(char *out_buf, size_t out_cap)
{
    int locked = 0;
    uint32_t total, count, start, i, copied = 0;
    size_t pos = 0;

    if (!out_buf || out_cap == 0)
        return 0;
    out_buf[0] = '\0';
    if (!g_log_cs_init)
        return 0;

    /* Deadlock-safe in crash handlers: prefer lock, fall back to best-effort snapshot. */
    locked = TryEnterCriticalSection(&g_log_cs) ? 1 : 0;
    total = g_log_ring_total;
    count = (total < SM5_LOG_RING_LINES) ? total : SM5_LOG_RING_LINES;
    start = total - count;

    for (i = 0; i < count; i++) {
        const char *s = g_log_ring[(start + i) % SM5_LOG_RING_LINES];
        size_t len = strnlen(s, SM5_LOG_RING_LINE_CAP - 1u);
        if (pos + len + 3u > out_cap)
            break;
        if (len > 0) {
            memcpy(out_buf + pos, s, len);
            pos += len;
        }
        out_buf[pos++] = '\r';
        out_buf[pos++] = '\n';
        copied++;
    }
    out_buf[pos] = '\0';

    if (locked)
        LeaveCriticalSection(&g_log_cs);
    return copied;
}

DWORD sm5_log_uptime_ms(void)
{
    return g_log_t0 ? (GetTickCount() - g_log_t0) : 0u;
}
