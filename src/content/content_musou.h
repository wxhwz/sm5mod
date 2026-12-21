/* ============================================================================
 * content_musou.h - 23-Slot Musou Mode, 7-Char 3D Ring, Narration & Voices
 *
 * Expands Musou Mode from 17 -> 23 campaigns (6 PS2 Special campaigns),
 * supports 7-officer 3D carousel ring, narration map/cast/72 SP voices,
 * Campaign End screen, and SP difficulty/stage unlock hooks.
 * ============================================================================ */
#ifndef SM5_CONTENT_MUSOU_H
#define SM5_CONTENT_MUSOU_H

#include "sm5_core.h"

void content_musou_register_params(void);
int  content_musou_install(void);
void content_musou_log_stats(void);

int  content_musou_is_enabled(void);
int  content_musou_is_active(void);
int  content_musou_slot_to_char(int musou_slot);
int  content_musou_char_to_slot(int char_id);

#endif /* SM5_CONTENT_MUSOU_H */
