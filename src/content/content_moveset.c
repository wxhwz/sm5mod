/* ============================================================================
 * content_moveset.c - SP Movesets, 18 3-Tier HD Weapons, VFX & Weapon Cards
 *
 * Implements W-H1..W-H9, W-H3b, and W-H11..W-H21 (W-H10 BattleHeap 24MB is in
 * fix_engine.c):
 *   - W-H1/W-H2: Route 6 SP x 3 tiers (18 model_ids) + registered extra weapons
 *                to virtual LINKDATA VIDs (2000..2017 G1M, 2050..2067 G1T).
 *   - W-H3/W-H3b: Yueying bladebow volley fan-spread & Renbu-3 count=2 fix.
 *   - W-H4:      Pelvis/heel height & motion-base char index fix (Zhang He & Yueying).
 *   - W-H5:      CameraMgr_GetWlviewCamera -> 68 PS3 cameras + extensible remap.
 *   - W-H6:      18 official PS2 Special TW Big5 weapon names in .data table.
 *   - W-H7:      charaXX_t.lzp UI pack routing (VID 2100..2105) + extensible remap.
 *   - W-H8:      Relocate RVG_CampWeaponCardUvTable_R244 (174 x 16B) -> #39 tex[46..52].
 *   - W-H9:      Defensive NULL guard around RG_CModelDataMgr_NotifyModelEntries_R80.
 *   - W-H11..W-H18: Ling Tong 3-section staff multi-bone/hitbox/trail/prop + SyncWeaponAnims.
 *   - W-H19..W-H21: Yueying Bullet 42 grapple whitelist, elemental bolts (257..265), effg1e[106].
 * ============================================================================ */
#include "content_moveset.h"
#include "sm5_va.h"
#include "sm5_exe_profile.h"
#include "content_common.h"
#include "content_i18n.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "vfs/vfs_portpak.h"
#include "vfs/vfs_dispatch.h"
#include "audio/audio_combat_mix.h"
#include <stdlib.h>
#include <string.h>

#define MOVESET_MAX_WPN_REG     32u
#define MOVESET_MAX_WLVIEW_REG  16u
#define MOVESET_MAX_CHARA_REG   16u

typedef struct wpn_vid_entry_s {
    int model_id;
    int g1m_vid;
    int g1t_vid;
} wpn_vid_entry_t;

typedef struct int_pair_s {
    int key;
    int val;
} int_pair_t;

/* ---- Config & Stats ---- */
static int g_cfg_enable    = 1;
static int g_installed     = 0;
static int g_w20_installed = 0;

static volatile LONG g_stat_wpn_model_hits = 0;
static volatile LONG g_stat_wpn_tex_hits   = 0;
static volatile LONG g_stat_wlview_hits    = 0;
static volatile LONG g_stat_chara_ui_hits  = 0;
static volatile LONG g_stat_null_mdl_guard = 0;
static volatile LONG g_stat_yy_elem_remaps __attribute__((used)) = 0;
static volatile LONG g_stat_mh_bullet_remaps __attribute__((used)) = 0;

/* ---- Meng Huo Zero-Collision BulletData Relocation (266 -> 299 rows) ----
 * Legacy _portmod/packs/movesets_hd.portpak packed Meng Huo's 33 PS3 bullets into
 * <240 PC BulletData slots, inadvertently colliding with 6 engine-hardcoded bullets:
 *   #7  (Tiger Chariot / Flame Turret, RG_CBulletAimEntry_Update_R154 -> overwritten
 *        with PS3[258] f40=0x111 dur=255 [10,000 frames], causing 0 damage & filling
 *        all 100 CBullet slots in ~17s, blocking Meng Huo's Musou shockwaves/VFX!),
 *   #8  (Fire Arrows, 0x51E4E2 / 0x51F720),
 *   #10 (Heavy Fire Arrows / Crossbow Fire, 0x51E4F0),
 *   #18 (Sun Shangxiang / Huang Zhong Renbu-inf Bow Arrows, 0x51FB00),
 *   #20 (Sun Shangxiang / Huang Zhong Musou Bow Arrows, 0x51FB00 -> 10,000f leak),
 *   #81 (RG_BattleSim_SpawnVolleyEffect_R167, 0x520E5A -> 10,000f leak).
 * At BulletData load time (once at game boot, 0 ns/frame), we restore all 33
 * legacy slots from stock LINKDATA_*.BIN and relocate Meng Huo's 33 rows to 266..298,
 * then remap motion_id==65 bullets via W-H20 (g_mh_bullet_remap_lut). */
#define BULLET_ROW_BYTES        96u
#define BULLET_STOCK_ROWS       256u
#define BULLET_LEGACY_MOD_ROWS  266u
#define BULLET_MH_COUNT         33u
#define BULLET_MH_RELOC_BASE    266u
#define BULLET_MH_SLOT7_IDX     6u   /* index of legacy slot #7 in k_mh_legacy_bullet_slots */
#define BULLET_MH_RELOC_SLOT7   (BULLET_MH_RELOC_BASE + BULLET_MH_SLOT7_IDX) /* 272 (PS3[258]) */
#define BULLET_EXPANDED_ROWS    (BULLET_MH_RELOC_BASE + BULLET_MH_COUNT)     /* 299 */

static const uint8_t k_mh_legacy_bullet_slots[BULLET_MH_COUNT] = {
    204u, 208u, 228u, 229u, 231u, 234u,
      7u,   8u,  10u,  11u,  18u,  20u,  28u,  57u,  81u,  84u,
    115u, 116u, 119u, 120u, 121u, 131u, 140u, 149u, 156u, 168u,
    173u, 174u, 178u, 198u, 199u, 200u, 202u
};

static uint16_t     g_mh_bullet_remap_lut[256] __attribute__((used));
static volatile int g_mh_bullet_reloc_active   __attribute__((used)) = 0;
static volatile int g_w20_yy_enabled           __attribute__((used)) = 0;

/* ---- Extensible Registries (Meng Huo or future extra officers) ---- */
static wpn_vid_entry_t g_wpn_vids[MOVESET_MAX_WPN_REG];
static uint32_t        g_wpn_vid_count = 0;

static int_pair_t      g_wlview_remaps[MOVESET_MAX_WLVIEW_REG];
static uint32_t        g_wlview_remap_count = 0;

static int_pair_t      g_chara_ui_vids[MOVESET_MAX_CHARA_REG];
static uint32_t        g_chara_ui_count = 0;

/* ---- Relocated Camp Weapon Card UV Table (174 x 16B = 2,784 B) ---- */
static uint16_t g_camp_wpn_uv_174[174][8];
static uint8_t  g_camp_uv_custom_mask[174];
static uint16_t g_camp_uv_custom_val[174][8];

/* ---- Trampolines & Runtime VA Mirrors for Assembly Stubs (zero hardcoded VAs) ---- */
static void     *g_tramp_map_wpn_model       __attribute__((used)) = NULL;
static void     *g_tramp_map_wpn_tex         __attribute__((used)) = NULL;
static uintptr_t g_orig_notify_model_ent     __attribute__((used)) = 0u;
static uintptr_t g_orig_load_ui_pack_p1      = 0u;
static uintptr_t g_orig_load_ui_pack_p2      = 0u;

static uint32_t g_va_w11_resume   __attribute__((used)) = 0u;
static uint32_t g_va_w11_skip     __attribute__((used)) = 0u;
static uint32_t g_va_w12_resume   __attribute__((used)) = 0u;
static uint32_t g_va_w12_skip     __attribute__((used)) = 0u;
static uint32_t g_fn_w14_get_mat  __attribute__((used)) = 0u;
static uint32_t g_va_w14_resume   __attribute__((used)) = 0u;
static uint32_t g_va_w14_skip     __attribute__((used)) = 0u;
static uint32_t g_va_w15_resume   __attribute__((used)) = 0u;
static uint32_t g_va_w15_normal   __attribute__((used)) = 0u;
static uint32_t g_va_w15_done     __attribute__((used)) = 0u;
static uint32_t g_va_w16_resume   __attribute__((used)) = 0u;
static uint32_t g_va_w16_normal   __attribute__((used)) = 0u;
static uint32_t g_va_w16_done     __attribute__((used)) = 0u;
static uint32_t g_va_w17_resume   __attribute__((used)) = 0u;
static uint32_t g_va_w17_normal   __attribute__((used)) = 0u;
static uint32_t g_va_w17_done     __attribute__((used)) = 0u;
static uint32_t g_va_w18_resume   __attribute__((used)) = 0u;
static uint32_t g_va_w19_resume   __attribute__((used)) = 0u;
static uint32_t g_va_w19_skip     __attribute__((used)) = 0u;
static uint32_t g_fn_w20_get_elem __attribute__((used)) = 0u;
static uint32_t g_fn_w20_get_bul  __attribute__((used)) = 0u;
static uint32_t g_va_w20_resume   __attribute__((used)) = 0u;

