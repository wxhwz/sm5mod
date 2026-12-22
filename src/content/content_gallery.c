/* ============================================================================
 * content_gallery.c - Movie <256, #15 253-Slot Subtitles, 410-Slot Gallery &
 *                     43-Track BGM Sound Test
 *
 * All localized strings are served via content_i18n.h.
 * All VAs are resolved via g_va.gallery.* (zero hardcoded VAs).
 * ============================================================================ */
#include "content_gallery.h"
#include "content_gallery_data.h"
#include "content_i18n.h"
#include "content_ui_save.h"
#include "sm5_va.h"
#include "content_common.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include <string.h>

/* ---- Config & Stats ---- */
static int g_cfg_enable_movie_ext    = 1;
static int g_cfg_gallery_unlock_all  = 0;
static int g_cfg_enable_bgm_test_ext = 1;
static int g_cfg_bgm_unlock_all      = 0;

static int g_movie_active = 0;
static int g_bgm_active   = 0;
static int g_bgm_init_rows_ready = 0;

static void apply_bgm_init_rows_patch(int unlock_all)
{
    if (!g_bgm_init_rows_ready || !g_va.gallery.va_bgm_init_rows_setnz) return;
    static const uint8_t k_orig_setnz[3] = { 0x0F, 0x95, 0xC1 };
    static const uint8_t k_patch_mov1[3] = { 0xB1, 0x01, 0x90 };
    const uint8_t *src = unlock_all ? k_patch_mov1 : k_orig_setnz;
    DWORD old_prot = 0;
    void *addr = (void *)g_va.gallery.va_bgm_init_rows_setnz;
    if (VirtualProtect(addr, 3u, PAGE_EXECUTE_READWRITE, &old_prot)) {
        memcpy(addr, src, 3u);
        VirtualProtect(addr, 3u, old_prot, &old_prot);
        FlushInstructionCache(GetCurrentProcess(), addr, 3u);
    }
}

static void on_bgm_unlock_all_changed(const sm5_param_t *p)
{
    (void)p;
    apply_bgm_init_rows_patch(g_cfg_bgm_unlock_all);
}

static volatile LONG g_stat_gallery_checks    = 0;
static volatile LONG g_stat_movie_ext_unlocks = 0;
static volatile LONG g_stat_bgm_ext_checks    = 0;
static volatile LONG g_stat_bgm_ext_unlocks   = 0;

/* ---- Runtime Relocated Tables ---- */
static const char *      __attribute__((used)) g_movie_title[CONTENT_GALLERY_MOVIE_IDS];
static uint16_t          __attribute__((used)) g_movie_thumb_uv[CONTENT_GALLERY_MOVIE_SLOTS][8];
static const char *      __attribute__((used)) g_bgm_scenario[CONTENT_GALLERY_BGM_COUNT];
static content_bgm_label_t __attribute__((used)) g_bgm_label[CONTENT_GALLERY_BGM_COUNT];

/* Shared 48-slot officer gallery buffers (accessible to content_menghuo via getters) */
static uint32_t g_officer_order_buf[48];
static uint32_t g_officer_flags_buf[48];
static int      g_gallery_max_officers = 41;

uint32_t *content_gallery_get_officer_order_buf(void) { return g_officer_order_buf; }
uint32_t *content_gallery_get_officer_flags_buf(void) { return g_officer_flags_buf; }
void      content_gallery_set_officer_count(int max_officers)
{
    if (max_officers >= 41 && max_officers <= 48) {
        g_gallery_max_officers = max_officers;
    }
}

/* ---- Parameters ---- */
static const sm5_param_t k_gallery_params[] = {
    { "Content", "EnableMovieExt",    "SM5PORT_MOVIE",       "Movie & 410-Slot Gallery",
      "Expand movie IDs <256, #15 253-slot 60fps subtitles, and 410-slot Gallery",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_enable_movie_ext, 0, 1, 0, 1, 1,
      NULL, NULL, 0, NULL, NULL, NULL },
    { "Content", "GalleryUnlockAll",  "SM5PORT_GAL_UNLOCK",  "Unlock All Gallery Movies",
      "0=PS2 progressive unlock on view/clear; 1=unlock all gallery movies",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE,    SM5_PF_NONE, &g_cfg_gallery_unlock_all, 0, 0, 0, 1, 1,
      NULL, NULL, 0, NULL, NULL, NULL },
    { "Content", "EnableBgmTestExt",  "SM5PORT_BGM_TEST",    "43-Track BGM Sound Test",
      "Expand Sound Test from 40 to 43 tracks (Tongguan/Ruxukou/Jieting)",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_enable_bgm_test_ext, 0, 1, 0, 1, 1,
      NULL, NULL, 0, NULL, NULL, NULL },
    { "Content", "BgmTestUnlockAll",  "SM5PORT_BGM_UNLOCK",  "Unlock All BGM Tracks",
      "0=strict per-track unlock; 1=unlock all 43 Sound Test tracks",
      SM5_PARAM_BOOL, SM5_APPLY_LIVE,    SM5_PF_NONE, &g_cfg_bgm_unlock_all, 0, 0, 0, 1, 1,
      NULL, NULL, 0, NULL, NULL, on_bgm_unlock_all_changed },
};

