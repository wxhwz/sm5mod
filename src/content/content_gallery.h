/* ============================================================================
 * content_gallery.h - Movie <256, 253-Slot Subtitles, 410-Slot Gallery &
 *                     43-Track BGM Sound Test
 * ============================================================================ */
#ifndef SM5_CONTENT_GALLERY_H
#define SM5_CONTENT_GALLERY_H

#include "sm5_core.h"

void content_gallery_register_params(void);
int  content_gallery_install(void);
void content_gallery_log_stats(void);

/* Decoupled officer-gallery extension helpers (used by content_menghuo) */
uint32_t *content_gallery_get_officer_order_buf(void); /* 48-slot array */
uint32_t *content_gallery_get_officer_flags_buf(void); /* 48-slot array */
void      content_gallery_set_officer_count(int max_officers); /* 41 vanilla, 42 with Meng Huo */

#endif /* SM5_CONTENT_GALLERY_H */