static const uint32_t k_ms_f_sign_mask[4] __attribute__((used, aligned(16))) = {
    0x80000000u, 0u, 0u, 0u
};

/* ---- Assembly Stub Declarations ---- */
extern void sm5_detour_map_wpn_model(void);
extern void sm5_detour_map_wpn_tex(void);
extern void sm5_inline_wlview_remap(void);
extern void sm5_guard_notify_model_entries(void);
extern void sm5_ms_stub_lt_multibone(void);
extern void sm5_ms_stub_lt_setup_hitbox(void);
extern void sm5_ms_stub_lt_resolve_src_bone(void);
extern void sm5_ms_stub_lt_cache_bone_mat(void);
extern void sm5_ms_stub_lt_melee_prop_dmg(void);
extern void sm5_ms_stub_lt_melee_hit(void);
extern void sm5_ms_stub_lt_weapon_trail(void);
extern void sm5_ms_stub_sp_sync_wpn_anims(void);
extern void sm5_ms_stub_yy_grapple_whitelist(void);
extern void sm5_ms_stub_yy_elem_bullet(void);
extern void sm5_ms_inline_bullet_aux_eff(void);

/* ---- Decoupled Extension Registration APIs ---- */

void content_moveset_register_wpn_vid(int model_id, int g1m_vid, int g1t_vid)
{
    for (uint32_t i = 0; i < g_wpn_vid_count; ++i) {
        if (g_wpn_vids[i].model_id == model_id) {
            g_wpn_vids[i].g1m_vid = g1m_vid;
            g_wpn_vids[i].g1t_vid = g1t_vid;
            return;
        }
    }
    if (g_wpn_vid_count < MOVESET_MAX_WPN_REG) {
        g_wpn_vids[g_wpn_vid_count].model_id = model_id;
        g_wpn_vids[g_wpn_vid_count].g1m_vid  = g1m_vid;
        g_wpn_vids[g_wpn_vid_count].g1t_vid  = g1t_vid;
        g_wpn_vid_count++;
    }
}

void content_moveset_register_wlview_remap(int motion_id, int pair_idx)
{
    for (uint32_t i = 0; i < g_wlview_remap_count; ++i) {
        if (g_wlview_remaps[i].key == motion_id) {
            g_wlview_remaps[i].val = pair_idx;
            return;
        }
    }
    if (g_wlview_remap_count < MOVESET_MAX_WLVIEW_REG) {
        g_wlview_remaps[g_wlview_remap_count].key = motion_id;
        g_wlview_remaps[g_wlview_remap_count].val = pair_idx;
        g_wlview_remap_count++;
    }
}

void content_moveset_register_chara_ui_vid(int ui_entry_id, int vid)
{
    for (uint32_t i = 0; i < g_chara_ui_count; ++i) {
        if (g_chara_ui_vids[i].key == ui_entry_id) {
            g_chara_ui_vids[i].val = vid;
            return;
        }
    }
    if (g_chara_ui_count < MOVESET_MAX_CHARA_REG) {
        g_chara_ui_vids[g_chara_ui_count].key = ui_entry_id;
        g_chara_ui_vids[g_chara_ui_count].val = vid;
        g_chara_ui_count++;
    }
}

void content_moveset_set_camp_wpn_uv(uint32_t weapon_id, const uint16_t uv8[8])
{
    if (weapon_id >= 174u || !uv8) return;
    memcpy(g_camp_uv_custom_val[weapon_id], uv8, 16u);
    g_camp_uv_custom_mask[weapon_id] = 1u;
    if (g_installed) {
        memcpy(g_camp_wpn_uv_174[weapon_id], uv8, 16u);
    }
}

/* ---- Params & Audio Pre-Registration ---- */

static const sm5_param_t k_moveset_params[] = {
    { "Content", "EnableMovesetExt", "SM5PORT_MOVESET", "SP Movesets & HD Weapons",
      "Enable 6 SP officer movesets, 18 HD weapons (VID 2000..2067), VFX & weapon cards",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_enable, 0, 1, 0, 1, 1,
      NULL, NULL, 0, NULL, NULL, NULL },
};

void content_moveset_register_params(void)
{
    sm5_param_register_list(k_moveset_params, SM5_ARRAY_LEN(k_moveset_params));
}

void content_moveset_register_audio(void)
{
    if (!g_cfg_enable) return;
    /* Zhang He claws (0xF5 -> SE 1362) & Yueying bladebow (0xF6 -> SE 1363) in extended Bank 3 */
    aud_combat_mix_register_action_se(0xF5u, 1362u);
    aud_combat_mix_register_action_se(0xF6u, 1363u);
    aud_combat_mix_require_bank3_ext();
}

/* ---- W-H1 / W-H2: 18 SP weapon model_id -> virtual slot 0..17 ---- */
static int sp_weapon_slot_from_model_id(int mid)
{
    if (mid >= 63 && mid <= 65)   return (mid - 63);      /* Zhang He: 0..2  */
    if (mid >= 69 && mid <= 71)   return 3 + (mid - 69);  /* Cao Pi:   3..5  */
    if (mid >= 72 && mid <= 74)   return 6 + (mid - 72);  /* TaishiCi: 6..8  */
    if (mid >= 84 && mid <= 86)   return 9 + (mid - 84);  /* LingTong: 9..11 */
    if (mid >= 93 && mid <= 95)   return 12 + (mid - 93); /* Ma Chao: 12..14 */
    if (mid >= 123 && mid <= 125) return 15 + (mid - 123);/* Yueying: 15..17 */
    return -1;
}

int __cdecl __attribute__((used)) sm5_moveset_map_wpn_model_c(int model_id)
{
    for (uint32_t i = 0; i < g_wpn_vid_count; ++i) {
        if (g_wpn_vids[i].model_id == model_id && g_wpn_vids[i].g1m_vid >= 0) {
            uint32_t vid = (uint32_t)g_wpn_vids[i].g1m_vid;
            if (vfs_portpak_has_entry(vid, NULL)) {
                InterlockedIncrement(&g_stat_wpn_model_hits);
                SM5_LOGD("moveset", "moveset[W-H1]: ext weapon G1M model_id=%d -> VID %u", model_id, vid);
                return (int)vid;
            }
        }
    }
    int slot = sp_weapon_slot_from_model_id(model_id);
    if (slot < 0) return -1;
    uint32_t vid = 2000u + (uint32_t)slot;
    InterlockedIncrement(&g_stat_wpn_model_hits);
    SM5_LOGD("moveset", "moveset[W-H1]: weapon G1M model_id=%d -> VID %u", model_id, vid);
    return (int)vid;
}

int __cdecl __attribute__((used)) sm5_moveset_map_wpn_tex_c(int tex_key)
{
    for (uint32_t i = 0; i < g_wpn_vid_count; ++i) {
        if (g_wpn_vids[i].model_id == tex_key && g_wpn_vids[i].g1t_vid >= 0) {
            uint32_t vid = (uint32_t)g_wpn_vids[i].g1t_vid;
            if (vfs_portpak_has_entry(vid, NULL)) {
                InterlockedIncrement(&g_stat_wpn_tex_hits);
                SM5_LOGD("moveset", "moveset[W-H2]: ext weapon G1T tex_key=%d -> VID %u", tex_key, vid);
                return (int)vid;
            }
        }
    }
    int slot = sp_weapon_slot_from_model_id(tex_key);
    if (slot < 0) return -1;
    uint32_t vid = 2050u + (uint32_t)slot;
    InterlockedIncrement(&g_stat_wpn_tex_hits);
    SM5_LOGD("moveset", "moveset[W-H2]: weapon G1T tex_key=%d -> VID %u", tex_key, vid);
    return (int)vid;
}

/* ---- W-H5: 48-char -> PS3 68-camera wlview pair index (0..32) ---- */
static const uint8_t k_wlview_pair_48[48] = {
    /*  0.. 7 */  0,  1,  2,  3,  4,  5,  6,  7,
    /*  8..15 */  8,  9, 10, 11, 12, 13, 14, 15,
    /* 16..23 */ 16, 31, 28, 30, 17, 30, 18, 19,
    /* 24..31 */ 30, 31, 28, 20, 29, 27, 21, 28,
    /* 32..39 */ 31, 22, 23, 24, 27, 25, 15,  0,
    /* 40..47 */ 26, 27, 28, 29, 30, 31,  0, 32
};

