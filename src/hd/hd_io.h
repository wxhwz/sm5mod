/* ============================================================================
 * hd_io.h - Multi-Core Async I/O & LZ4 Decompression Worker Pool
 * ============================================================================ */
#ifndef HD_IO_H
#define HD_IO_H

#include "hd_types.h"

typedef struct hd_io_ticket_s hd_io_ticket_t;

/* Callback invoked on a worker thread once a promotion buffer is decoded.
 * Ownership contract: if `buf != NULL`, the callback takes ownership of `buf`
 * (whose `bytes` are already counted against the prefetch inflight budget) and
 * MUST release it via `hd_io_free_buf(buf, bytes)` on all code paths. */
typedef void (*hd_io_promote_cb_t)(void *user_ctx, uint8_t *buf, uint32_t bytes, int ok);

void hd_io_init(void);
void hd_io_shutdown(int proc_term);

/* Submit an async prefetch job (bounded sliding window, zero D3D9 calls on workers). */
hd_io_ticket_t *hd_io_submit_prefetch(const hd_vfs_source_t *src, uint32_t mip_skip);

/* Wait for a prefetch ticket and take ownership of decoded buffer (caller frees via hd_io_free_buf). */
int  hd_io_take_prefetch(hd_io_ticket_t *t, uint8_t **out_buf, uint32_t *out_bytes);
void hd_io_release_ticket(hd_io_ticket_t *t);
void hd_io_free_buf(uint8_t *buf, uint32_t bytes);

/* Submit background decode for progressive mip promotion. */
int  hd_io_submit_promote(const hd_vfs_source_t *src, uint32_t target_mip_skip,
                          hd_io_promote_cb_t cb, void *user_ctx);

#endif /* HD_IO_H */