void content_gallery_register_params(void)
{
    sm5_param_register_list(k_gallery_params, SM5_ARRAY_LEN(k_gallery_params));
}

/* ---- C Helper Implementations ---- */

static int map_gallery_slot_to_save_idx(int gallery_slot)
{
    if (gallery_slot < 0 || gallery_slot >= (int)CONTENT_GALLERY_MOVIE_SLOTS) return -1;
    if (gallery_slot < 170) return gallery_slot;
    static const struct { int cid; int base; } k_sp_map[6] = {
        { 20, 170 }, { 22, 180 }, { 23, 190 }, { 27, 200 }, { 30, 210 }, { 40, 220 }
    };
    int cid = gallery_slot / 10;
    int sub = gallery_slot % 10;
    for (int i = 0; i < 6; i++) {
        if (k_sp_map[i].cid == cid) return k_sp_map[i].base + sub;
    }
    return -1;
}

uint32_t __cdecl sm5_gallery_test_movie_bit_c(int gallery_slot)
{
    InterlockedIncrement(&g_stat_gallery_checks);
    if (gallery_slot < 0 || gallery_slot >= (int)CONTENT_GALLERY_MOVIE_SLOTS) return 0u;
    if (k_gallery_movie_id_table[gallery_slot] == 0xFFu) return 0u;
    if (g_cfg_gallery_unlock_all) return 1u;
    int save_idx = map_gallery_slot_to_save_idx(gallery_slot);
    if (save_idx < 0) return 0u;
    return content_save_is_movie_unlocked(save_idx) ? 1u : 0u;
}

void __cdecl sm5_gallery_unlock_movie_bit_c(int movie_id)
{
    if (movie_id < 0 || movie_id >= (int)CONTENT_GALLERY_MOVIE_IDS) return;
    for (int slot = 0; slot < (int)CONTENT_GALLERY_MOVIE_SLOTS; slot++) {
        if ((int)k_gallery_movie_id_table[slot] == movie_id) {
            int save_idx = map_gallery_slot_to_save_idx(slot);
            if (save_idx >= 0) {
                content_save_set_movie_unlocked(save_idx);
                if (save_idx >= 170) {
                    InterlockedIncrement(&g_stat_movie_ext_unlocks);
                }
            }
            return;
        }
    }
}

static int is_sp_char_gallery(int cid)
{
    return (cid == 20 || cid == 22 || cid == 23 || cid == 27 || cid == 30 || cid == 40);
}

/* Replacement for RG_Gallery_BuildCategoryFlags_R244 (0x005E4D00, __stdcall, 1 arg).
 * Populates external g_officer_order_buf[48] & g_officer_flags_buf[48] for up to
 * g_gallery_max_officers (41 vanilla, 42 with Meng Huo), preventing +0x104B4/+0x10558 overflow. */
static char * __stdcall sm5_detour_gallery_build_cat_impl(uint8_t *p_ctx)
{
    typedef uint8_t *(__cdecl *fn_ts_t)(void);
    uint8_t *p_ts = ((fn_ts_t)g_va.ui.fn_tableset_get)();
    const uint8_t *p_fg = (const uint8_t *)g_va.gallery.dat_gallery_order_41;
    const sm5_content_offsets_t *co = &cnt_exe_profile()->content_offs;
    uint32_t gal_base = co->camp_gal_base_off ? co->camp_gal_base_off : 0x10460u;
    uint32_t *p_order_ctx = (uint32_t *)(p_ctx + gal_base + 0x54u); /* TW 0x104B4, EN 0x13060 */
    uint32_t *p_flags_ctx = (uint32_t *)(p_ctx + gal_base + 0xF8u); /* TW 0x10558, EN 0x13104 */
    const int max_officers = g_gallery_max_officers;
    int write_idx = 0;

    for (int g = 0; g < 4; g++) {
        const uint8_t *row = p_fg + g * 13;
        int n = 0;
        while (n < 13 && (int)row[n] < max_officers) {
            n++;
        }
        for (int k = 0; k < n && write_idx < max_officers; k++) {
            uint32_t cid = (uint32_t)row[k];
            g_officer_order_buf[write_idx] = cid;
            if (write_idx < 41) {
                p_order_ctx[write_idx] = cid;
            }
            write_idx++;
        }
    }

    for (int cid = 0; cid < max_officers; cid++) {
        uint32_t f = 0u;
        const content_officer_save_t *os = content_save_get_officer_ptr(p_ts, cid);
        if (os && os->unlocked != 0u) {
            f = (cid <= 16 || is_sp_char_gallery(cid)) ? 0x1Fu : 0x0Fu;
            if (os->level >= 0x31u) {
                f |= 0x20u;
            }
        }
        g_officer_flags_buf[cid] = f;
        if (cid < 41) {
            p_flags_ctx[cid] = f;
        }
    }

    return (char *)p_ts;
}