uint32_t __cdecl __attribute__((used)) sm5_moveset_map_wlview_c(uint32_t motion_id)
{
    uint32_t pair = (motion_id < 48u) ? (uint32_t)k_wlview_pair_48[motion_id] : 0u;
    for (uint32_t i = 0; i < g_wlview_remap_count; ++i) {
        if ((uint32_t)g_wlview_remaps[i].key == motion_id) {
            pair = (uint32_t)g_wlview_remaps[i].val;
            break;
        }
    }
    InterlockedIncrement(&g_stat_wlview_hits);
    SM5_LOGD("moveset", "moveset[W-H5]: wlview motion_id=%u -> pair %u (entries %u/%u)",
                motion_id, pair, pair * 2u, pair * 2u + 1u);
    return pair;
}

/* ---- W-H9: NULL model defensive log helper ---- */
void __cdecl __attribute__((used)) sm5_moveset_log_null_model_c(void)
{
    LONG cnt = InterlockedIncrement(&g_stat_null_mdl_guard);
    SM5_LOGW("moveset", "moveset[W-H9]: LoadFrom_M1G returned NULL (skipped NotifyModelEntries, count=%ld)",
                 (long)cnt);
}

/* ---- W-H7: charaXX_t.lzp -> VID 2100..2105 + registered extras ---- */
typedef void *(__cdecl *load_ui_tex_pack_fn_t)(int n_ui_entry_key);

static int sp_chara_ui_vid_from_entry_id(int entry_id)
{
    static const struct { uint32_t tw_id; int vid; } k_sp_chara_ui[6] = {
        { 133u, 2100 }, /* cid=20 Zhang He  */
        { 135u, 2101 }, /* cid=22 Cao Pi    */
        { 136u, 2102 }, /* cid=23 Taishi Ci */
        { 140u, 2103 }, /* cid=27 Ling Tong */
        { 143u, 2104 }, /* cid=30 Ma Chao   */
        { 153u, 2105 }, /* cid=40 Yueying   */
    };
    for (uint32_t i = 0u; i < 6u; ++i) {
        if (entry_id == (int)sm5_exe_remap_tw_entry_id(k_sp_chara_ui[i].tw_id)) {
            uint32_t sz = 0u;
            if (vfs_portpak_has_entry((uint32_t)k_sp_chara_ui[i].vid, &sz) && sz > 0u) {
                return k_sp_chara_ui[i].vid;
            }
            return entry_id;
        }
    }
    for (uint32_t i = 0; i < g_chara_ui_count; ++i) {
        if (g_chara_ui_vids[i].key == entry_id) {
            uint32_t vid = (uint32_t)g_chara_ui_vids[i].val;
            uint32_t sz = 0u;
            if (vfs_portpak_has_entry(vid, &sz) && sz > 0u) {
                return (int)vid;
            }
        }
    }
    return entry_id;
}

static void *__cdecl wrap_load_chara_ui_pack_p1(int entry_id)
{
    int mapped = sp_chara_ui_vid_from_entry_id(entry_id);
    if (mapped != entry_id) {
        InterlockedIncrement(&g_stat_chara_ui_hits);
        SM5_LOGD("moveset", "moveset[W-H7:1P]: charaXX_t entry=%d -> VID %d", entry_id, mapped);
    }
    return ((load_ui_tex_pack_fn_t)g_orig_load_ui_pack_p1)(mapped);
}

static void *__cdecl wrap_load_chara_ui_pack_p2(int entry_id)
{
    int mapped = sp_chara_ui_vid_from_entry_id(entry_id);
    if (mapped != entry_id) {
        InterlockedIncrement(&g_stat_chara_ui_hits);
        SM5_LOGD("moveset", "moveset[W-H7:2P]: charaXX_t entry=%d -> VID %d", entry_id, mapped);
    }
    return ((load_ui_tex_pack_fn_t)g_orig_load_ui_pack_p2)(mapped);
}

/* Load-time BulletData transform:
 *   1) Fast path (Phase 9G native 299-row clean pack, >= 28,704 B):
 *      Positive dual-signature verification (clean stock Bullet[7] AND Meng Huo PS3[258]
 *      at relocated slot 272: f40==0x00000111 && dur==0xFF) -> zero-copy passthrough
 *      with g_mh_bullet_reloc_active = 1 (0 malloc, 0 stock disk readback, 0 memcpy).
 *   2) Legacy path (266-row _portmod pack, 25,536 B):
 *      Restores all 33 legacy Meng Huo slots in 0..234 back to unmodified stock
 *      LINKDATA_*.BIN rows and relocates Meng Huo's 33 rows cleanly to 266..298. */
static void *content_moveset_transform_bulletdata(uint32_t entry_id, void *p_loaded, uint32_t size)
{
    const uint8_t *mod_bd = (const uint8_t *)p_loaded;
    uint8_t *stock_buf = NULL;
    uint8_t *out_bd = NULL;
    uint32_t stock_sz = 0u;
    uint32_t bul7_f40 = 0u;
    uint32_t i;

    if (!p_loaded) {
        __atomic_store_n(&g_mh_bullet_reloc_active, 0, __ATOMIC_RELEASE);
        return NULL;
    }

    /* Fast path: native clean >=299-row BulletData (Audit H-2 positive dual-signature) */
    if (size >= BULLET_EXPANDED_ROWS * BULLET_ROW_BYTES && (size % BULLET_ROW_BYTES) == 0u) {
        uint32_t bul272_f40 = 0u;
        uint8_t  bul7_dur   = mod_bd[7u * BULLET_ROW_BYTES + 0x0Eu];
        uint8_t  bul272_dur = mod_bd[BULLET_MH_RELOC_SLOT7 * BULLET_ROW_BYTES + 0x0Eu];
        memcpy(&bul7_f40,   mod_bd + 7u * BULLET_ROW_BYTES + 0x40u, 4u);
        memcpy(&bul272_f40, mod_bd + BULLET_MH_RELOC_SLOT7 * BULLET_ROW_BYTES + 0x40u, 4u);

        if (bul7_f40 != 0x00000111u &&
            bul272_f40 == 0x00000111u && bul272_dur == 0xFFu) {
            __atomic_store_n(&g_mh_bullet_reloc_active, 1, __ATOMIC_RELEASE);
            if (bul7_f40 == 0x00000800u && bul7_dur == 0x3Cu) {
                SM5_LOGI("moveset", "moveset: BulletData #%u %u rows native (stock #7 intact, Meng Huo -> %u..%u; 0-copy)",
                         entry_id, size / BULLET_ROW_BYTES,
                         BULLET_MH_RELOC_BASE, BULLET_EXPANDED_ROWS - 1u);
            } else {
                SM5_LOGI("moveset", "moveset: BulletData #%u %u rows native (custom #7 f40=0x%08X dur=%u, Meng Huo -> %u..%u; 0-copy)",
                         entry_id, size / BULLET_ROW_BYTES, bul7_f40, (unsigned)bul7_dur,
                         BULLET_MH_RELOC_BASE, BULLET_EXPANDED_ROWS - 1u);
            }
            return p_loaded;
        }
        SM5_LOGW("moveset", "moveset: BulletData #%u (%u B) failed native 299-row dual-signature "
                            "(bul7=0x%08X/%u, bul272=0x%08X/%u) -> Meng Huo bullet remap disabled",
                 entry_id, size, bul7_f40, (unsigned)bul7_dur, bul272_f40, (unsigned)bul272_dur);
        __atomic_store_n(&g_mh_bullet_reloc_active, 0, __ATOMIC_RELEASE);
        return p_loaded;
    }

    if (size != BULLET_LEGACY_MOD_ROWS * BULLET_ROW_BYTES) {
        __atomic_store_n(&g_mh_bullet_reloc_active, 0, __ATOMIC_RELEASE);
        return p_loaded;
    }

    /* Content signature check: only relocate when Bullet[7] carries the legacy
     * _portmod PS3[258] overwrite (f40=0x00000111, dur=0xFF). If an already-clean
     * BulletData override is present, leave it untouched. */
    memcpy(&bul7_f40, mod_bd + 7u * BULLET_ROW_BYTES + 0x40u, 4u);
    if (bul7_f40 != 0x00000111u || mod_bd[7u * BULLET_ROW_BYTES + 0x0Eu] != 0xFFu) {
        __atomic_store_n(&g_mh_bullet_reloc_active, 0, __ATOMIC_RELEASE);
        return p_loaded;
    }

    stock_buf = (uint8_t *)malloc(BULLET_STOCK_ROWS * BULLET_ROW_BYTES);
    if (!stock_buf) {
        SM5_LOGW("moveset", "moveset: BulletData #%u relocation skipped (malloc failed)", entry_id);
        __atomic_store_n(&g_mh_bullet_reloc_active, 0, __ATOMIC_RELEASE);
        return p_loaded;
    }

    if (!vfs_portpak_read_stock_entry(entry_id, stock_buf,
                                      BULLET_STOCK_ROWS * BULLET_ROW_BYTES, &stock_sz) ||
        stock_sz != BULLET_STOCK_ROWS * BULLET_ROW_BYTES) {
        SM5_LOGW("moveset", "moveset: BulletData #%u stock read failed (sz=%u) -> relocation skipped",
                 entry_id, stock_sz);
        free(stock_buf);
        __atomic_store_n(&g_mh_bullet_reloc_active, 0, __ATOMIC_RELEASE);
        return p_loaded;
    }

    out_bd = (uint8_t *)vfs_dispatch_blockheap_alloc16(BULLET_EXPANDED_ROWS * BULLET_ROW_BYTES);
    if (!out_bd) {
        SM5_LOGW("moveset", "moveset: BulletData #%u BlockHeap alloc(%u) failed -> relocation skipped",
                 entry_id, BULLET_EXPANDED_ROWS * BULLET_ROW_BYTES);
        free(stock_buf);
        __atomic_store_n(&g_mh_bullet_reloc_active, 0, __ATOMIC_RELEASE);
        return p_loaded;
    }

    memcpy(out_bd, mod_bd, BULLET_LEGACY_MOD_ROWS * BULLET_ROW_BYTES);
    for (i = 0u; i < BULLET_MH_COUNT; ++i) {
        uint32_t old_id = (uint32_t)k_mh_legacy_bullet_slots[i];
        memcpy(out_bd + (BULLET_MH_RELOC_BASE + i) * BULLET_ROW_BYTES,
               mod_bd + old_id * BULLET_ROW_BYTES, BULLET_ROW_BYTES);
        memcpy(out_bd + old_id * BULLET_ROW_BYTES,
               stock_buf + old_id * BULLET_ROW_BYTES, BULLET_ROW_BYTES);
    }

    free(stock_buf);
    vfs_dispatch_blockheap_free(p_loaded);
    __atomic_store_n(&g_mh_bullet_reloc_active, 1, __ATOMIC_RELEASE);
    SM5_LOGI("moveset", "moveset: BulletData #%u expanded 266->%u rows (restored %u stock slots incl. #7/#8/#10/#18/#20/#81; relocated Meng Huo -> %u..%u)",
             entry_id, BULLET_EXPANDED_ROWS, BULLET_MH_COUNT,
             BULLET_MH_RELOC_BASE, BULLET_EXPANDED_ROWS - 1u);
    return out_bd;
}

