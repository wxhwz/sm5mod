/* ============================================================================
 * hd_io.c - Multi-Core Async I/O & LZ4 Decompression Worker Pool
 *
 * Pure CPU + File I/O workers (zero D3D9 calls on workers -> zero device mutex
 * contention). Enforces a bounded PrefetchBudgetMB sliding window so 32-bit VA
 * stays low even when prefetching 200+ texture containers.
 * ============================================================================ */
#include "hd_io.h"
#include "hd_dds.h"
#include "hd_sm5pak.h"
#include "sm5_log.h"
#include <stdlib.h>
#include <string.h>

enum {
    HD_TICKET_PENDING = 0,
    HD_TICKET_READY   = 1,
    HD_TICKET_FAILED  = 2
};

struct hd_io_ticket_s {
    volatile LONG state;
    volatile LONG ref_count;
    volatile LONG canceled;
    uint8_t      *buf;
    uint32_t      bytes;
    uint32_t      est_bytes;
};

typedef enum hd_io_job_kind_e {
    HD_JOB_PREFETCH = 1,
    HD_JOB_PROMOTE  = 2
} hd_io_job_kind_t;

typedef struct hd_io_job_s {
    struct hd_io_job_s *next;
    hd_io_job_kind_t    kind;
    hd_vfs_source_t     src;
    uint32_t            mip_skip;
    uint32_t            est_bytes;
    hd_io_ticket_t     *ticket;     /* for HD_JOB_PREFETCH */
    hd_io_promote_cb_t  promote_cb; /* for HD_JOB_PROMOTE */
    void               *promote_ctx;
} hd_io_job_t;

static CRITICAL_SECTION   g_io_cs;
static CONDITION_VARIABLE g_io_cv_jobs;
static CONDITION_VARIABLE g_io_cv_done;
static CONDITION_VARIABLE g_io_cv_budget;
static volatile LONG      g_io_ready         = 0;
static volatile LONG      g_io_shutdown_flag = 0;

static hd_io_job_t       *g_job_head         = NULL;
static hd_io_job_t       *g_job_tail         = NULL;
static uint64_t           g_inflight_bytes   = 0u;
static uint64_t           g_budget_bytes     = 64ULL * 1024ULL * 1024ULL;
static volatile LONG      g_urgent_waiters   = 0;

static HANDLE             g_workers[HD_MAX_IO_WORKERS];
static uint32_t           g_worker_count     = 0u;

static void account_inflight_sub(uint32_t bytes)
{
    if (!g_io_ready || bytes == 0u)
        return;
    EnterCriticalSection(&g_io_cs);
    if (g_inflight_bytes >= bytes)
        g_inflight_bytes -= bytes;
    else
        g_inflight_bytes = 0u;
    WakeAllConditionVariable(&g_io_cv_budget);
    LeaveCriticalSection(&g_io_cs);
}

static void ticket_dec_ref(hd_io_ticket_t *t)
{
    if (!t)
        return;
    if (InterlockedDecrement(&t->ref_count) == 0) {
        if (t->buf) {
            uint32_t sz = t->bytes;
            free(t->buf);
            t->buf = NULL;
            account_inflight_sub(sz);
        }
        free(t);
    }
}

static int decode_source_on_worker(const hd_vfs_source_t *src, uint32_t mip_skip,
                                   uint32_t worker_slot, uint8_t **out_buf, uint32_t *out_bytes)
{
    *out_buf   = NULL;
    *out_bytes = 0u;

    if (src->kind == HD_SRC_PAK_ENTRY) {
        uint32_t disk_bytes = 0u;
        if (!hd_sm5pak_read_mips(src->pak_idx, src->pak_ent_idx, mip_skip, worker_slot,
                                 out_buf, out_bytes, &disk_bytes)) {
            return 0;
        }
        InterlockedExchangeAdd64((volatile LONGLONG *)&g_hd_stats.io_bytes_read, (LONGLONG)disk_bytes);
        InterlockedExchangeAdd64((volatile LONGLONG *)&g_hd_stats.io_bytes_decoded, (LONGLONG)(*out_bytes));
        return 1;
    }

    if (src->kind == HD_SRC_DDS_FILE && src->dds_path[0]) {
        hd_dds_info_t info = src->info;
        if (!src->info_valid) {
            if (!hd_dds_probe_file(src->dds_path, &info, NULL))
                return 0;
        }
        if (!hd_dds_read_file_to_mem(src->dds_path, &info, mip_skip, out_buf, out_bytes))
            return 0;
        InterlockedExchangeAdd64((volatile LONGLONG *)&g_hd_stats.io_bytes_read, (LONGLONG)(*out_bytes));
        InterlockedExchangeAdd64((volatile LONGLONG *)&g_hd_stats.io_bytes_decoded, (LONGLONG)(*out_bytes));
        return 1;
    }

    return 0;
}