void __cdecl sm5_gallery_unlock_bgm_bit_c(int bgm_id)
{
    if (bgm_id < 0 || bgm_id >= 64) return;
    for (int slot = 0; slot < (int)CONTENT_GALLERY_BGM_COUNT; slot++) {
        if ((int)k_gallery_bgm_id_table[slot] == bgm_id) {
            content_save_set_bgm_unlocked(slot);
            if (slot >= 40) {
                InterlockedIncrement(&g_stat_bgm_ext_unlocks);
            }
            return;
        }
    }
}

uint32_t __cdecl sm5_gallery_is_bgm_slot_unlocked_c(int track_slot)
{
    if (track_slot < 0 || track_slot >= (int)CONTENT_GALLERY_BGM_COUNT) return 0u;
    if (track_slot >= 40) {
        InterlockedIncrement(&g_stat_bgm_ext_checks);
    }
    if (g_cfg_bgm_unlock_all) return 1u;
    return content_save_is_bgm_unlocked(track_slot) ? 1u : 0u;
}

/* ---- x86 Assembly Stubs ---- */

extern void sm5_detour_test_movie_bit(void);
extern void sm5_detour_unlock_movie_bit(void);
extern void sm5_stub_result_commit_unlock_movie(void);
extern void sm5_detour_unlock_bgm_bit(void);
extern void sm5_stub_bgm_preview_unlock_chk(void);
extern void sm5_stub_bgm_detail_unlock_chk(void);

__asm__(
".text\n"

/* 0x0060EE90 (TW) / 0x0060D7A0 (EN):
 * bool __userpurge RG_SaveData_TestMovieUnlockBit_R249@<al>(int gallery_slot@<eax>, void *p_ts@stack)
 * Callee MUST clean the 4-byte p_ts stack argument (ret 4); using bare ret leaks 4B on stack and
 * corrupts caller's pop edi/esi/ebx in GalleryMovieTab_Update (TW 0x005E5E40 / EN 0x005E4A30),
 * aborting Officer Gallery mid-fade and stranding the game on a permanent black screen. */
".globl _sm5_detour_test_movie_bit\n"
"_sm5_detour_test_movie_bit:\n"
"    push ecx\n"
"    push edx\n"
"    push eax\n"
"    call _sm5_gallery_test_movie_bit_c\n"
"    add  esp, 4\n"
"    pop  edx\n"
"    pop  ecx\n"
"    ret  4\n"

/* 0x0060EED0: eax = movie_id -> unlocks bit */
".globl _sm5_detour_unlock_movie_bit\n"
"_sm5_detour_unlock_movie_bit:\n"
"    push ecx\n"
"    push edx\n"
"    push eax\n"
"    call _sm5_gallery_unlock_movie_bit_c\n"
"    add  esp, 4\n"
"    pop  edx\n"
"    pop  ecx\n"
"    ret\n"

/* 0x42CF73 & 0x42CFCA: inline call replacement; eax = movie_id */
".globl _sm5_stub_result_commit_unlock_movie\n"
"_sm5_stub_result_commit_unlock_movie:\n"
"    push eax\n"
"    push ecx\n"
"    push edx\n"
"    push eax\n"
"    call _sm5_gallery_unlock_movie_bit_c\n"
"    add  esp, 4\n"
"    pop  edx\n"
"    pop  ecx\n"
"    pop  eax\n"
"    ret\n"

/* 0x0060EE50: eax = bgm_id -> unlocks BGM bit */
".globl _sm5_detour_unlock_bgm_bit\n"
"_sm5_detour_unlock_bgm_bit:\n"
"    push ecx\n"
"    push edx\n"
"    push eax\n"
"    call _sm5_gallery_unlock_bgm_bit_c\n"
"    add  esp, 4\n"
"    pop  edx\n"
"    pop  ecx\n"
"    ret\n"

/* 0x005D2A39 (12B): ecx = track_slot, bl = 0, [esp+4] has return addr!
 * Original 12B: cmp [ecx+esi+20h], bl; fst dword ptr [esp+4]; fstp dword ptr [esp]; push ebx.
 * Note: 0x005D2A29 pushes a single 0.0f via fldz, so [esp+4] MUST use fst (no pop) before fstp [esp].
 * Also 0x005D2A2E loads live xmm0 (f_volume = 1.0f) consumed by PlaySE2D at 0x005D2A4C, so save/restore xmm0. */
".globl _sm5_stub_bgm_preview_unlock_chk\n"
"_sm5_stub_bgm_preview_unlock_chk:\n"
"    pop  eax\n"                    /* return address */
"    fst  dword ptr [esp + 4]\n"
"    fstp dword ptr [esp]\n"
"    push ebx\n"
"    push eax\n"                    /* save return address */
"    push ecx\n"
"    push edx\n"
"    sub  esp, 16\n"
"    movups [esp], xmm0\n"
"    push ecx\n"                    /* arg: track_slot */
"    call _sm5_gallery_is_bgm_slot_unlocked_c\n"
"    add  esp, 4\n"
"    movups xmm0, [esp]\n"
"    add  esp, 16\n"
"    pop  edx\n"
"    pop  ecx\n"
"    test al, al\n"                 /* ZF=1 if locked, ZF=0 if unlocked */
"    ret\n"

/* 0x005D2D94 (7B): mov eax, [esi+48h]; mov cl, [eax+esi+20h] -> cl = unlocked(0/1) */
".globl _sm5_stub_bgm_detail_unlock_chk\n"
"_sm5_stub_bgm_detail_unlock_chk:\n"
"    mov  eax, dword ptr [esi + 0x48]\n"
"    push eax\n"
"    push edx\n"
"    push eax\n"
"    call _sm5_gallery_is_bgm_slot_unlocked_c\n"
"    add  esp, 4\n"
"    mov  cl, al\n"
"    pop  edx\n"
"    pop  eax\n"
"    ret\n"
);

