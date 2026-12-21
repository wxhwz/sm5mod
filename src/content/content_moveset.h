/* ============================================================================
 * content_moveset.h - SP Movesets, Extended HD Weapons, VFX & Weapon Cards
 *
 * Covers W-H1..W-H9 and W-H11..W-H21 (W-H10 BattleHeap 24MB lives in fix_engine):
 *   - 6 SP officer movesets + 18 HD weapons (VID 2000..2067)
 *   - Decoupled registration hooks for Meng Huo (or future extra officers)
 *     for weapon model/tex VIDs, wlview camera remap, charaXX_t UI pack,
 *     and Camp weapon card UV slots.
 *   - Pre-registers SP weapon SE (0xF5/0xF6) into audio_combat_mix.
 * ============================================================================ */
#ifndef SM5_CONTENT_MOVESET_H
#define SM5_CONTENT_MOVESET_H

#include "sm5_core.h"

void content_moveset_register_params(void);

/* Pre-registers load-time VFS transforms (BulletData zero-collision 266->299
 * stock restoration & Meng Huo relocation). Call BEFORE vfs_portpak_install()
 * so BulletData loaded at game boot is never missed and stock slots stay intact
 * even when EnableMovesetExt=0 or Modules.ContentPort=0. */
void content_moveset_register_vfs_transforms(void);

/* Pre-registers SP weapon SE mappings (0xF5 -> 1362, 0xF6 -> 1363, Bank 3 ext)
 * into audio_combat_mix. Call BEFORE aud_combat_mix_install(). */
void content_moveset_register_audio(void);

int  content_moveset_install(void);
int  content_moveset_is_installed(void);
/* Installs ONLY the minimal W-H20 Meng Huo bullet remap (motion_id==65 -> 266..298)
 * without enabling Yueying elemental bolts or SP movesets. Used by content_menghuo
 * when EnableMovesetExt=0 && EnableMengHuo=1 so native 299-row BulletData works safely. */
int  content_moveset_install_mh_bullet_remap_only(void);
void content_moveset_log_stats(void);

/* ---- Decoupled extension registration APIs (used by content_menghuo) ---- */

/* Map weapon model_id -> virtual LINKDATA VID for G1M and G1T loads */
void content_moveset_register_wpn_vid(int model_id, int g1m_vid, int g1t_vid);

/* Map wlview motion_id -> camera pair_idx in relocated 68-entry table */
void content_moveset_register_wlview_remap(int motion_id, int pair_idx);

/* Map charaXX_t UI entry_id -> virtual LINKDATA VID */
void content_moveset_register_chara_ui_vid(int ui_entry_id, int vid);

/* Populate extra Camp weapon card UV slots [weapon_id] = {tex, tex, x, y, w, h, tw, th} */
void content_moveset_set_camp_wpn_uv(uint32_t weapon_id, const uint16_t uv8[8]);

#endif /* SM5_CONTENT_MOVESET_H */