void content_moveset_register_vfs_transforms(void)
{
    uint32_t bi;
    memset(g_mh_bullet_remap_lut, 0, sizeof(g_mh_bullet_remap_lut));
    for (bi = 0u; bi < BULLET_MH_COUNT; ++bi) {
        g_mh_bullet_remap_lut[k_mh_legacy_bullet_slots[bi]] = (uint16_t)(BULLET_MH_RELOC_BASE + bi);
    }
    vfs_portpak_register_transform(sm5_exe_remap_tw_entry_id(1564u), content_moveset_transform_bulletdata);
}

/* ---- Inline Assembly Stubs (Intel syntax, 32-bit x86) ---- */
__asm__(
".text\n"

/* W-H1: detour @ MapWeaponModelLinkId (ABI: __usercall int @<eax>(int model_id@<eax>), ret 0) */
".globl _sm5_detour_map_wpn_model\n"
"_sm5_detour_map_wpn_model:\n"
"    push ecx\n"
"    push edx\n"
"    push eax\n"
"    push eax\n"
"    call _sm5_moveset_map_wpn_model_c\n"
"    add  esp, 4\n"
"    test eax, eax\n"
"    js   .L_sm5_ms_wpn_model_orig\n"
"    add  esp, 4\n"
"    pop  edx\n"
"    pop  ecx\n"
"    ret\n"
".L_sm5_ms_wpn_model_orig:\n"
"    pop  eax\n"
"    pop  edx\n"
"    pop  ecx\n"
"    jmp  dword ptr [_g_tramp_map_wpn_model]\n"

/* W-H2: detour @ MapWeaponTexLinkId (ABI: __usercall int @<eax>(int tex_key@<eax>), ret 0) */
".globl _sm5_detour_map_wpn_tex\n"
"_sm5_detour_map_wpn_tex:\n"
"    push ecx\n"
"    push edx\n"
"    push eax\n"
"    push eax\n"
"    call _sm5_moveset_map_wpn_tex_c\n"
"    add  esp, 4\n"
"    test eax, eax\n"
"    js   .L_sm5_ms_wpn_tex_orig\n"
"    add  esp, 4\n"
"    pop  edx\n"
"    pop  ecx\n"
"    ret\n"
".L_sm5_ms_wpn_tex_orig:\n"
"    pop  eax\n"
"    pop  edx\n"
"    pop  ecx\n"
"    jmp  dword ptr [_g_tramp_map_wpn_tex]\n"

/* W-H5: inline call in CameraMgr_GetWlviewCamera */
".globl _sm5_inline_wlview_remap\n"
"_sm5_inline_wlview_remap:\n"
"    push ecx\n"
"    push edx\n"
"    push eax\n"
"    call _sm5_moveset_map_wlview_c\n"
"    add  esp, 4\n"
"    pop  edx\n"
"    pop  ecx\n"
"    ret\n"

/* W-H9: call-site wrapper -> RG_CModelDataMgr_NotifyModelEntries_R80 (__thiscall, ret 4) */
".globl _sm5_guard_notify_model_entries\n"
"_sm5_guard_notify_model_entries:\n"
"    mov  eax, dword ptr [esp + 4]\n"
"    test eax, eax\n"
"    jz   .L_sm5_ms_null_model\n"
"    jmp  dword ptr [_g_orig_notify_model_ent]\n"
".L_sm5_ms_null_model:\n"
"    push ecx\n"
"    call _sm5_moveset_log_null_model_c\n"
"    pop  ecx\n"
"    xor  eax, eax\n"
"    ret  4\n"

/* W-H11: Ling Tong multi-bone hitbox (RG_BattleSim_FillMultiBoneHitboxTable_R175) */
".globl _sm5_ms_stub_lt_multibone\n"
"_sm5_ms_stub_lt_multibone:\n"
"    jz   .L_sm5_wh11_w39\n"
"    cmp  esi, 0x1B\n"
"    je   .L_sm5_wh11_lt\n"
"    jmp  dword ptr [_g_va_w11_skip]\n"
".L_sm5_wh11_w39:\n"
"    jmp  dword ptr [_g_va_w11_resume]\n"
".L_sm5_wh11_lt:\n"
"    mov  dword ptr [edi], 3\n"
"    mov  dword ptr [ecx + 0x68], 2\n"
"    mov  dword ptr [ecx + 0x6C], 3\n"
"    mov  dword ptr [ecx + 0x70], 4\n"
"    mov  dword ptr [ecx + 0x18], 1\n"
"    mov  dword ptr [ecx + 0x1C], 1\n"
"    mov  dword ptr [ecx + 0x20], 1\n"
"    mov  dword ptr [ecx + 0x94], 0\n"
"    pop  esi\n"
"    mov  eax, 1\n"
"    pop  ebx\n"
"    ret  4\n"

/* W-H12: Ling Tong setup hitbox params (RG_BattleSim_SetupHitboxParams_R175) */
".globl _sm5_ms_stub_lt_setup_hitbox\n"
"_sm5_ms_stub_lt_setup_hitbox:\n"
"    movzx edx, byte ptr [esi + 0x1EA]\n"
"    cmp   edx, 0x51\n"
"    jb    .L_sm5_wh12_orig\n"
"    cmp   edx, 0x53\n"
"    ja    .L_sm5_wh12_orig\n"
"    jmp   dword ptr [_g_va_w12_skip]\n"
".L_sm5_wh12_orig:\n"
"    movss xmm0, dword ptr [ecx + 0x54]\n"
"    jmp   dword ptr [_g_va_w12_resume]\n"

/* W-H13: Ling Tong resolve attack source bone */
".globl _sm5_ms_stub_lt_resolve_src_bone\n"
"_sm5_ms_stub_lt_resolve_src_bone:\n"
"    cmp  eax, 0x1B\n"
"    je   .L_sm5_wh13_lt\n"
"    xor  eax, eax\n"
"    ret  4\n"
".L_sm5_wh13_lt:\n"
"    mov  dword ptr [esi + 0x68], 4\n"
"    mov  eax, 1\n"
"    ret  4\n"

/* W-H14: Ling Tong cache bone matrices (bones 2, 3, 4) */
".globl _sm5_ms_stub_lt_cache_bone_mat\n"
"_sm5_ms_stub_lt_cache_bone_mat:\n"
"    cmp  al, 0x54\n"
"    jb   .L_sm5_wh14_orig\n"
"    cmp  al, 0x56\n"
"    ja   .L_sm5_wh14_orig\n"
"    push 2\n"
"    lea  ecx, [ebp + 0x34]\n"
"    call dword ptr [_g_fn_w14_get_mat]\n"
"    mov  esi, eax\n"
"    mov  edi, ebx\n"
"    mov  ecx, 16\n"
"    rep  movsd\n"
"    add  ebx, 0x40\n"
"    push 3\n"
"    lea  ecx, [ebp + 0x34]\n"
"    call dword ptr [_g_fn_w14_get_mat]\n"
"    mov  esi, eax\n"
"    mov  edi, ebx\n"
"    mov  ecx, 16\n"
"    rep  movsd\n"
"    add  ebx, 0x40\n"
"    push 4\n"
"    lea  ecx, [ebp + 0x34]\n"
"    call dword ptr [_g_fn_w14_get_mat]\n"
"    mov  esi, eax\n"
"    mov  edi, ebx\n"
"    mov  ecx, 16\n"
"    rep  movsd\n"
"    jmp  dword ptr [_g_va_w14_skip]\n"
".L_sm5_wh14_orig:\n"
"    cmp  al, 0x78\n"
"    jb   .L_sm5_wh14_exit\n"
"    cmp  al, 0x7A\n"
"    ja   .L_sm5_wh14_exit\n"
"    jmp  dword ptr [_g_va_w14_resume]\n"
".L_sm5_wh14_exit:\n"
"    jmp  dword ptr [_g_va_w14_skip]\n"

/* W-H15: Ling Tong melee prop damage */
".globl _sm5_ms_stub_lt_melee_prop_dmg\n"
"_sm5_ms_stub_lt_melee_prop_dmg:\n"
"    cmp   eax, 0x1B\n"
"    je    .L_sm5_wh15_lt\n"
"    cmp   eax, 5\n"
"    jne   .L_sm5_wh15_not5\n"
"    jmp   dword ptr [_g_va_w15_resume]\n"
".L_sm5_wh15_not5:\n"
"    jmp   dword ptr [_g_va_w15_normal]\n"
".L_sm5_wh15_lt:\n"
"    movss xmm4, dword ptr [esp + 0x34]\n"
"    movss xmm1, xmm4\n"
"    addss xmm1, xmm2\n"
"    mulss xmm1, xmm0\n"
"    cmp   dword ptr [ebx + 0x98], 1\n"
"    jne   .L_sm5_wh15_join\n"
"    addss xmm4, dword ptr [esp + 0x28]\n"
"    subss xmm4, xmm1\n"
"    movss dword ptr [esp + 0x28], xmm4\n"
".L_sm5_wh15_join:\n"
"    jmp   dword ptr [_g_va_w15_done]\n"

/* W-H16: Ling Tong melee hit */
".globl _sm5_ms_stub_lt_melee_hit\n"
"_sm5_ms_stub_lt_melee_hit:\n"
"    cmp   eax, 0x1B\n"
"    je    .L_sm5_wh16_lt\n"
"    cmp   eax, 5\n"
"    jne   .L_sm5_wh16_not5\n"
"    jmp   dword ptr [_g_va_w16_resume]\n"
".L_sm5_wh16_not5:\n"
"    jmp   dword ptr [_g_va_w16_normal]\n"
".L_sm5_wh16_lt:\n"
"    movss xmm2, dword ptr [esp + 0x24]\n"
"    movss xmm1, xmm2\n"
"    addss xmm1, xmm4\n"
"    mulss xmm1, xmm3\n"
"    movss dword ptr [esp + 0x24], xmm1\n"
"    movss xmm0, dword ptr [esp + 0x18]\n"
"    cmp   dword ptr [ebx + 0x98], 1\n"
"    jne   .L_sm5_wh16_join\n"
"    addss xmm0, xmm2\n"
"    subss xmm0, xmm1\n"
"    movss dword ptr [esp + 0x18], xmm0\n"
".L_sm5_wh16_join:\n"
"    jmp   dword ptr [_g_va_w16_done]\n"

/* W-H17: Ling Tong weapon trail ribbon */
".globl _sm5_ms_stub_lt_weapon_trail\n"
"_sm5_ms_stub_lt_weapon_trail:\n"
"    cmp   eax, 0x1B\n"
"    je    .L_sm5_wh17_lt\n"
"    cmp   eax, 5\n"
"    jne   .L_sm5_wh17_not5\n"
"    jmp   dword ptr [_g_va_w17_resume]\n"
".L_sm5_wh17_not5:\n"
"    jmp   dword ptr [_g_va_w17_normal]\n"
".L_sm5_wh17_lt:\n"
"    cmp   ebp, 2\n"
"    jb    .L_sm5_wh17_front\n"
"    cmp   ebp, 3\n"
"    jbe   .L_sm5_wh17_end\n"
"    jmp   dword ptr [_g_va_w17_normal]\n"
".L_sm5_wh17_front:\n"
"    mov   edi, 2\n"
"    movss xmm0, dword ptr [esp + 0x3C]\n"
"    addss xmm0, dword ptr [esp + 0x14]\n"
"    mulss xmm0, dword ptr [esp + 0x18]\n"
"    movss xmm3, dword ptr [esp + 0x10]\n"
"    xorps xmm0, oword ptr [_k_ms_f_sign_mask]\n"
"    xorps xmm3, oword ptr [_k_ms_f_sign_mask]\n"
"    movss dword ptr [esp + 0x3C], xmm0\n"
"    movss dword ptr [esp + 0x10], xmm3\n"
"    jmp   dword ptr [_g_va_w17_done]\n"
".L_sm5_wh17_end:\n"
"    mov   edi, 4\n"
"    movss xmm0, dword ptr [esp + 0x3C]\n"
"    addss xmm0, dword ptr [esp + 0x14]\n"
"    mulss xmm0, dword ptr [esp + 0x18]\n"
"    movss xmm3, dword ptr [esp + 0x10]\n"
"    movss dword ptr [esp + 0x3C], xmm0\n"
"    movss dword ptr [esp + 0x10], xmm3\n"
"    jmp   dword ptr [_g_va_w17_done]\n"

/* W-H18: SyncWeaponAnimsOnActionChange */
".globl _sm5_ms_stub_sp_sync_wpn_anims\n"
"_sm5_ms_stub_sp_sync_wpn_anims:\n"
"    cmp  eax, 0x0F\n"
"    je   .L_sm5_wh18_zero\n"
"    cmp  eax, 0x26\n"
"    je   .L_sm5_wh18_zero\n"
"    cmp  eax, 0x28\n"
"    je   .L_sm5_wh18_zero\n"
"    cmp  eax, 0x14\n"
"    je   .L_sm5_wh18_100\n"
"    cmp  eax, 0x1B\n"
"    je   .L_sm5_wh18_100\n"
"    jmp  dword ptr [_g_va_w18_resume]\n"
".L_sm5_wh18_zero:\n"
"    xor  ebx, ebx\n"
"    jmp  dword ptr [_g_va_w18_resume]\n"
".L_sm5_wh18_100:\n"
"    mov  ebx, 0x100\n"
"    jmp  dword ptr [_g_va_w18_resume]\n"

/* W-H19: Yueying Bullet 42 grapple whitelist */
".globl _sm5_ms_stub_yy_grapple_whitelist\n"
"_sm5_ms_stub_yy_grapple_whitelist:\n"
"    cmp  ax, 0x00CE\n"
"    je   .L_sm5_wh19_ok\n"
"    cmp  ax, 0x002A\n"
"    je   .L_sm5_wh19_ok\n"
"    jmp  dword ptr [_g_va_w19_skip]\n"
".L_sm5_wh19_ok:\n"
"    jmp  dword ptr [_g_va_w19_resume]\n"

/* W-H20: Meng Huo zero-collision bullet remap (motion_id==65 -> 266..298) &
 *        Yueying elemental bolt remap (B[58]/B[70]/B[90] -> 257..265, gated by g_w20_yy_enabled) */
".globl _sm5_ms_stub_yy_elem_bullet\n"
"_sm5_ms_stub_yy_elem_bullet:\n"
"    mov   ecx, dword ptr [esp + 0x3C]\n"
"    cmp   byte ptr [ebx + 0x0C], 65\n"
"    jne   .L_sm5_wh20_check_yy\n"
"    cmp   dword ptr [_g_mh_bullet_reloc_active], 0\n"
"    je    .L_sm5_wh20_orig\n"
"    cmp   ecx, 256\n"
"    jae   .L_sm5_wh20_orig\n"
"    movzx eax, word ptr [_g_mh_bullet_remap_lut + ecx*2]\n"
"    test  eax, eax\n"
"    jz    .L_sm5_wh20_orig\n"
"    mov   ecx, eax\n"
"    mov   dword ptr [esp + 0x3C], ecx\n"
"    lock inc dword ptr [_g_stat_mh_bullet_remaps]\n"
"    jmp   .L_sm5_wh20_orig\n"
".L_sm5_wh20_check_yy:\n"
"    cmp   dword ptr [_g_w20_yy_enabled], 0\n"
"    je    .L_sm5_wh20_orig\n"
"    movzx eax, byte ptr [ebx + 0x1EA]\n"
"    cmp   eax, 120\n"
"    jb    .L_sm5_wh20_orig\n"
"    cmp   eax, 122\n"
"    ja    .L_sm5_wh20_orig\n"
"    cmp   ecx, 58\n"
"    je    .L_sm5_wh20_query\n"
"    cmp   ecx, 70\n"
"    je    .L_sm5_wh20_query\n"
"    cmp   ecx, 90\n"
"    jne   .L_sm5_wh20_orig\n"
".L_sm5_wh20_query:\n"
"    push  ecx\n"
"    push  edx\n"
"    mov   ecx, ebx\n"
"    call  dword ptr [_g_fn_w20_get_elem]\n"
"    pop   edx\n"
"    pop   ecx\n"
"    cmp   eax, 3\n"
"    jae   .L_sm5_wh20_orig\n"
"    cmp   ecx, 58\n"
"    jne   .L_sm5_wh20_b70\n"
"    lea   ecx, [eax + 257]\n"
"    jmp   .L_sm5_wh20_store\n"
".L_sm5_wh20_b70:\n"
"    cmp   ecx, 70\n"
"    jne   .L_sm5_wh20_b90\n"
"    lea   ecx, [eax + 260]\n"
"    jmp   .L_sm5_wh20_store\n"
".L_sm5_wh20_b90:\n"
"    lea   ecx, [eax + 263]\n"
".L_sm5_wh20_store:\n"
"    mov   dword ptr [esp + 0x3C], ecx\n"
"    lock inc dword ptr [_g_stat_yy_elem_remaps]\n"
".L_sm5_wh20_orig:\n"
"    call  dword ptr [_g_fn_w20_get_bul]\n"
"    jmp   dword ptr [_g_va_w20_resume]\n"

/* W-H21: effg1e slot 106 Yueying lightning dispatch */
".globl _sm5_ms_inline_bullet_aux_eff\n"
"_sm5_ms_inline_bullet_aux_eff:\n"
"    movzx ecx, byte ptr [eax + 0x51]\n"
"    cmp   ecx, 0xA7\n"
"    jne   .L_sm5_wh21_done\n"
"    mov   ecx, -18\n"
"    cmp   ecx, 0xA7\n"
".L_sm5_wh21_done:\n"
"    ret\n"
);