/* ---- Patch Helpers ---- */

static int patch_imm32(uintptr_t va, const uint8_t *exp, size_t len, size_t off, uint32_t val)
{
    return cnt_patch_imm32_ex(va, exp, len, off, val, "gallery");
}

static int patch_u8(uintptr_t va, const uint8_t *exp, size_t len, size_t off, uint8_t val)
{
    if (!cnt_verify_bytes(va, exp, len)) {
        SM5_LOGE("gallery", "byte mismatch at 0x%08X", (unsigned)va);
        return 0;
    }
    return cnt_write_bytes(va + off, &val, 1, "gallery");
}

static void build_movie_runtime_tables(void)
{
    const sm5_exe_profile_t *prof = cnt_exe_profile();
    uint32_t stock_mov = (prof && prof->stock_movie_count) ? prof->stock_movie_count : 192u;
    if (stock_mov < 192u) stock_mov = 192u;
    if (stock_mov > CONTENT_GALLERY_MOVIE_IDS) stock_mov = CONTENT_GALLERY_MOVIE_IDS;
    const char *const *stock_titles = (const char *const *)g_va.gallery.dat_movie_title_192;
    for (uint32_t i = 0; i < stock_mov; i++) {
        g_movie_title[i] = stock_titles[i];
    }
    for (uint32_t i = stock_mov; i < CONTENT_GALLERY_MOVIE_IDS; i++) {
        g_movie_title[i] = content_i18n_movie_title_ext(i - 192u);
    }

    memset(g_movie_thumb_uv, 0, sizeof(g_movie_thumb_uv));
    /* Copy 171 entries: [0..169] vanilla movie slots + [170] (0xAA) locked-movie '?' placeholder */
    memcpy(g_movie_thumb_uv, (const void *)g_va.gallery.dat_movie_thumb_uv_170, 171u * 16u);
    static const int k_sp_cids[6] = { 20, 22, 23, 27, 30, 40 };
    for (int g = 0; g < 6; g++) {
        for (int k = 0; k < 10; k++) {
            memcpy(g_movie_thumb_uv[k_sp_cids[g] * 10 + k], k_gallery_thumb_uv_sp[g * 10 + k], 16u);
        }
    }
}

static void build_bgm_runtime_tables(void)
{
    const char *const *stock_bgm_scen = (const char *const *)g_va.gallery.dat_bgm_scen_40;
    for (uint32_t i = 0; i < 40u; i++) {
        g_bgm_scenario[i] = stock_bgm_scen[i];
    }
    for (uint32_t i = 0; i < CONTENT_I18N_BGM_EXT_COUNT; i++) {
        g_bgm_scenario[40u + i] = content_i18n_bgm_scen_ext(i);
    }

    const content_bgm_label_t *stock_bgm_lbl = (const content_bgm_label_t *)g_va.gallery.dat_bgm_label_40;
    memcpy(g_bgm_label, stock_bgm_lbl, 40u * sizeof(content_bgm_label_t));
    for (uint32_t i = 0; i < CONTENT_I18N_BGM_EXT_COUNT; i++) {
        g_bgm_label[40u + i] = *content_i18n_bgm_label_ext(i);
    }
}

