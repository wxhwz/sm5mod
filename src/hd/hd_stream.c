/* ============================================================================
 * hd_stream.c - Zero-Polling Progressive Mip Promotion & Live Hot-Reload
 *
 * Replaces the legacy 50ms GetAsyncKeyState polling thread with event-driven
 * win_input WndProc hotkey callbacks and routes post-Present frame-budgeted
 * uploads through d3d_hub_reg_present().
 * ============================================================================ */
#include "hd_stream.h"
#include "hd_io.h"
#include "hd_tex.h"
#include "d3d/d3d_hub.h"
#include "platform/win_input.h"
#include "ui/ui_overlay.h"
#include "ui/ui_i18n.h"
#include "sm5_log.h"
#include <stdlib.h>
#include <string.h>

typedef struct hd_promote_item_s {
    struct hd_promote_item_s *next;
    hd_tex_slot_t            *p_slot;
    uint32_t                  gen;
    uint32_t                  target_mip_skip;
    int                       entry_id;
    uint16_t                  tex_idx;
    hd_dds_info_t             info;
    uint8_t                  *buf;
    uint32_t                  bytes;
} hd_promote_item_t;

typedef struct hd_promote_ctx_s {
    hd_tex_slot_t *p_slot;
    uint32_t       gen;
    uint32_t       target_mip_skip;
    int            entry_id;
    uint16_t       tex_idx;
    LONG           epoch;
    hd_dds_info_t  info;
} hd_promote_ctx_t;

static CRITICAL_SECTION    g_stream_cs;
static volatile LONG       g_stream_ready        = 0;
static volatile LONG       g_frame_work_pending  = 0;
static volatile LONG       g_stream_epoch        = 1;
static hd_promote_item_t  *g_ready_head          = NULL;
static hd_promote_item_t  *g_ready_tail          = NULL;
static int                 g_reload_requested    = 0;
static int                 g_toggle_requested    = 0;
static int                 g_present_registered  = 0;
static int                 g_hotkeys_registered  = 0;

static void refresh_pending_flag_locked(void)
{
    LONG has_work = (g_ready_head != NULL || g_reload_requested != 0 || g_toggle_requested != 0) ? 1 : 0;
    InterlockedExchange(&g_frame_work_pending, has_work);
}

/* Worker callback invoked by hd_io once full mip chain is decoded into memory. */
static void on_promote_decoded(void *user_ctx, uint8_t *buf, uint32_t bytes, int ok)
{
    hd_promote_ctx_t *ctx = (hd_promote_ctx_t *)user_ctx;
    hd_promote_item_t *item;

    if (!ctx) {
        if (buf)
            hd_io_free_buf(buf, bytes);
        return;
    }

    if (!ok || !buf || InterlockedCompareExchange(&g_stream_ready, 0, 0) == 0 ||
        ctx->epoch != InterlockedCompareExchange(&g_stream_epoch, 0, 0)) {
        if (buf)
            hd_io_free_buf(buf, bytes);
        free(ctx);
        return;
    }

    item = (hd_promote_item_t *)calloc(1, sizeof(hd_promote_item_t));
    if (!item) {
        hd_io_free_buf(buf, bytes);
        free(ctx);
        return;
    }

    item->p_slot          = ctx->p_slot;
    item->gen             = ctx->gen;
    item->target_mip_skip = ctx->target_mip_skip;
    item->entry_id        = ctx->entry_id;
    item->tex_idx         = ctx->tex_idx;
    item->info            = ctx->info;
    item->buf             = buf;
    item->bytes           = bytes;

    EnterCriticalSection(&g_stream_cs);
    if (InterlockedCompareExchange(&g_stream_ready, 0, 0) == 0 ||
        ctx->epoch != InterlockedCompareExchange(&g_stream_epoch, 0, 0)) {
        LeaveCriticalSection(&g_stream_cs);
        hd_io_free_buf(buf, bytes);
        free(item);
        free(ctx);
        return;
    }
    if (g_ready_tail)
        g_ready_tail->next = item;
    else
        g_ready_head = item;
    g_ready_tail = item;
    refresh_pending_flag_locked();
    LeaveCriticalSection(&g_stream_cs);

    free(ctx);
}

/* Event-driven WndProc hotkey callbacks (zero polling thread) */
static void on_hotkey_reload(void *user_ctx)
{
    (void)user_ctx;
    if (!g_hd_cfg.hot_reload)
        return;
    SM5_LOGI("hd_stream", "Hot-reload hotkey triggered -> scheduling live rescan & reload");
    hd_stream_request_hot_reload();
}