/* ---- Installation ---- */

static int install_wh20_hook(int enable_yy)
{
    static const uint8_t sig_wh20[9] = { 0x8B, 0x4C, 0x24, 0x3C, 0xE8, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t msk_wh20[9] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };

    if (g_w20_installed) {
        if (enable_yy) {
            if (!g_va.moveset.fn_w20_get_elem)
                return 0;
            g_fn_w20_get_elem = (uint32_t)g_va.moveset.fn_w20_get_elem;
            __atomic_store_n(&g_w20_yy_enabled, 1, __ATOMIC_RELEASE);
        }
        return 1;
    }
    if (!g_va.moveset.va_w20_hook || !g_va.moveset.fn_w20_get_bullet || !g_va.moveset.va_w20_resume)
        return 0;
    if (enable_yy && !g_va.moveset.fn_w20_get_elem)
        return 0;

    g_fn_w20_get_elem = (uint32_t)g_va.moveset.fn_w20_get_elem;
    g_fn_w20_get_bul  = (uint32_t)g_va.moveset.fn_w20_get_bullet;
    g_va_w20_resume   = (uint32_t)g_va.moveset.va_w20_resume;
    __atomic_store_n(&g_w20_yy_enabled, enable_yy ? 1 : 0, __ATOMIC_RELEASE);

    if (!cnt_verify_masked(g_va.moveset.va_w20_hook, sig_wh20, msk_wh20, sizeof(sig_wh20)))
        return 0;
    if (!cnt_install_detour(g_va.moveset.va_w20_hook, 9u, (void *)sm5_ms_stub_yy_elem_bullet, NULL, "moveset"))
        return 0;

    g_w20_installed = 1;
    return 1;
}