static int install_movie_and_gallery_hooks(void)
{
    const sm5_exe_profile_t *prof = cnt_exe_profile();
    const sm5_content_offsets_t *co = &prof->content_offs;
    uint32_t stock_mov = (prof && prof->stock_movie_count) ? prof->stock_movie_count : 192u;
    uint32_t gal_cnt_off = co->camp_gallery_cnt_off ? co->camp_gallery_cnt_off : 0x1430u;

    uint8_t e_cmp_eax_c0[5]  = { 0x3D, 0,0,0,0 };
    uint8_t e_cmp_edi_c0[6]  = { 0x81, 0xFF, 0,0,0,0 };
    uint8_t e_mov_ims_c0[10] = { 0xC7, 0x83, 0,0,0,0, 0,0,0,0 };
    static const uint8_t e_cmp_eax_bc[5] = { 0x3D, 0xBC, 0x00, 0x00, 0x00 };

    memcpy(e_cmp_eax_c0 + 1, &stock_mov, 4u);
    memcpy(e_cmp_edi_c0 + 2, &stock_mov, 4u);
    memcpy(e_mov_ims_c0 + 2, &gal_cnt_off, 4u);
    memcpy(e_mov_ims_c0 + 6, &stock_mov, 4u);

    if (!patch_imm32(g_va.gallery.va_movie_gates[0], e_cmp_eax_c0,  5, 1, 0x100u) ||
        !patch_imm32(g_va.gallery.va_movie_gates[1], e_cmp_edi_c0,  6, 2, 0x100u) ||
        !patch_imm32(g_va.gallery.va_movie_gates[2], e_mov_ims_c0, 10, 6, 0x100u) ||
        !patch_imm32(g_va.gallery.va_movie_gates[3], e_cmp_eax_c0,  5, 1, 0x100u) ||
        !patch_imm32(g_va.gallery.va_movie_gates[4], e_cmp_eax_bc,  5, 1, 0xFCu)  ||
        !patch_imm32(g_va.gallery.va_movie_gates[5], e_cmp_eax_bc,  5, 1, 0xFCu)) {
        SM5_LOGE("gallery", "movie/subtitle gate patches failed");
        return 0;
    }

    uint32_t mid_va   = (uint32_t)(uintptr_t)k_gallery_movie_id_table;
    uint32_t title_va = (uint32_t)(uintptr_t)g_movie_title;
    uint32_t uv_va    = (uint32_t)(uintptr_t)g_movie_thumb_uv;

    static const uint8_t e_mid_5ec3[7] = { 0x0F, 0xB6, 0xBF, 0xF0, 0x2A, 0x72, 0x00 };
    static const uint8_t e_mid_67af[7] = { 0x0F, 0xB6, 0x87, 0xF0, 0x2A, 0x72, 0x00 };
    static const uint8_t e_ttl_67c2[7] = { 0x8B, 0x0C, 0x85, 0xB8, 0x0C, 0x75, 0x00 };
    static const uint8_t e_uv_6c8c[6]  = { 0x8D, 0x89, 0x60, 0x09, 0x71, 0x00 };

    if (!patch_imm32(g_va.gallery.va_gallery_relocs[0], e_mid_5ec3, 7, 3, mid_va) ||
        !patch_imm32(g_va.gallery.va_gallery_relocs[1], e_mid_67af, 7, 3, mid_va) ||
        !patch_imm32(g_va.gallery.va_gallery_relocs[2], e_ttl_67c2, 7, 3, title_va) ||
        !patch_imm32(g_va.gallery.va_gallery_relocs[3], e_uv_6c8c,  6, 2, uv_va)) {
        SM5_LOGE("gallery", "gallery table relocations failed");
        return 0;
    }

    /* M5-G1: Gallery inline unlock check (59B) */
    {
        uintptr_t chk_va  = g_va.gallery.va_gallery_grid_chk;
        uintptr_t skip_va = g_va.gallery.va_gallery_grid_skip;
        static const uint8_t e_g1_head[13] = {
            0xE8, 0x00, 0x00, 0x00, 0x00, 0x8B, 0xCF, 0x81, 0xE1, 0x07, 0x00, 0x00, 0x80
        };
        static const uint8_t m_g1_head[13] = {
            0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
        };
        static const uint8_t e_g1_tail[4] = { 0x84, 0x00, 0x74, 0x00 };
        static const uint8_t m_g1_tail[4] = { 0xFF, 0x00, 0xFF, 0x00 };
        if (!cnt_verify_masked(chk_va, e_g1_head, m_g1_head, sizeof(e_g1_head)) ||
            !cnt_verify_masked(chk_va + 55u, e_g1_tail, m_g1_tail, sizeof(e_g1_tail))) {
            SM5_LOGE("gallery", "M5-G1 byte mismatch at 0x%08X", (unsigned)chk_va);
            return 0;
        }
        uint8_t blk[59];
        memset(blk, 0x90, sizeof(blk));
        blk[0] = 0x57u; /* push edi */
        blk[1] = 0xE8u; /* call sm5_gallery_test_movie_bit_c */
        int32_t rel_call = (int32_t)((uintptr_t)&sm5_gallery_test_movie_bit_c - (chk_va + 1u + 5u));
        memcpy(&blk[2], &rel_call, 4);
        blk[6] = 0x83u; blk[7] = 0xC4u; blk[8] = 0x04u; /* add esp, 4 */
        blk[9] = 0x84u; blk[10] = 0xC0u;                /* test al, al */
        blk[11] = 0x74u;                                /* jz short skip_va */
        int32_t rel_jz = (int32_t)(skip_va - (chk_va + 13u));
        if (rel_jz < -128 || rel_jz > 127) {
            SM5_LOGE("gallery", "M5-G1 jz rel8 out of range (%d)", (int)rel_jz);
            return 0;
        }
        blk[12] = (uint8_t)(int8_t)rel_jz;
        if (!cnt_write_bytes(chk_va, blk, sizeof(blk), "gallery")) {
            SM5_LOGE("gallery", "failed writing M5-G1 block");
            return 0;
        }
    }

    static const uint8_t e_60ee90[8]  = { 0x8B, 0xC8, 0x81, 0xE1, 0x07, 0x00, 0x00, 0x80 };
    static const uint8_t e_60eed0[13] = {
        0x33, 0xC9, 0x0F, 0xB6, 0x91, 0x00, 0x00, 0x00, 0x00, 0x3B, 0xD0, 0x74, 0x0C
    };
    static const uint8_t m_60eed0[13] = {
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF
    };
    static const uint8_t e_5e4d00[5]  = { 0x51, 0x53, 0x55, 0x56, 0x57 };

    if (!cnt_verify_bytes(g_va.gallery.fn_test_movie_bit, e_60ee90, sizeof(e_60ee90)) ||
        !cnt_install_detour(g_va.gallery.fn_test_movie_bit, 8, (void *)sm5_detour_test_movie_bit, NULL, "gallery") ||
        !cnt_verify_masked(g_va.gallery.fn_unlock_movie_bit, e_60eed0, m_60eed0, sizeof(e_60eed0)) ||
        !cnt_install_detour(g_va.gallery.fn_unlock_movie_bit, 9, (void *)sm5_detour_unlock_movie_bit, NULL, "gallery") ||
        !cnt_verify_bytes(g_va.gallery.fn_build_cat_flags, e_5e4d00, sizeof(e_5e4d00)) ||
        !cnt_install_detour(g_va.gallery.fn_build_cat_flags, 5, (void *)sm5_detour_gallery_build_cat_impl, NULL, "gallery")) {
        SM5_LOGE("gallery", "unlock/category detours failed");
        return 0;
    }

    static const uint8_t e_rc1_h[9]  = { 0x33, 0xC9, 0x0F, 0xB6, 0x91, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t m_rc1_h[9]  = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t e_rc1_t[7]  = { 0x08, 0x94, 0x18, 0xB9, 0x00, 0x00, 0x00 };
    static const uint8_t e_rc2_h[13] = {
        0x33, 0xC9, 0x8D, 0x64, 0x24, 0x00, 0x0F, 0xB6, 0x91, 0x00, 0x00, 0x00, 0x00
    };
    static const uint8_t m_rc2_h[13] = {
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00
    };
    if (!cnt_verify_masked(g_va.gallery.va_commit_movie_1, e_rc1_h, m_rc1_h, sizeof(e_rc1_h)) ||
        !cnt_verify_bytes(g_va.gallery.va_commit_movie_1 + 62u, e_rc1_t, sizeof(e_rc1_t)) ||
        !cnt_install_inline_call(g_va.gallery.va_commit_movie_1, 69, (void *)sm5_stub_result_commit_unlock_movie, "gallery") ||
        !cnt_verify_masked(g_va.gallery.va_commit_movie_2, e_rc2_h, m_rc2_h, sizeof(e_rc2_h)) ||
        !cnt_verify_bytes(g_va.gallery.va_commit_movie_2 + 66u, e_rc1_t, sizeof(e_rc1_t)) ||
        !cnt_install_inline_call(g_va.gallery.va_commit_movie_2, 73, (void *)sm5_stub_result_commit_unlock_movie, "gallery")) {
        SM5_LOGE("gallery", "Result_CommitSaveAndUnlocks movie unlock hooks failed");
        return 0;
    }

    return 1;
}

static int install_bgm_test_hooks(void)
{
    static const uint8_t e_b1[5]       = { 0xB8, 0x28, 0x00, 0x00, 0x00 };
    static const uint8_t e_b2[7]       = { 0xC7, 0x45, 0x50, 0x28, 0x00, 0x00, 0x00 };
    static const uint8_t e_b3[7]       = { 0xC7, 0x46, 0x50, 0x28, 0x00, 0x00, 0x00 };
    static const uint8_t e_b4[5]       = { 0xB9, 0x28, 0x00, 0x00, 0x00 };
    static const uint8_t e_b5[3]       = { 0x83, 0xFE, 0x28 };
    static const uint8_t e_b8[3]       = { 0x83, 0xF8, 0x28 };
    static const uint8_t e_b9[7]       = { 0xC7, 0x46, 0x48, 0x27, 0x00, 0x00, 0x00 };
    static const uint8_t e_b10[4]      = { 0x83, 0x7E, 0x48, 0x27 };
    static const uint8_t e_b_cmd_cmp[7]  = { 0x83, 0x00, 0x78, 0x1A, 0x00, 0x00, 0x28 };
    static const uint8_t m_b_cmd_cmp[7]  = { 0xFF, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    static const uint8_t e_b_cmd_init[10]= { 0xC7, 0x81, 0x78, 0x1A, 0x00, 0x00, 0x28, 0x00, 0x00, 0x00 };
    static const uint8_t e_b_lay_init[7] = { 0xC7, 0x46, 0x64, 0x28, 0x00, 0x00, 0x00 };
    static const uint8_t e_b1_en_dual[14]= {
        0xC7, 0x46, 0x4C, 0x28, 0x00, 0x00, 0x00,
        0xC7, 0x46, 0x50, 0x28, 0x00, 0x00, 0x00
    };
    uint8_t b43 = 43u;
    uint32_t v43 = 43u;

    const uintptr_t *im = g_va.gallery.va_bgm_imms;
    int im3_ok = 0;
    if (cnt_verify_bytes(im[3], e_b1, 5)) {
        im3_ok = cnt_write_bytes(im[3] + 1u, &v43, 4u, "gallery");
    } else if (cnt_verify_bytes(im[3], e_b1_en_dual, 14)) {
        im3_ok = cnt_write_bytes(im[3] + 3u, &v43, 4u, "gallery") &&
                 cnt_write_bytes(im[3] + 10u, &v43, 4u, "gallery");
    }

    if (!patch_imm32(im[0],  e_b_cmd_init, 10, 6, 43u) ||
        !cnt_verify_masked(im[1], e_b_cmd_cmp, m_b_cmd_cmp, 7) ||
        !cnt_write_bytes(im[1] + 6u, &b43, 1u, "gallery") ||
        !cnt_verify_masked(im[2], e_b_cmd_cmp, m_b_cmd_cmp, 7) ||
        !cnt_write_bytes(im[2] + 6u, &b43, 1u, "gallery") ||
        !im3_ok ||
        !patch_imm32(im[4],  e_b4,          5, 1, 43u) ||
        !patch_imm32(im[5],  e_b1,          5, 1, 43u) ||
        !patch_imm32(im[6],  e_b3,          7, 3, 43u) ||
        !patch_imm32(im[7],  e_b2,          7, 3, 43u) ||
        !patch_imm32(im[8],  e_b3,          7, 3, 43u) ||
        !patch_imm32(im[9],  e_b4,          5, 1, 43u) ||
        !patch_imm32(im[10], e_b_lay_init,  7, 3, 43u) ||
        !patch_u8   (im[11], e_b5,          3, 2, 43u) ||
        !patch_u8   (im[12], e_b5,          3, 2, 43u) ||
        !patch_u8   (im[13], e_b5,          3, 2, 43u) ||
        !patch_u8   (im[14], e_b8,          3, 2, 43u) ||
        !patch_imm32(im[15], e_b9,          7, 3, 42u) ||
        !patch_u8   (im[16], e_b10,         4, 3, 42u)) {
        SM5_LOGE("gallery", "BGM immediate patches failed");
        return 0;
    }

    uint32_t bgm_id_va   = (uint32_t)(uintptr_t)k_gallery_bgm_id_table;
    uint32_t bgm_scen_va = (uint32_t)(uintptr_t)g_bgm_scenario;
    uint32_t bgm_lbl1_va = (uint32_t)(uintptr_t)&g_bgm_label[0].line1;
    uint32_t bgm_lbl2_va = (uint32_t)(uintptr_t)&g_bgm_label[0].line2;

    static const uint8_t e_bid_3881[6] = { 0x38, 0x81, 0xC8, 0x2A, 0x72, 0x00 };
    static const uint8_t e_bid_3899[6] = { 0x38, 0x99, 0xC8, 0x2A, 0x72, 0x00 };
    static const uint8_t e_bid_80b9[6] = { 0x80, 0xB9, 0xC8, 0x2A, 0x72, 0x00 };
    static const uint8_t e_bid_ca84[7] = { 0x0F, 0xB6, 0x80, 0xC8, 0x2A, 0x72, 0x00 };
    static const uint8_t e_bid_d303[7] = { 0x0F, 0xB6, 0x9E, 0xC8, 0x2A, 0x72, 0x00 };
    static const uint8_t e_bsc_ca85[7] = { 0x8B, 0x04, 0x85, 0xD8, 0x0A, 0x75, 0x00 };
    static const uint8_t e_bsc_d383[7] = { 0x8B, 0x00, 0xB5, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t m_bsc_d383[7] = { 0xFF, 0x00, 0xFF, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t e_bl1_d389[7] = { 0x8B, 0x04, 0xF5, 0x78, 0x0B, 0x75, 0x00 };
    static const uint8_t e_bl2_d38e[7] = { 0x8B, 0x34, 0xF5, 0x7C, 0x0B, 0x75, 0x00 };

    const uintptr_t *rl = g_va.gallery.va_bgm_relocs;
    if (!patch_imm32(rl[0],  e_bid_3881, 6, 2, bgm_id_va) ||
        !patch_imm32(rl[1],  e_bid_3881, 6, 2, bgm_id_va) ||
        !patch_imm32(rl[2],  e_bid_3899, 6, 2, bgm_id_va) ||
        !patch_imm32(rl[3],  e_bid_3899, 6, 2, bgm_id_va) ||
        !patch_imm32(rl[4],  e_bid_80b9, 6, 2, bgm_id_va) ||
        !patch_imm32(rl[5],  e_bid_ca84, 7, 3, bgm_id_va) ||
        !patch_imm32(rl[6],  e_bid_d303, 7, 3, bgm_id_va) ||
        !patch_imm32(rl[7],  e_bsc_ca85, 7, 3, bgm_scen_va) ||
        !cnt_verify_masked(rl[8], e_bsc_d383, m_bsc_d383, 7) ||
        !cnt_write_bytes(rl[8] + 3u, &bgm_scen_va, 4u, "gallery") ||
        !patch_imm32(rl[9],  e_bl1_d389, 7, 3, bgm_lbl1_va) ||
        !patch_imm32(rl[10], e_bl2_d38e, 7, 3, bgm_lbl2_va)) {
        SM5_LOGE("gallery", "BGM table relocations failed");
        return 0;
    }

    static const uint8_t e_60ee50[9] = { 0x33, 0xC9, 0x0F, 0xB6, 0x91, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t m_60ee50[9] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
    if (!cnt_verify_masked(g_va.gallery.fn_unlock_bgm_bit, e_60ee50, m_60ee50, sizeof(e_60ee50)) ||
        !cnt_install_detour(g_va.gallery.fn_unlock_bgm_bit, 9, (void *)sm5_detour_unlock_bgm_bit, NULL, "gallery")) {
        SM5_LOGE("gallery", "UnlockBgmBit detour failed");
        return 0;
    }

    static const uint8_t e_bgm_prev[12] = {
        0x38, 0x5C, 0x31, 0x20, 0xD9, 0x54, 0x24, 0x04, 0xD9, 0x1C, 0x24, 0x53
    };
    static const uint8_t e_bgm_det[7] = {
        0x8B, 0x46, 0x48, 0x8A, 0x4C, 0x30, 0x20
    };
    if (!cnt_verify_bytes(g_va.gallery.va_bgm_prev_chk, e_bgm_prev, sizeof(e_bgm_prev)) ||
        !cnt_install_inline_call(g_va.gallery.va_bgm_prev_chk, 12, (void *)sm5_stub_bgm_preview_unlock_chk, "gallery") ||
        !cnt_verify_bytes(g_va.gallery.va_bgm_det_chk, e_bgm_det, sizeof(e_bgm_det)) ||
        !cnt_install_inline_call(g_va.gallery.va_bgm_det_chk, 7, (void *)sm5_stub_bgm_detail_unlock_chk, "gallery")) {
        SM5_LOGE("gallery", "BGM per-track unlock hooks failed");
        return 0;
    }

    if (g_va.gallery.va_bgm_init_rows_setnz) {
        static const uint8_t e_setnz[3] = { 0x0F, 0x95, 0xC1 };
        if (cnt_verify_bytes(g_va.gallery.va_bgm_init_rows_setnz, e_setnz, 3)) {
            g_bgm_init_rows_ready = 1;
            if (g_cfg_bgm_unlock_all) {
                apply_bgm_init_rows_patch(1);
            }
        } else {
            SM5_LOGW("gallery", "BgmTestUnlockAll InitRows signature mismatch at 0x%08X (live toggle disabled)",
                     (unsigned)g_va.gallery.va_bgm_init_rows_setnz);
        }
    }

    return 1;
}

int content_gallery_install(void)
{
    if (!g_cfg_enable_movie_ext && !g_cfg_enable_bgm_test_ext) {
        SM5_LOGI("gallery", "disabled via config");
        return 1;
    }
    if (!sm5_exe_has_cap(SM5_CAP_CONTENT_B2)) {
        SM5_LOGI("gallery", "skipped cleanly (SM5_CAP_CONTENT_B2 not set on active EXE profile)");
        return 1;
    }

    if (g_cfg_enable_movie_ext) {
        if (!g_va.gallery.dat_movie_title_192 || !g_va.gallery.dat_movie_thumb_uv_170 ||
            !g_va.gallery.va_movie_gates[0]) {
            SM5_LOGW("gallery", "skipping Movie/Gallery expansion (incomplete EXE profile VAs)");
        } else {
            build_movie_runtime_tables();
            if (!install_movie_and_gallery_hooks()) return 0;
            g_movie_active = 1;
        }
    }
    if (g_cfg_enable_bgm_test_ext) {
        if (!g_va.gallery.dat_bgm_scen_40 || !g_va.gallery.dat_bgm_label_40 ||
            !g_va.gallery.fn_unlock_bgm_bit || !g_va.gallery.va_bgm_prev_chk ||
            !g_va.gallery.va_bgm_det_chk) {
            SM5_LOGW("gallery", "skipping 43-track BGM Sound Test expansion (incomplete EXE profile VAs)");
        } else {
            build_bgm_runtime_tables();
            if (!install_bgm_test_hooks()) return 0;
            g_bgm_active = 1;
        }
    }

    SM5_LOGI("gallery", "ACTIVE (movie_ext=%d gal_all=%d | bgm_ext=%d bgm_all=%d | 253 sub + 410 gal + 43 BGM)",
             g_movie_active, g_cfg_gallery_unlock_all, g_bgm_active, g_cfg_bgm_unlock_all);
    return 1;
}

void content_gallery_log_stats(void)
{
    SM5_LOGI("gallery", "stats: movie=%d bgm=%d gal_chk=%ld mov_ext_u=%ld bgm_chk=%ld bgm_ext_u=%ld",
             g_movie_active, g_bgm_active,
             (long)g_stat_gallery_checks, (long)g_stat_movie_ext_unlocks,
             (long)g_stat_bgm_ext_checks, (long)g_stat_bgm_ext_unlocks);
}
