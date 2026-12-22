/* ============================================================================
 * audio_voice.h - Expanded Multi-Slot Voice Engine (CVoiceManager / KslIms)
 * ============================================================================ */
#ifndef SM5_AUDIO_VOICE_H
#define SM5_AUDIO_VOICE_H

#include "sm5_core.h"

void aud_voice_register_params(void);
int  aud_voice_is_enabled(void);
int  aud_voice_install(void);
void aud_voice_shutdown(int process_terminating);

/* Phase 3 vfs_portpak integration hook: explicitly register voice_ext.bin path */
void aud_voice_set_ext_archive(const char *path);

#endif /* SM5_AUDIO_VOICE_H */