static DWORD WINAPI hd_io_worker_proc(LPVOID arg)
{
    uint32_t slot = (uint32_t)(uintptr_t)arg;

    for (;;) {
        EnterCriticalSection(&g_io_cs);
        for (;;) {
            if (!g_job_head) {
                if (g_io_shutdown_flag)
                    break;
                SleepConditionVariableCS(&g_io_cv_jobs, &g_io_cs, INFINITE);
                continue;
            }
            /* Do not pop low-priority HD_JOB_PROMOTE while over budget, so all workers
             * remain free to service urgent HD_JOB_PREFETCH inserted at g_job_head. */
            if (!g_io_shutdown_flag &&
                g_job_head->kind == HD_JOB_PROMOTE &&
                g_inflight_bytes > 0u &&
                g_inflight_bytes + g_job_head->est_bytes > g_budget_bytes) {
                SleepConditionVariableCS(&g_io_cv_budget, &g_io_cs, 50);
                continue;
            }
            break;
        }

        if (g_io_shutdown_flag && !g_job_head) {
            LeaveCriticalSection(&g_io_cs);
            break;
        }

        hd_io_job_t *job = g_job_head;
        g_job_head = job->next;
        if (!g_job_head)
            g_job_tail = NULL;

        /* Respect PrefetchBudgetMB sliding window without deadlocking urgent sync waiters. */
        while (job->kind == HD_JOB_PREFETCH &&
               g_inflight_bytes > 0u &&
               g_inflight_bytes + job->est_bytes > g_budget_bytes &&
               !g_io_shutdown_flag) {
            if (g_urgent_waiters > 0)
                break;
            if (job->ticket && job->ticket->canceled)
                break;
            SleepConditionVariableCS(&g_io_cv_budget, &g_io_cs, 50);
        }
        LeaveCriticalSection(&g_io_cs);

        if (g_io_shutdown_flag ||
            (job->kind == HD_JOB_PREFETCH && job->ticket && job->ticket->canceled)) {
            if (job->kind == HD_JOB_PREFETCH && job->ticket) {
                EnterCriticalSection(&g_io_cs);
                job->ticket->state = HD_TICKET_FAILED;
                WakeAllConditionVariable(&g_io_cv_done);
                LeaveCriticalSection(&g_io_cs);
                ticket_dec_ref(job->ticket);
            } else if (job->kind == HD_JOB_PROMOTE && job->promote_cb) {
                job->promote_cb(job->promote_ctx, NULL, 0u, 0);
            }
            free(job);
            continue;
        }

        uint8_t *buf   = NULL;
        uint32_t bytes = 0u;
        int ok = decode_source_on_worker(&job->src, job->mip_skip, slot, &buf, &bytes);
        InterlockedIncrement(&g_hd_stats.io_jobs_done);

        if (ok && buf) {
            EnterCriticalSection(&g_io_cs);
            g_inflight_bytes += bytes;
            LeaveCriticalSection(&g_io_cs);
        }

        if (job->kind == HD_JOB_PREFETCH) {
            hd_io_ticket_t *t = job->ticket;
            EnterCriticalSection(&g_io_cs);
            if (ok && buf && !t->canceled) {
                t->buf   = buf;
                t->bytes = bytes;
                t->state = HD_TICKET_READY;
                buf = NULL;
            } else {
                t->state = HD_TICKET_FAILED;
            }
            WakeAllConditionVariable(&g_io_cv_done);
            LeaveCriticalSection(&g_io_cs);

            if (buf) {
                free(buf);
                account_inflight_sub(bytes);
            }
            ticket_dec_ref(t);
        } else if (job->kind == HD_JOB_PROMOTE) {
            if (job->promote_cb) {
                job->promote_cb(job->promote_ctx, buf, bytes, ok);
            } else if (buf) {
                free(buf);
                account_inflight_sub(bytes);
            }
        }

        free(job);
    }

    return 0;
}

