/* ============================================================================
 * audio_bgm.h - Dual-Deck Gapless BGM Engine (CBGMManager / KslStrDriver)
 * ============================================================================ */
#ifndef SM5_AUDIO_BGM_H
#define SM5_AUDIO_BGM_H

#include "sm5_core.h"

void aud_bgm_register_params(void);
int  aud_bgm_is_enabled(void);
int  aud_bgm_install(void);
void aud_bgm_shutdown(int process_terminating);

#endif /* SM5_AUDIO_BGM_H */