int content_moveset_is_installed(void)
{
    return g_installed;
}

int content_moveset_install_mh_bullet_remap_only(void)
{
    return install_wh20_hook(0);
}

int content_moveset_install(void)
{
    if (!g_cfg_enable) {
        SM5_LOGI("moveset", "moveset: disabled via config (EnableMovesetExt=0)");
        return 1;
    }

    /* Require movesets_hd.portpak virtual weapons (VID 2000..2017 & 2050..2067) */
    uint32_t chk_sz = 0u;
    for (uint32_t i = 0u; i < 18u; ++i) {
        if (!vfs_portpak_has_entry(2000u + i, &chk_sz) || chk_sz == 0u ||
            !vfs_portpak_has_entry(2050u + i, &chk_sz) || chk_sz == 0u) {
            SM5_LOGW("moveset", "moveset: missing virtual weapon asset VID %u/%u -> skipping moveset hooks",
                         2000u + i, 2050u + i);
            return 1;
        }
    }

    /* Mirror VAs for assembly stubs */
    g_va_w11_resume   = (uint32_t)g_va.moveset.va_w11_resume;
    g_va_w11_skip     = (uint32_t)g_va.moveset.va_w11_skip;
    g_va_w12_resume   = (uint32_t)g_va.moveset.va_w12_resume;
    g_va_w12_skip     = (uint32_t)g_va.moveset.va_w12_skip;
    g_fn_w14_get_mat  = (uint32_t)g_va.moveset.fn_w14_get_bone_mat;
    g_va_w14_resume   = (uint32_t)g_va.moveset.va_w14_resume;
    g_va_w14_skip     = (uint32_t)g_va.moveset.va_w14_skip;
    g_va_w15_resume   = (uint32_t)g_va.moveset.va_w15_resume;
    g_va_w15_normal   = (uint32_t)g_va.moveset.va_w15_normal;
    g_va_w15_done     = (uint32_t)g_va.moveset.va_w15_done;
    g_va_w16_resume   = (uint32_t)g_va.moveset.va_w16_resume;
    g_va_w16_normal   = (uint32_t)g_va.moveset.va_w16_normal;
    g_va_w16_done     = (uint32_t)g_va.moveset.va_w16_done;
    g_va_w17_resume   = (uint32_t)g_va.moveset.va_w17_resume;
    g_va_w17_normal   = (uint32_t)g_va.moveset.va_w17_normal;
    g_va_w17_done     = (uint32_t)g_va.moveset.va_w17_done;
    g_va_w18_resume   = (uint32_t)g_va.moveset.va_w18_resume;
    g_va_w19_resume   = (uint32_t)g_va.moveset.va_w19_resume;
    g_va_w19_skip     = (uint32_t)g_va.moveset.va_w19_skip;
    g_fn_w20_get_elem = (uint32_t)g_va.moveset.fn_w20_get_elem;
    g_fn_w20_get_bul  = (uint32_t)g_va.moveset.fn_w20_get_bullet;
    g_va_w20_resume   = (uint32_t)g_va.moveset.va_w20_resume;

    if (!g_va.moveset.fn_map_wpn_model || !g_va.moveset.fn_map_wpn_tex ||
        !g_va.moveset.va_volley_spread_cmp || !g_va.moveset.va_actdata_heel_20 ||
        !g_va.moveset.va_actdata_heel_40 || !g_va.moveset.va_actwpn_heel_20 ||
        !g_va.moveset.va_actwpn_heel_40 || !g_va.moveset.dat_char_ref_height ||
        !g_va.moveset.dat_motion_base_char || !g_va.moveset.va_notify_model_call) {
        SM5_LOGW("moveset", "skipping Special movesets (incomplete EXE profile VAs)");
        return 1;
    }

    /* W-H1: MapWeaponModelLinkId -> VID 2000..2017 */
    static const uint8_t sig_wh1[9] = { 0x8D, 0x88, 0x4C, 0xFF, 0xFF, 0xFF, 0x83, 0xF9, 0x02 };
    if (!cnt_verify_bytes(g_va.moveset.fn_map_wpn_model, sig_wh1, sizeof(sig_wh1))) return 0;
    if (!cnt_install_detour(g_va.moveset.fn_map_wpn_model, 6u,
                                 (void *)sm5_detour_map_wpn_model, &g_tramp_map_wpn_model, "moveset")) {
        return 0;
    }

    /* W-H2: MapWeaponTexLinkId -> VID 2050..2067 */
    static const uint8_t sig_wh2[9] = { 0x8D, 0x88, 0x4C, 0xFF, 0xFF, 0xFF, 0x83, 0xF9, 0x02 };
    if (!cnt_verify_bytes(g_va.moveset.fn_map_wpn_tex, sig_wh2, sizeof(sig_wh2))) return 0;
    if (!cnt_install_detour(g_va.moveset.fn_map_wpn_tex, 6u,
                                 (void *)sm5_detour_map_wpn_tex, &g_tramp_map_wpn_tex, "moveset")) {
        return 0;
    }

    /* W-H3: Yueying bladebow volley fan-spread fix (3C 28 -> 3C FE) */
    static const uint8_t sig_wh3[10] = {
        0x74, 0x08, 0x3C, 0x28, 0x0F, 0x85, 0x00, 0x00, 0x00, 0x00
    };
    static const uint8_t msk_wh3[10] = {
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00
    };
    if (!cnt_verify_masked(g_va.moveset.va_volley_spread_cmp, sig_wh3, msk_wh3, sizeof(sig_wh3))) return 0;
    {
        uint8_t imm_fe = 0xFEu;
        if (!cnt_write_bytes(g_va.moveset.va_volley_spread_cmp + 3u, &imm_fe, 1u, "moveset")) return 0;
    }

    /* W-H4: Pelvis/heel height & motion base char index fix */
    static const uint8_t sig_heel_ad20[5] = { 0x83, 0xF8, 0x14, 0x75, 0x0A };
    static const uint8_t sig_heel_ad40[5] = { 0x83, 0xF8, 0x28, 0x75, 0x0E };
    static const uint8_t sig_heel_aw20[5] = { 0x83, 0xF8, 0x14, 0x75, 0x0A };
    static const uint8_t sig_heel_aw40[5] = { 0x83, 0xF8, 0x28, 0x75, 0x0D };
    if (!cnt_verify_bytes(g_va.moveset.va_actdata_heel_20, sig_heel_ad20, sizeof(sig_heel_ad20))) return 0;
    if (!cnt_verify_bytes(g_va.moveset.va_actdata_heel_40, sig_heel_ad40, sizeof(sig_heel_ad40))) return 0;
    if (!cnt_verify_bytes(g_va.moveset.va_actwpn_heel_20,  sig_heel_aw20, sizeof(sig_heel_aw20))) return 0;
    if (!cnt_verify_bytes(g_va.moveset.va_actwpn_heel_40,  sig_heel_aw40, sizeof(sig_heel_aw40))) return 0;
    {
        uint8_t imm_fe = 0xFEu;
        if (!cnt_write_bytes(g_va.moveset.va_actdata_heel_20 + 2u, &imm_fe, 1u, "moveset")) return 0;
        if (!cnt_write_bytes(g_va.moveset.va_actdata_heel_40 + 2u, &imm_fe, 1u, "moveset")) return 0;
        if (!cnt_write_bytes(g_va.moveset.va_actwpn_heel_20  + 2u, &imm_fe, 1u, "moveset")) return 0;
        if (!cnt_write_bytes(g_va.moveset.va_actwpn_heel_40  + 2u, &imm_fe, 1u, "moveset")) return 0;

        float *h_tbl = (float *)g_va.moveset.dat_char_ref_height;
        if (h_tbl[20] > 124.0f && h_tbl[20] < 125.5f) h_tbl[20] += 5.0f;
        if (h_tbl[40] > 107.0f && h_tbl[40] < 108.0f) h_tbl[40] += 4.0f;

        uint32_t *mbase = (uint32_t *)g_va.moveset.dat_motion_base_char;
        mbase[20] = 20u;
        mbase[22] = 22u;
        mbase[23] = 23u;
        mbase[27] = 27u;
        mbase[30] = 30u;
        mbase[40] = 40u;
    }

    /* W-H5: CameraMgr_GetWlviewCamera -> 68 PS3 cameras (only if wlview.bin override >= 98KB) */
    uint32_t wl_id = sm5_exe_remap_tw_entry_id(20u);
    uint32_t wl_sz = 0u;
    if (vfs_portpak_has_entry(wl_id, &wl_sz) && wl_sz >= 98000u) {
        static const uint8_t sig_wh5[13] = {
            0x7D, 0x09, 0x8B, 0x44, 0x84, 0x0C, 0x83, 0xF8, 0x1B, 0x76, 0x02, 0x33, 0xC0
        };
        if (!cnt_verify_bytes(g_va.moveset.va_wlview_remap_site, sig_wh5, sizeof(sig_wh5))) return 0;
        if (!cnt_install_inline_call(g_va.moveset.va_wlview_remap_site, 13u,
                                          (void *)sm5_inline_wlview_remap, "moveset")) {
            return 0;
        }
    } else {
        SM5_LOGW("moveset", "moveset: #%u wlview.bin override not >=98KB (sz=%u) -> skipping W-H5", wl_id, wl_sz);
    }

    /* W-H6: RVG_WeaponNameStringTable (.data) -> 18 official localized SP weapon names */
    if (sm5_is_valid_ptr((const void *)g_va.moveset.dat_wpn_name_tbl)) {
        const char **wpn_names = (const char **)g_va.moveset.dat_wpn_name_tbl;
        for (uint32_t i = 0u; i < CONTENT_I18N_SP_WEAPON_COUNT; ++i) {
            const content_sp_weapon_name_t *ent = content_i18n_sp_weapon_entry(i);
            if (!ent) continue;
            uint32_t wid = ent->wid;
            if (!sm5_is_valid_ptr(wpn_names[wid])) {
                SM5_LOGE("moveset", "moveset[W-H6]: weapon name table[%u] invalid ptr=%p", wid, (void *)wpn_names[wid]);
                return 0;
            }
            wpn_names[wid] = ent->name;
        }
    }

    /* W-H9: defensive NULL guard on RG_CModelDataMgr_NotifyModelEntries_R80 */
    if (!cnt_verify_rel_call(g_va.moveset.va_notify_model_call)) return 0;
    if (!cnt_patch_rel_call(g_va.moveset.va_notify_model_call,
                                 (void *)sm5_guard_notify_model_entries,
                                 &g_orig_notify_model_ent, "moveset")) {
        return 0;
    }

    /* W-H7: 1P & 2P charaXX_*.lzp routing -> VID 2100..2105 + registered extras (e.g. VID 2125) */
    int have_any_chara_ui = 0;
    for (uint32_t i = 0u; i < 6u; ++i) {
        if (vfs_portpak_has_entry(2100u + i, &chk_sz) && chk_sz > 0u) {
            have_any_chara_ui = 1;
            break;
        }
    }
    if (!have_any_chara_ui) {
        for (uint32_t i = 0u; i < g_chara_ui_count; ++i) {
            if (vfs_portpak_has_entry((uint32_t)g_chara_ui_vids[i].val, &chk_sz) && chk_sz > 0u) {
                have_any_chara_ui = 1;
                break;
            }
        }
    }
    int wh7_ok = 0, wh8_ok = 0;
    if (have_any_chara_ui) {
        if (!cnt_verify_rel_call(g_va.moveset.va_load_chara_ui_p1)) return 0;
        if (!cnt_verify_rel_call(g_va.moveset.va_load_chara_ui_p2)) return 0;
        if (!cnt_patch_rel_call(g_va.moveset.va_load_chara_ui_p1,
                                     (void *)wrap_load_chara_ui_pack_p1,
                                     &g_orig_load_ui_pack_p1, "moveset")) {
            return 0;
        }
        if (!cnt_patch_rel_call(g_va.moveset.va_load_chara_ui_p2,
                                     (void *)wrap_load_chara_ui_pack_p2,
                                     &g_orig_load_ui_pack_p2, "moveset")) {
            return 0;
        }
        wh7_ok = 1;
    } else {
        SM5_LOGW("moveset", "moveset: no charaXX_*.lzp overrides mounted (VID 2100..2105 / extras) -> skipping W-H7");
    }

    /* W-H8: relocate RVG_CampWeaponCardUvTable_R244 -> camp_*.lzp tex[46..52] (174 slots) */
    uint32_t camp_id = sm5_exe_remap_tw_entry_id(39u);
    uint32_t camp_sz = 0u;
    if (vfs_portpak_has_entry(camp_id, &camp_sz) && camp_sz > 0u) {
        static const uint8_t sig_wh8_op[2] = { 0x81, 0xC3 };
        if (!cnt_verify_bytes(g_va.moveset.va_camp_wpn_uv_add, sig_wh8_op, sizeof(sig_wh8_op))) return 0;
        uint32_t cur_tbl = 0u;
        memcpy(&cur_tbl, (const void *)(g_va.moveset.va_camp_wpn_uv_add + 2u), 4u);
        if ((uintptr_t)cur_tbl != g_va.moveset.dat_camp_wpn_uv_tbl) {
            SM5_LOGE("moveset", "moveset[W-H8]: camp UV imm32 mismatch (got 0x%08X, exp 0x%08X)",
                        (unsigned)cur_tbl, (unsigned)g_va.moveset.dat_camp_wpn_uv_tbl);
            return 0;
        }
        memset(g_camp_wpn_uv_174, 0, sizeof(g_camp_wpn_uv_174));
        memcpy(g_camp_wpn_uv_174, (const void *)g_va.moveset.dat_camp_wpn_uv_tbl,
               123u * sizeof(g_camp_wpn_uv_174[0]));
        for (uint16_t wid = 123u; wid < 174u; ++wid) {
            memcpy(g_camp_wpn_uv_174[wid], g_camp_wpn_uv_174[0], sizeof(g_camp_wpn_uv_174[0]));
        }

        static const struct { uint16_t wid_base; uint16_t old_tex; uint16_t new_tex; } k_camp_map[6] = {
            {  60u, 23u, 46u }, /* Zhang He  */
            {  66u, 25u, 47u }, /* Cao Pi    */
            {  69u, 26u, 48u }, /* Taishi Ci */
            {  81u, 30u, 49u }, /* Ling Tong */
            {  90u, 33u, 50u }, /* Ma Chao   */
            { 120u, 43u, 51u }, /* Yueying   */
        };
        for (size_t i = 0; i < 6u; ++i) {
            for (uint16_t t = 0u; t < 3u; ++t) {
                uint16_t wid = (uint16_t)(k_camp_map[i].wid_base + t);
                if (g_camp_wpn_uv_174[wid][0] != k_camp_map[i].old_tex) {
                    SM5_LOGE("moveset", "moveset[W-H8]: camp UV[%u].tex_idx=%u != expected %u",
                                wid, g_camp_wpn_uv_174[wid][0], k_camp_map[i].old_tex);
                    return 0;
                }
                g_camp_wpn_uv_174[wid][0] = k_camp_map[i].new_tex;
            }
        }
        /* Apply any pre-registered custom UV rows (e.g. Meng Huo 144..146) */
        for (uint32_t wid = 0u; wid < 174u; ++wid) {
            if (g_camp_uv_custom_mask[wid]) {
                memcpy(g_camp_wpn_uv_174[wid], g_camp_uv_custom_val[wid], 16u);
            }
        }
        uint32_t new_tbl_va = (uint32_t)(uintptr_t)&g_camp_wpn_uv_174[0][0];
        if (!cnt_write_bytes(g_va.moveset.va_camp_wpn_uv_add + 2u, &new_tbl_va, 4u, "moveset")) return 0;
        wh8_ok = 1;
    } else {
        SM5_LOGW("moveset", "moveset: #%u camp_*.lzp override missing -> skipping W-H8", camp_id);
    }

    /* W-H3b: Yueying second bow-volley Renbu-3 count=2 fix (83 F8 28 -> 83 F8 FE) */
    static const uint8_t sig_wh3b[5] = { 0x83, 0xF8, 0x28, 0x75, 0x1F };
    if (!cnt_verify_bytes(g_va.moveset.va_yy_volley_cnt_cmp, sig_wh3b, sizeof(sig_wh3b))) return 0;
    {
        uint8_t imm_fe = 0xFEu;
        if (!cnt_write_bytes(g_va.moveset.va_yy_volley_cnt_cmp + 2u, &imm_fe, 1u, "moveset")) return 0;
    }

    /* W-H11..W-H18: Ling Tong 3-section staff multi-bone/hitbox/trail/prop + SyncWeaponAnims */
    static const uint8_t sig_wh11[6]  = { 0x0F, 0x85, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t msk_wh11[6]  = { 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t sig_wh12[5]  = { 0xF3, 0x0F, 0x10, 0x41, 0x54 };
    static const uint8_t sig_wh13[5]  = { 0x33, 0xC0, 0xC2, 0x04, 0x00 };
    static const uint8_t sig_wh14[8]  = { 0x3C, 0x78, 0x72, 0x19, 0x3C, 0x7A, 0x77, 0x15 };
    static const uint8_t sig_wh15[5]  = { 0x83, 0xF8, 0x05, 0x75, 0x5E };
    static const uint8_t sig_wh16[5]  = { 0x83, 0xF8, 0x05, 0x75, 0x62 };
    static const uint8_t sig_wh17[5]  = { 0x83, 0xF8, 0x05, 0x75, 0x58 };
    static const uint8_t sig_wh18[12] = { 0x83, 0xF8, 0x0F, 0x74, 0x05, 0x83, 0xF8, 0x26, 0x75, 0x02, 0x33, 0xDB };
    if (!cnt_verify_masked(g_va.moveset.va_w11_hook, sig_wh11, msk_wh11, sizeof(sig_wh11)) ||
        !cnt_verify_bytes(g_va.moveset.va_w12_hook, sig_wh12, sizeof(sig_wh12)) ||
        !cnt_verify_bytes(g_va.moveset.va_w13_hook, sig_wh13, sizeof(sig_wh13)) ||
        !cnt_verify_bytes(g_va.moveset.va_w14_hook, sig_wh14, sizeof(sig_wh14)) ||
        !cnt_verify_bytes(g_va.moveset.va_w15_hook, sig_wh15, sizeof(sig_wh15)) ||
        !cnt_verify_bytes(g_va.moveset.va_w16_hook, sig_wh16, sizeof(sig_wh16)) ||
        !cnt_verify_bytes(g_va.moveset.va_w17_hook, sig_wh17, sizeof(sig_wh17)) ||
        !cnt_verify_bytes(g_va.moveset.va_w18_hook, sig_wh18, sizeof(sig_wh18))) {
        return 0;
    }
    if (!cnt_install_detour(g_va.moveset.va_w11_hook, 6u,  (void *)sm5_ms_stub_lt_multibone,        NULL, "moveset") ||
        !cnt_install_detour(g_va.moveset.va_w12_hook, 5u,  (void *)sm5_ms_stub_lt_setup_hitbox,     NULL, "moveset") ||
        !cnt_install_detour(g_va.moveset.va_w13_hook, 5u,  (void *)sm5_ms_stub_lt_resolve_src_bone, NULL, "moveset") ||
        !cnt_install_detour(g_va.moveset.va_w14_hook, 8u,  (void *)sm5_ms_stub_lt_cache_bone_mat,   NULL, "moveset") ||
        !cnt_install_detour(g_va.moveset.va_w15_hook, 5u,  (void *)sm5_ms_stub_lt_melee_prop_dmg,   NULL, "moveset") ||
        !cnt_install_detour(g_va.moveset.va_w16_hook, 5u,  (void *)sm5_ms_stub_lt_melee_hit,        NULL, "moveset") ||
        !cnt_install_detour(g_va.moveset.va_w17_hook, 5u,  (void *)sm5_ms_stub_lt_weapon_trail,     NULL, "moveset") ||
        !cnt_install_detour(g_va.moveset.va_w18_hook, 12u, (void *)sm5_ms_stub_sp_sync_wpn_anims,   NULL, "moveset")) {
        return 0;
    }

    /* W-H19..W-H21: Yueying Bullet 42 grapple whitelist, elemental bolts (257..265) & effg1e[106] */
    static const uint8_t sig_wh19[10] = { 0x66, 0x3D, 0xCE, 0x00, 0x0F, 0x85, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t msk_wh19[10] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t sig_wh21[10] = { 0x0F, 0xB6, 0x48, 0x51, 0x81, 0xF9, 0xA7, 0x00, 0x00, 0x00 };
    if (!cnt_verify_masked(g_va.moveset.va_w19_hook,   sig_wh19, msk_wh19, sizeof(sig_wh19)) ||
        !cnt_verify_bytes(g_va.moveset.va_w21_aux_eff, sig_wh21, sizeof(sig_wh21))) {
        return 0;
    }
    if (!install_wh20_hook(1) ||
        !cnt_install_detour(g_va.moveset.va_w19_hook,      10u, (void *)sm5_ms_stub_yy_grapple_whitelist, NULL, "moveset") ||
        !cnt_install_inline_call(g_va.moveset.va_w21_aux_eff, 10u, (void *)sm5_ms_inline_bullet_aux_eff, "moveset")) {
        return 0;
    }

    g_installed = 1;
    SM5_LOGI("moveset", "moveset: active (W-H1..W-H9, W-H3b, W-H11..W-H21 | 18 weapons -> VID 2000..2067 | W-H7=%d W-H8=%d)",
                 wh7_ok, wh8_ok);
    return 1;
}

void content_moveset_log_stats(void)
{
    if (!g_installed && !g_w20_installed) return;
    SM5_LOGI("moveset", "moveset stats: wpn_g1m=%ld wpn_g1t=%ld wlview=%ld chara_ui=%ld null_mdl=%ld yy_elem=%ld mh_bul=%ld",
                 (long)g_stat_wpn_model_hits,
                 (long)g_stat_wpn_tex_hits,
                 (long)g_stat_wlview_hits,
                 (long)g_stat_chara_ui_hits,
                 (long)g_stat_null_mdl_guard,
                 (long)g_stat_yy_elem_remaps,
                 (long)g_stat_mh_bullet_remaps);
}