void hd_io_init(void)
{
    if (g_io_ready)
        return;

    hd_config_init_defaults();

    InitializeCriticalSection(&g_io_cs);
    InitializeConditionVariable(&g_io_cv_jobs);
    InitializeConditionVariable(&g_io_cv_done);
    InitializeConditionVariable(&g_io_cv_budget);
    g_io_shutdown_flag = 0;
    g_job_head         = NULL;
    g_job_tail         = NULL;
    g_inflight_bytes   = 0u;

    int budget_mb = (g_hd_cfg.prefetch_budget_mb >= 16) ? g_hd_cfg.prefetch_budget_mb : 64;
    g_budget_bytes = (uint64_t)budget_mb * 1024ULL * 1024ULL;

    int n = g_hd_cfg.io_threads;
    if (n <= 0) {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        int half = (int)(si.dwNumberOfProcessors / 2u);
        if (half < 2) half = 2;
        if (half > 4) half = 4;
        n = half;
    }
    if (n < 1) n = 1;
    if (n > (int)HD_MAX_IO_WORKERS) n = (int)HD_MAX_IO_WORKERS;

    g_io_ready     = 1;
    g_worker_count = 0u;
    for (int i = 0; i < n; i++) {
        /* Worker slots 1..N (slot 0 reserved for main/loading thread sync reads). */
        HANDLE th = CreateThread(NULL, 0, hd_io_worker_proc, (LPVOID)(uintptr_t)(i + 1), 0, NULL);
        if (th)
            g_workers[g_worker_count++] = th;
    }

    SM5_LOGI("hd_io", "worker pool started | threads=%u | prefetch_budget=%d MB",
             g_worker_count, budget_mb);
}

void hd_io_shutdown(int proc_term)
{
    if (!InterlockedCompareExchange(&g_io_ready, 0, 1))
        return;

    if (proc_term) {
        /* Never block on WaitForMultipleObjects or CriticalSections during process termination. */
        InterlockedExchange(&g_io_shutdown_flag, 1);
        return;
    }

    EnterCriticalSection(&g_io_cs);
    g_io_shutdown_flag = 1;
    WakeAllConditionVariable(&g_io_cv_jobs);
    WakeAllConditionVariable(&g_io_cv_budget);
    WakeAllConditionVariable(&g_io_cv_done);
    LeaveCriticalSection(&g_io_cs);

    int all_exited = 1;
    if (g_worker_count > 0u) {
        DWORD wr = WaitForMultipleObjects(g_worker_count, g_workers, TRUE, 3000);
        if (wr != WAIT_OBJECT_0) {
            all_exited = 0;
            SM5_LOGW("hd_io", "shutdown timed out waiting for %u worker(s) (wr=0x%08lX); skipping CS teardown",
                     g_worker_count, (unsigned long)wr);
        }
        for (uint32_t i = 0u; i < g_worker_count; i++) {
            CloseHandle(g_workers[i]);
            g_workers[i] = NULL;
        }
        g_worker_count = 0u;
    }

    if (!all_exited)
        return;

    /* Drain any unconsumed queued jobs now that all workers have exited. */
    while (g_job_head) {
        hd_io_job_t *job = g_job_head;
        g_job_head = job->next;
        if (job->kind == HD_JOB_PREFETCH && job->ticket) {
            job->ticket->state = HD_TICKET_FAILED;
            ticket_dec_ref(job->ticket);
        } else if (job->kind == HD_JOB_PROMOTE && job->promote_cb) {
            job->promote_cb(job->promote_ctx, NULL, 0u, 0);
        }
        free(job);
    }
    g_job_tail = NULL;

    DeleteCriticalSection(&g_io_cs);
}

static uint32_t estimate_job_bytes(const hd_vfs_source_t *src, uint32_t mip_skip)
{
    if (src->info_valid && src->info.mips > 0u) {
        uint32_t s = (mip_skip < src->info.mips) ? mip_skip : (src->info.mips - 1u);
        uint64_t b = hd_dds_chain_bytes(&src->info, s, src->info.mips - s);
        if (b > 0x10000000ULL)
            return 0x10000000u;
        return (uint32_t)b;
    }
    return 4u * 1024u * 1024u;
}

