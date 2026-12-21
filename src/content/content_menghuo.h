/* ============================================================================
 * content_menghuo.h - Meng Huo (cid=41) Full Playable Officer Port
 *
 * Migrated from _portmod/src/port_menghuo.c (Phase 3C).
 * Implements:
 *   - Officer #41 (Meng Huo) models, motions, 3-tier weapon tables, AI/skills
 *   - Extended 42-officer save table, camp/challenge/gallery/dictionary UI
 *   - Port-4 audio bank #67 & SE range 1343..1361 integration (via audio_combat_mix)
 *   - Moveset/gallery/save extension registration hooks
 * ============================================================================ */
#ifndef SM5_CONTENT_MENGHUO_H
#define SM5_CONTENT_MENGHUO_H

#include <stdint.h>

void content_menghuo_register_params(void);
void content_menghuo_register_audio(void);      /* Call BEFORE aud_combat_mix_install() */
void content_menghuo_register_extensions(void); /* Call BEFORE moveset/ui_save/gallery install */
void content_menghuo_install(void);
void content_menghuo_log_stats(void);

/* Lightweight read-only status snapshot for overlay diagnostics. */
typedef struct content_menghuo_status_s {
    int      enabled_cfg;
    int      active;
    int      missing_assets;
    uint32_t missing_vid;
} content_menghuo_status_t;

void content_menghuo_get_status(content_menghuo_status_t *out);

#endif /* SM5_CONTENT_MENGHUO_H */