static void on_hotkey_toggle(void *user_ctx)
{
    (void)user_ctx;
    SM5_LOGI("hd_stream", "HD toggle hotkey triggered -> scheduling live HD/stock swap");
    hd_stream_request_toggle_hd();
}

/* Render-thread post-Present callback registered with d3d_hub_reg_present(). */
static void hd_stream_on_post_present(void *ksg_dev)
{
    int do_reload = 0;
    int do_toggle = 0;
    LARGE_INTEGER freq, t0, now;
    uint64_t max_bytes;
    double max_us;
    uint64_t bytes_this_frame = 0u;
    uint32_t count_this_frame = 0u;

    /* ~1 ns idle fast-path when no promotion / toggle / reload is pending */
    if (SM5_LIKELY(g_frame_work_pending == 0))
        return;
    if (InterlockedCompareExchange(&g_stream_ready, 0, 0) == 0 || !sm5_is_valid_ptr(ksg_dev))
        return;
    if (hd_ksg_is_device_lost(ksg_dev) || !hd_ksg_get_d3d9(ksg_dev))
        return;

    /* 1) Handle toggle-HD and hot-reload requests first */
    EnterCriticalSection(&g_stream_cs);
    if (g_toggle_requested) {
        g_toggle_requested = 0;
        do_toggle = 1;
    }
    if (g_reload_requested) {
        g_reload_requested = 0;
        do_reload = 1;
    }
    refresh_pending_flag_locked();
    LeaveCriticalSection(&g_stream_cs);

    if (do_toggle) {
        hd_tex_run_toggle_hd(ksg_dev);
        ui_overlay_toast(ui_i18n_ui("toast.hd_toggle", "HD Textures: Toggled HD / Vanilla"), 2.2f);
    }
    if (do_reload) {
        hd_tex_run_hot_reload(ksg_dev);
        ui_overlay_toast(ui_i18n_ui("toast.hd_hot_reload", "HD Textures: Loose overrides reloaded"), 2.4f);
    }

    /* 2) Process frame-budgeted progressive mip promotions */
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    max_bytes = (g_hd_cfg.stream_budget_mb > 0)
              ? ((uint64_t)g_hd_cfg.stream_budget_mb * 1024ULL * 1024ULL)
              : (16ULL * 1024ULL * 1024ULL);
    max_us = (g_hd_cfg.stream_budget_us > 0) ? (double)g_hd_cfg.stream_budget_us : 1500.0;

    for (;;) {
        hd_promote_item_t *item;
        double elapsed_us;

        EnterCriticalSection(&g_stream_cs);
        item = g_ready_head;
        if (item) {
            g_ready_head = item->next;
            if (!g_ready_head)
                g_ready_tail = NULL;
        }
        refresh_pending_flag_locked();
        LeaveCriticalSection(&g_stream_cs);

        if (!item)
            break;

        if (hd_tex_apply_promoted(ksg_dev, item->p_slot, item->gen,
                                  &item->info, item->target_mip_skip,
                                  item->buf, item->bytes)) {
            InterlockedIncrement(&g_hd_stats.stream_promoted);
            bytes_this_frame += item->bytes;
            count_this_frame++;
        }

        hd_io_free_buf(item->buf, item->bytes);
        free(item);

        /* Always allow at least 1 promotion per frame, then enforce MB + time budget */
        if (bytes_this_frame >= max_bytes)
            break;
        QueryPerformanceCounter(&now);
        elapsed_us = freq.QuadPart
                   ? (double)(now.QuadPart - t0.QuadPart) * 1000000.0 / (double)freq.QuadPart
                   : 0.0;
        if (elapsed_us >= max_us)
            break;
    }

    if (count_this_frame > 0u) {
        double ms;
        QueryPerformanceCounter(&now);
        ms = freq.QuadPart
           ? (double)(now.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart
           : 0.0;
        SM5_LOGD("hd_stream", "Promoted %u tex (%.2f MB) in %.2f ms (total=%ld/%ld)",
                 count_this_frame, (double)bytes_this_frame / (1024.0 * 1024.0), ms,
                 (long)g_hd_stats.stream_promoted, (long)g_hd_stats.stream_queued);
    }
}

void hd_stream_init(void)
{
    if (InterlockedCompareExchange(&g_stream_ready, 0, 0) != 0)
        return;

    hd_config_init_defaults();
    InitializeCriticalSection(&g_stream_cs);
    g_ready_head         = NULL;
    g_ready_tail         = NULL;
    g_reload_requested   = 0;
    g_toggle_requested   = 0;
    g_frame_work_pending = 0;
    InterlockedExchange(&g_stream_ready, 1);

    if (!g_hotkeys_registered) {
        win_input_register_hotkey("HD.HotReload", &g_hd_cfg.hotkey_reload, on_hotkey_reload, NULL);
        win_input_register_hotkey("HD.Toggle",    &g_hd_cfg.hotkey_toggle, on_hotkey_toggle, NULL);
        g_hotkeys_registered = 1;
    }

    if (!g_present_registered) {
        d3d_hub_present_sub_t sub;
        memset(&sub, 0, sizeof(sub));
        sub.name            = "hd_stream";
        sub.on_post_present = hd_stream_on_post_present;
        if (d3d_hub_reg_present(&sub))
            g_present_registered = 1;
        else
            SM5_LOGW("hd_stream", "Failed to register post-Present subscriber with d3d_hub");
    }

    SM5_LOGI("hd_stream",
             "Ready (zero-polling) | progressive=%d (tail<=%dpx, budget=%dMB/%dus) | hot_reload=%d | instant_toggle=%d",
             g_hd_cfg.progressive_streaming, g_hd_cfg.stream_tail_max_dim,
             g_hd_cfg.stream_budget_mb, g_hd_cfg.stream_budget_us,
             g_hd_cfg.hot_reload, g_hd_cfg.instant_toggle);
}

void hd_stream_cancel_all(void)
{
    hd_promote_item_t *it;

    if (InterlockedCompareExchange(&g_stream_ready, 0, 0) == 0)
        return;

    InterlockedIncrement(&g_stream_epoch);

    EnterCriticalSection(&g_stream_cs);
    it           = g_ready_head;
    g_ready_head = NULL;
    g_ready_tail = NULL;
    refresh_pending_flag_locked();
    LeaveCriticalSection(&g_stream_cs);

    while (it) {
        hd_promote_item_t *next = it->next;
        if (it->buf)
            hd_io_free_buf(it->buf, it->bytes);
        free(it);
        it = next;
    }
}

void hd_stream_shutdown(int proc_term)
{
    if (InterlockedCompareExchange(&g_stream_ready, 0, 0) == 0)
        return;

    InterlockedIncrement(&g_stream_epoch);
    InterlockedExchange(&g_frame_work_pending, 0);

    if (proc_term) {
        /* DLL_PROCESS_DETACH: skip locks, heap frees, and hotkey lock acquisition. */
        InterlockedExchange(&g_stream_ready, 0);
        return;
    }

    if (g_hotkeys_registered) {
        win_input_unregister_hotkey(on_hotkey_reload, NULL);
        win_input_unregister_hotkey(on_hotkey_toggle, NULL);
        g_hotkeys_registered = 0;
    }

    hd_stream_cancel_all();
    InterlockedExchange(&g_stream_ready, 0);
    DeleteCriticalSection(&g_stream_cs);
}

int hd_stream_enqueue_promote(hd_tex_slot_t *p_slot, uint32_t gen,
                              const hd_vfs_source_t *src, uint32_t target_mip_skip,
                              int entry_id, uint16_t tex_idx)
{
    hd_promote_ctx_t *ctx;

    if (InterlockedCompareExchange(&g_stream_ready, 0, 0) == 0 ||
        !p_slot || !src || !src->info_valid)
        return 0;

    ctx = (hd_promote_ctx_t *)calloc(1, sizeof(hd_promote_ctx_t));
    if (!ctx)
        return 0;

    ctx->p_slot          = p_slot;
    ctx->gen             = gen;
    ctx->target_mip_skip = target_mip_skip;
    ctx->entry_id        = entry_id;
    ctx->tex_idx         = tex_idx;
    ctx->epoch           = InterlockedCompareExchange(&g_stream_epoch, 0, 0);
    ctx->info            = src->info;

    if (!hd_io_submit_promote(src, target_mip_skip, on_promote_decoded, ctx)) {
        free(ctx);
        return 0;
    }

    InterlockedIncrement(&g_hd_stats.stream_queued);
    return 1;
}

void hd_stream_request_hot_reload(void)
{
    if (InterlockedCompareExchange(&g_stream_ready, 0, 0) == 0)
        return;
    EnterCriticalSection(&g_stream_cs);
    g_reload_requested = 1;
    refresh_pending_flag_locked();
    LeaveCriticalSection(&g_stream_cs);
}

void hd_stream_request_toggle_hd(void)
{
    if (InterlockedCompareExchange(&g_stream_ready, 0, 0) == 0)
        return;
    EnterCriticalSection(&g_stream_cs);
    g_toggle_requested = 1;
    refresh_pending_flag_locked();
    LeaveCriticalSection(&g_stream_cs);
}