hd_io_ticket_t *hd_io_submit_prefetch(const hd_vfs_source_t *src, uint32_t mip_skip)
{
    if (!g_io_ready || g_worker_count == 0u || !src || src->kind == HD_SRC_NONE)
        return NULL;

    hd_io_ticket_t *t = (hd_io_ticket_t *)calloc(1, sizeof(hd_io_ticket_t));
    hd_io_job_t *job  = (hd_io_job_t *)calloc(1, sizeof(hd_io_job_t));
    if (!t || !job) {
        free(t);
        free(job);
        return NULL;
    }

    t->state     = HD_TICKET_PENDING;
    t->ref_count = 2; /* 1 for caller, 1 for worker */
    t->est_bytes = estimate_job_bytes(src, mip_skip);

    job->kind      = HD_JOB_PREFETCH;
    job->src       = *src;
    job->mip_skip  = mip_skip;
    job->est_bytes = t->est_bytes;
    job->ticket    = t;

    EnterCriticalSection(&g_io_cs);
    /* Prefetch jobs go ahead of low-priority background promotion jobs. */
    if (!g_job_head || g_job_head->kind == HD_JOB_PROMOTE) {
        job->next = g_job_head;
        g_job_head = job;
        if (!g_job_tail)
            g_job_tail = job;
    } else {
        /* Insert after last prefetch job to preserve FIFO order among prefetches. */
        hd_io_job_t *cur = g_job_head;
        while (cur->next && cur->next->kind == HD_JOB_PREFETCH)
            cur = cur->next;
        job->next = cur->next;
        cur->next = job;
        if (!job->next)
            g_job_tail = job;
    }
    WakeConditionVariable(&g_io_cv_jobs);
    WakeAllConditionVariable(&g_io_cv_budget);
    LeaveCriticalSection(&g_io_cs);

    return t;
}

int hd_io_take_prefetch(hd_io_ticket_t *t, uint8_t **out_buf, uint32_t *out_bytes)
{
    if (!t || !out_buf || !out_bytes || !g_io_ready)
        return 0;

    EnterCriticalSection(&g_io_cs);
    if (t->state == HD_TICKET_PENDING) {
        InterlockedIncrement(&g_urgent_waiters);
        WakeAllConditionVariable(&g_io_cv_budget);
        while (t->state == HD_TICKET_PENDING && !g_io_shutdown_flag)
            SleepConditionVariableCS(&g_io_cv_done, &g_io_cs, 50);
        InterlockedDecrement(&g_urgent_waiters);
    }
    int ok = (t->state == HD_TICKET_READY && t->buf != NULL);
    if (ok) {
        *out_buf   = t->buf;
        *out_bytes = t->bytes;
        t->buf     = NULL;
        t->bytes   = 0u;
    }
    LeaveCriticalSection(&g_io_cs);

    if (ok)
        InterlockedIncrement(&g_hd_stats.io_prefetch_hits);
    return ok;
}

void hd_io_release_ticket(hd_io_ticket_t *t)
{
    if (!t)
        return;
    InterlockedExchange(&t->canceled, 1);
    if (g_io_ready) {
        EnterCriticalSection(&g_io_cs);
        WakeAllConditionVariable(&g_io_cv_budget);
        LeaveCriticalSection(&g_io_cs);
    }
    ticket_dec_ref(t);
}

void hd_io_free_buf(uint8_t *buf, uint32_t bytes)
{
    if (!buf)
        return;
    free(buf);
    account_inflight_sub(bytes);
}

int hd_io_submit_promote(const hd_vfs_source_t *src, uint32_t target_mip_skip,
                         hd_io_promote_cb_t cb, void *user_ctx)
{
    if (!g_io_ready || g_worker_count == 0u || !src || src->kind == HD_SRC_NONE || !cb)
        return 0;

    hd_io_job_t *job = (hd_io_job_t *)calloc(1, sizeof(hd_io_job_t));
    if (!job)
        return 0;

    job->kind        = HD_JOB_PROMOTE;
    job->src         = *src;
    job->mip_skip    = target_mip_skip;
    job->est_bytes   = estimate_job_bytes(src, target_mip_skip);
    job->promote_cb  = cb;
    job->promote_ctx = user_ctx;

    EnterCriticalSection(&g_io_cs);
    if (g_job_tail)
        g_job_tail->next = job;
    else
        g_job_head = job;
    g_job_tail = job;
    WakeConditionVariable(&g_io_cv_jobs);
    LeaveCriticalSection(&g_io_cs);

    return 1;
}
