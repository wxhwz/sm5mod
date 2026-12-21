/* ============================================================================
 * hd_stream.h - Zero-Polling Progressive Mip Promotion & Live Hot-Reload
 *
 * Uses win_input WndProc hotkey callbacks (zero background watcher threads)
 * and d3d_hub_reg_present() post-Present dispatch (~1 ns idle fast-path).
 * ============================================================================ */
#ifndef HD_STREAM_H
#define HD_STREAM_H

#include "hd_types.h"

void hd_stream_init(void);
void hd_stream_shutdown(int proc_term);

/* Cancel all queued/in-flight progressive mip promotions (e.g. on Device Reset). */
void hd_stream_cancel_all(void);

/* Enqueue async full-res decode & frame-budgeted GPU promotion for a MipTail slot. */
int  hd_stream_enqueue_promote(hd_tex_slot_t *p_slot, uint32_t gen,
                               const hd_vfs_source_t *src, uint32_t target_mip_skip,
                               int entry_id, uint16_t tex_idx);

/* Thread-safe triggers (invoked from win_input hotkeys or sm5_param actions). */
void hd_stream_request_hot_reload(void);
void hd_stream_request_toggle_hd(void);

#endif /* HD_STREAM_H */
