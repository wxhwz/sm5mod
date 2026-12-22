/* ============================================================================
 * content_musou.c - 23-Slot Musou Mode, 7-Char 3D Carousel Ring,
 *                   Narration Map Markers / 72 SP Voices, CamEnd Result Cards,
 *                   Interrupt Save/Load & Full Unlock Integration
 *
 * Implements M4:
 *   - 23-slot bijection: slots 0..16 = vanilla, slots 17..22 = {22,20,27,23,30,40}
 *     (Cao Pi, Zhang He, Ling Tong, Taishi Ci, Ma Chao, Yueying).
 *   - Relocates all 6 Musou static tables (23 rows, movie empty sentinel 0xFF,
 *     including officer masks) + 5 UI tables (nameplates #5 tex[36], stsel
 *     portraits #28 tex[37..48] & anchors, narration cast 276x5 & map coords
 *     29x2, stend result cards #44 tex[3]).
 *   - Replaces CCamSelRoutine 3D ring with external 8-slot ring buffer & safe
 *     8-slot sort (eliminates vanilla 5-slot stack overflow crash on 7-officer
 *     Wei/Wu/Shu factions).
 *   - Remaps SP narration voices (v3 >= 204 -> 4529..4600 in voice_ext.bin) and
 *     routes battle_group 24..28 map tags to #46 narration_t.lzp tex[4].
 *   - Upgrades empty Musou slot sentinel (17 -> 23) and fixes CMusouSaveLoad
 *     face icon lookup to map musou_slot -> real char_id.
 *   - Integrates all +0x29C5 cleared checks with sidecar save v3 and disables
 *     old 6 SP battle-target unlock rows in dat_old_unlock_tbl.
 * ============================================================================ */
#include "content_musou.h"
#include "content_musou_data.h"
#include "content_ui_save.h"
#include "sm5_va.h"
#include "content_common.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include <math.h>
#include <string.h>

#define SM5_MUSOU_COUNT          23u
#define SM5_CAMSEL_MAX_MEMBERS   8u
#define SM5_CAMSEL_QUAD_STRIDE   208u /* 4 x 52B CPrimSprt per character */

/* ---- Config & Stats ---- */
static int g_cfg_enable = 1;
static int g_installed  = 0;

static volatile LONG g_stat_ring_layouts = 0;
static volatile LONG g_stat_narr_voice_remaps = 0;

static const sm5_param_t k_musou_params[] = {
    { "Content", "EnableMusouExt", "SM5PORT_MUSOU", "23-Slot Musou Mode (SP)",
      "Expand Musou Mode from 17 to 23 campaigns (6 PS2 Special campaigns, 7-char 3D ring, 72 SP voices)",
      SM5_PARAM_BOOL, SM5_APPLY_RESTART, SM5_PF_NONE, &g_cfg_enable, 0, 1, 0, 1, 1,
      NULL, NULL, 0, NULL, NULL, NULL },
};

void content_musou_register_params(void)
{
    sm5_param_register_list(k_musou_params, SM5_ARRAY_LEN(k_musou_params));
}

int content_musou_is_enabled(void)
{
    return g_cfg_enable;
}

int content_musou_is_active(void)
{
    return g_installed;
}

/* ---- Runtime VA Mirrors & Per-EXE Offsets for Assembly Stubs (zero hardcoded VAs) ---- */
static uint32_t g_fn_camsel_layout_card __attribute__((used)) = 0u;
static uint32_t g_fn_coord_xform_apply  __attribute__((used)) = 0u;
static uint32_t g_fn_face_icon_set_uv   __attribute__((used)) = 0u;
static uint32_t g_camsel_cur_slot_off   __attribute__((used)) = 0x4B6Cu; /* TW: 0x4B6C, EN: 0x74AC */
static uint32_t g_camsel_ring_arr_off   = 0x4F84u; /* TW: 0x4F84, EN: 0x78C4 */
static uint32_t g_camsel_ring_state_off = 0x4FE4u; /* TW: 0x4FE4, EN: 0x7924 */

/* ============================================================================
 * 23-Slot Bijection (slot 0..22 <-> char_id 0..40)
 * ============================================================================ */

static const int k_sp_slot_to_char[6] = { 22, 20, 27, 23, 30, 40 };

int content_musou_slot_to_char(int musou_slot)
{
    if (musou_slot >= 0 && musou_slot < 17) return musou_slot;
    if (musou_slot >= 17 && musou_slot < 23) return k_sp_slot_to_char[musou_slot - 17];
    return 0;
}

int content_musou_char_to_slot(int char_id)
{
    if (char_id >= 0 && char_id < 17) return char_id;
    switch (char_id) {
        case 22: return 17; /* Cao Pi */
        case 20: return 18; /* Zhang He */
        case 27: return 19; /* Ling Tong */
        case 23: return 20; /* Taishi Ci */
        case 30: return 21; /* Ma Chao */
        case 40: return 22; /* Yueying */
        default: return -1;
    }
}

/* ============================================================================
 * Relocated UI UV Tables & External 8-Slot CCamSelRoutine Ring State
 * ============================================================================ */

static uint16_t __attribute__((used)) g_musou_nameplate_uv[SM5_MUSOU_COUNT][8];
static uint16_t __attribute__((used)) g_stsel_portrait_uv[2 + SM5_MUSOU_COUNT * 2][8];
static uint16_t __attribute__((used)) g_stend_card_uv[29][8];

/* #46/#47 narration_*.lzp tex[4] atlas rect (512x512 BGRA8 2x HD, 1x5 Special battle map tags:
 * width = 288 on TW [144x40 x2], 480 on EN [240x40 x2], initialized from content_offs.narr_tex4_w) */
static uint16_t __attribute__((used)) g_narr_tex4_rect[8] = {
    4, 4, 0, 0, 288, 400, 512, 512
};

/* External CCamSelRoutine 4x8 member matrix (replaces p_camsel+0x54 [4][5]) */
int32_t __attribute__((used)) g_sm5_camsel_members[4][SM5_CAMSEL_MAX_MEMBERS];

/* External 8-character x 4-quad (8 * 208B = 1664B) ring sprite buffer */
static uint8_t __attribute__((aligned(16))) g_camsel_ring_quads[SM5_CAMSEL_MAX_MEMBERS * SM5_CAMSEL_QUAD_STRIDE];
static int g_camsel_ring_quads_inited = 0;

/* ============================================================================
 * Patch Helpers
 * ============================================================================ */

static int patch_imm32(uintptr_t insn_va, const uint8_t *expected, size_t len,
                       size_t imm_off, uint32_t new_val)
{
    return cnt_patch_imm32_ex(insn_va, expected, len, imm_off, new_val, "musou");
}

static int patch_u8(uintptr_t insn_va, const uint8_t *expected, size_t len,
                    size_t imm_off, uint8_t new_val)
{
    if (!cnt_verify_bytes(insn_va, expected, len)) {
        SM5_LOGE("musou", "musou: byte mismatch at 0x%08X", (unsigned)insn_va);
        return 0;
    }
    return cnt_write_bytes(insn_va + imm_off, &new_val, 1u, "musou");
}

/* ============================================================================
 * C Implementations for Detours & Inline Hooks
 * ============================================================================ */

extern void __cdecl sm5_call_camsel_setup_quad4(
    int musou_slot, void *p_camsel, void *p_quad4,
    float f_scale, float f_alpha, float f_split, float f_cx, float f_cy);

static void ensure_camsel_ring_quads_init(void)
{
    if (g_camsel_ring_quads_inited) return;
    uintptr_t ctor_va = g_va.musou.fn_camsel_init_slot;
    for (uint32_t i = 0; i < SM5_CAMSEL_MAX_MEMBERS * 4u; i++) {
        void *q = &g_camsel_ring_quads[i * 52u];
        __asm__ __volatile__(
            "call %1\n\t"
            : "+c"(q)
            : "r"(ctor_va)
            : "eax", "edx", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "memory"
        );
    }
    g_camsel_ring_quads_inited = 1;
}

/* Replacement for RG_CamSel_BuildTable_S208 (p_cam_sel in esi) */
int __cdecl __attribute__((used)) sm5_camsel_build_table_c(uint8_t *p_cam_sel)
{
    typedef int (__cdecl *fn_fac4_t)(int);
    fn_fac4_t fn_fac4 = (fn_fac4_t)g_va.musou.fn_char_get_faction4;
    if (!p_cam_sel) return 0;

    int32_t *p_n_groups = (int32_t *)(p_cam_sel + 44);
    int32_t *p_grp_cnt  = (int32_t *)(p_cam_sel + 48);  /* [4] */
    int32_t *p_grp_fac  = (int32_t *)(p_cam_sel + 68);  /* [4] */
    int32_t *p_orig_mem = (int32_t *)(p_cam_sel + 84);  /* [4][5] mirror */
    int32_t *p_cur_grp  = (int32_t *)(p_cam_sel + 184);
    int32_t *p_grp_cur  = (int32_t *)(p_cam_sel + 188); /* [4] */

    *p_cur_grp  = 0;
    *p_n_groups = 0;

    for (int g = 0; g < 4; g++) {
        p_grp_cnt[g] = 0;
        p_grp_fac[g] = 4;
        p_grp_cur[g] = 0;
        for (int m = 0; m < (int)SM5_CAMSEL_MAX_MEMBERS; m++) {
            g_sm5_camsel_members[g][m] = (int32_t)SM5_MUSOU_COUNT;
        }
        for (int m = 0; m < 5; m++) {
            p_orig_mem[g * 5 + m] = (int32_t)SM5_MUSOU_COUNT;
        }
    }

    for (int slot = 0; slot < (int)SM5_MUSOU_COUNT; slot++) {
        if (!content_save_is_musou_unlocked(slot)) continue;
        int cid = content_musou_slot_to_char(slot);
        int fac = fn_fac4(cid);
        int ng = *p_n_groups;
        int gi = 0;
        while (gi < ng && p_grp_fac[gi] != fac) gi++;
        if (gi == ng) {
            if (ng >= 4) continue;
            p_grp_fac[gi] = fac;
            *p_n_groups = ng + 1;
        }
        int mi = p_grp_cnt[gi];
        if (mi < (int)SM5_CAMSEL_MAX_MEMBERS) {
            g_sm5_camsel_members[gi][mi] = slot;
            if (mi < 5) p_orig_mem[gi * 5 + mi] = slot;
            p_grp_cnt[gi] = mi + 1;
        }
    }

    /* Default initial focus: slot 10 (Zhao Yun), then override with previous selection if valid */
    int32_t ng_final = *p_n_groups;
    for (int g = 0; g < ng_final; g++) {
        for (int m = 0; m < p_grp_cnt[g]; m++) {
            if (g_sm5_camsel_members[g][m] == 10) {
                *p_cur_grp = g;
                p_grp_cur[g] = m;
                break;
            }
        }
    }
    int32_t *p_init_arg = *(int32_t **)(p_cam_sel + 12);
    if (p_init_arg) {
        int32_t prev_slot = p_init_arg[0];
        for (int g = 0; g < ng_final; g++) {
            for (int m = 0; m < p_grp_cnt[g]; m++) {
                if (g_sm5_camsel_members[g][m] == prev_slot) {
                    *p_cur_grp = g;
                    p_grp_cur[g] = m;
                    break;
                }
            }
        }
    }

    /* Difficulty list across all 23 Musou cleared flags */
    int any_cleared = 0;
    int fac_cleared_mask = 0;
    for (int slot = 0; slot < (int)SM5_MUSOU_COUNT; slot++) {
        if (content_save_is_musou_cleared(slot)) {
            any_cleared = 1;
            int fac = fn_fac4(content_musou_slot_to_char(slot));
            if (fac >= 0 && fac < 4) fac_cleared_mask |= (1 << fac);
        }
    }

    int32_t *p_diff_cnt = (int32_t *)(p_cam_sel + 64);
    int32_t *p_diffs    = (int32_t *)(p_cam_sel + 164);
    int32_t n_diff = 0;
    p_diffs[n_diff++] = 0;
    p_diffs[n_diff++] = 1;
    p_diffs[n_diff++] = 2;
    if (any_cleared) p_diffs[n_diff++] = 3;
    if (fac_cleared_mask == 0x0F) p_diffs[n_diff++] = 4;
    *p_diff_cnt = n_diff;

    int32_t *p_diff_cur = (int32_t *)(p_cam_sel + 204);
    *p_diff_cur = 1; /* Normal default */
    int32_t prev_diff = p_init_arg ? p_init_arg[1] : 1;
    int32_t pos = 0;
    for (; pos < n_diff; pos++) {
        if (p_diffs[pos] == prev_diff) {
            *p_diff_cur = pos;
            break;
        }
    }

    SM5_LOGD("musou", "musou: CCamSel BuildTable -> groups=%d [%d,%d,%d,%d] diffs=%d cur=(%d,%d)",
                (int)ng_final, (int)p_grp_cnt[0], (int)p_grp_cnt[1], (int)p_grp_cnt[2], (int)p_grp_cnt[3],
                (int)n_diff, (int)*p_cur_grp, (int)p_grp_cur[*p_cur_grp]);
    return (int)pos;
}

typedef struct ring_sort_item_s {
    int32_t member_idx;
    float   angle;
    float   cos_val;
} ring_sort_item_t;

static int __stdcall camsel_layout_ring_stdcall(int32_t *p_camsel)
{
    if (!p_camsel) return 11;
    uint8_t *p_base = (uint8_t *)p_camsel;
    int32_t *ring_st = (int32_t *)(p_base + g_camsel_ring_state_off);
    int32_t state = ring_st[0];
    if (state == 11) return 11;

    ensure_camsel_ring_quads_init();

    int32_t grp = ring_st[2];
    if (grp < 0 || grp >= 4) grp = 0;
    int32_t count = p_camsel[grp + 12];
    if (count < 0) count = 0;
    if (count > (int32_t)SM5_CAMSEL_MAX_MEMBERS) count = (int32_t)SM5_CAMSEL_MAX_MEMBERS;

    const double kTwoPi  = 6.283185482025146484375;
    const double kPi     = 3.1415927410125732421875;
    const double kHalfPi = 1.57079637050628662109375;

    float rot = 0.0f;
    if (state == 10 && count > 0) {
        double r = (kTwoPi / (double)count) * (double)ring_st[1] / 14.0;
        if (ring_st[5] != 0) r = kTwoPi - r;
        rot = (float)r;
    }

    float fade = 1.0f;
    if (state == 0) {
        double t = ((double)ring_st[1] / 14.0) * kHalfPi;
        fade = (float)sin(t);
    }

    ring_sort_item_t items[SM5_CAMSEL_MAX_MEMBERS];
    if (count > 0) {
        double step = kTwoPi / (double)count;
        int32_t start = count - ring_st[3];
        while (start < 0) start += count;
        for (int32_t i = 0; i < count; i++) {
            float ang = (float)((double)((start + i) % count) * step) + rot;
            while ((double)ang > kPi) ang = (float)((double)ang - kTwoPi);
            items[i].member_idx = i;
            items[i].angle      = ang;
            items[i].cos_val    = cosf(ang);
        }
        for (int32_t i = 1; i < count; i++) {
            ring_sort_item_t key = items[i];
            int32_t j = i - 1;
            while (j >= 0 && items[j].cos_val > key.cos_val) {
                items[j + 1] = items[j];
                j--;
            }
            items[j + 1] = key;
        }
    }

    for (int32_t slot = 0; slot < (int32_t)SM5_CAMSEL_MAX_MEMBERS; slot++) {
        uint8_t *q4 = &g_camsel_ring_quads[slot * SM5_CAMSEL_QUAD_STRIDE];
        if (slot >= count) {
            q4[0 * 52 + 4] |= 0x80u;
            q4[1 * 52 + 4] |= 0x80u;
            q4[2 * 52 + 4] |= 0x80u;
            q4[3 * 52 + 4] |= 0x80u;
        } else {
            float ang = items[slot].angle;
            float s = sinf(ang);
            float c = cosf(ang);
            float cx = (float)((double)s * 288.0 + 640.0);
            float cy = (float)((double)c * 64.0 + 360.0 - (double)s * 32.0);
            float abs_ang = (ang < 0.0f) ? -ang : ang;
            float t = (float)((kPi - (double)abs_ang) / kPi);

            double scale_d = ((double)t <= 0.800000011920929)
                ? ((double)t * 0.2000000178813934 / 0.800000011920929 + (double)0.4f)
                : (((double)t - 0.800000011920929) * 0.3999999761581421 / 0.199999988079071 + 0.6000000238418579);
            double alpha_d = ((double)t <= 0.699999988079071)
                ? ((double)t * 0.2000000178813934 / 0.699999988079071 + (double)0.4f)
                : (((double)t - 0.699999988079071) * 0.3999999761581421 / 0.300000011920929 + 0.6000000238418579);
            double split_d = ((double)t <= 0.800000011920929)
                ? 0.0
                : (((double)t - 0.800000011920929) / 0.199999988079071);

            int32_t musou_slot = g_sm5_camsel_members[grp][items[slot].member_idx];
            if (musou_slot < 0 || musou_slot >= (int32_t)SM5_MUSOU_COUNT) musou_slot = 0;

            sm5_call_camsel_setup_quad4(
                musou_slot, p_camsel, q4,
                (float)(scale_d * (double)fade),
                (float)(alpha_d * (double)fade),
                (float)(split_d * (double)fade),
                cx, cy);
        }
    }

    /* Update glowing background ring/emblem quad at p_base + g_camsel_ring_arr_off (96B) */
    uint8_t *ring_q = p_base + g_camsel_ring_arr_off;
    int32_t *rq_i32 = (int32_t *)ring_q;
    float   *rq_f32 = (float *)ring_q;
    uint8_t *p_tex_ctx = (uint8_t *)(uintptr_t)p_camsel[4];
    if (p_tex_ctx) {
        const uint32_t *samplers = *(const uint32_t *const *)(p_tex_ctx + 16);
        if (samplers) {
            rq_i32[2] = (int32_t)samplers[36];
        }
    }
    rq_f32[3] = 0.0f; rq_f32[4]  = 0.0f;
    rq_f32[5] = 1.0f; rq_f32[6]  = 0.0f;
    rq_f32[7] = 0.0f; rq_f32[8]  = 1.0f;
    rq_f32[9] = 1.0f; rq_f32[10] = 1.0f;

    double hx = (double)fade * 512.0;
    double hy = (double)fade * 256.0;
    double ct = cos(-0.2670353949069977);
    double st = sin(-0.2670353949069977);
    rq_f32[15] = (float)(ct * (-hx) - st * (-hy) + 640.0);
    rq_f32[16] = (float)(st * (-hx) + ct * (-hy) + 360.0);
    rq_f32[17] = (float)(ct * ( hx) - st * (-hy) + 640.0);
    rq_f32[18] = (float)(st * ( hx) + ct * (-hy) + 360.0);
    rq_f32[19] = (float)(ct * (-hx) - st * ( hy) + 640.0);
    rq_f32[20] = (float)(st * (-hx) + ct * ( hy) + 360.0);
    rq_f32[21] = (float)(ct * ( hx) - st * ( hy) + 640.0);
    rq_f32[22] = (float)(st * ( hx) + ct * ( hy) + 360.0);

    int32_t ialpha = (int32_t)((double)fade * 255.0);
    ring_q[47] = (uint8_t)ialpha;
    ring_q[51] = (uint8_t)ialpha;
    ring_q[55] = (uint8_t)ialpha;
    ring_q[59] = (uint8_t)ialpha;

    InterlockedIncrement(&g_stat_ring_layouts);
    return (int)ialpha;
}

void __cdecl __attribute__((used)) sm5_camsel_submit_ring_c(uint8_t *p_base)
{
    if (!p_base) return;
    if (*(const int32_t *)(p_base + g_camsel_ring_state_off) == 11) return;
    ensure_camsel_ring_quads_init();

    uint8_t *p_sub = *(uint8_t *volatile *)g_va.musou.dat_camsel_subobj_ptr;
    if (!p_sub) return;
    uint32_t *p_cnt   = (uint32_t *)(p_sub + 0x2014);
    uint32_t **pp_cur = (uint32_t **)(p_sub + 0x2010);
    if (*p_cnt >= 1022u) return;

    uint32_t *cur = *pp_cur;
    cur[0] = (uint32_t)(uintptr_t)g_camsel_ring_quads;
    cur[1] = (uint32_t)(uintptr_t)(g_camsel_ring_quads + sizeof(g_camsel_ring_quads));
    cur[2] = (uint32_t)(uintptr_t)(p_base + g_camsel_ring_arr_off);
    cur[3] = (uint32_t)(uintptr_t)(p_base + g_camsel_ring_arr_off + 96u);
    cur[4] = 0u;
    *pp_cur = cur + 4;
    *p_cnt += 2u;
}

/* C helpers for unlocks & voice remap */
int __cdecl __attribute__((used)) sm5_musou_count_cleared_by_faction_c(int n_faction)
{
    typedef int (__cdecl *fn_fac4_t)(int);
    fn_fac4_t fn_fac4 = (fn_fac4_t)g_va.musou.fn_char_get_faction4;
    int count = 0;
    for (int slot = 0; slot < (int)SM5_MUSOU_COUNT; slot++) {
        if (content_save_is_musou_cleared(slot) &&
            fn_fac4(content_musou_slot_to_char(slot)) == n_faction) {
            count++;
        }
    }
    return count;
}

int __cdecl __attribute__((used)) sm5_musou_has_any_cleared_c(void)
{
    for (int slot = 0; slot < (int)SM5_MUSOU_COUNT; slot++) {
        if (content_save_is_musou_cleared(slot)) return 1;
    }
    return 0;
}

int __cdecl __attribute__((used)) sm5_musou_is_char_cleared_c(int char_id)
{
    int slot = content_musou_char_to_slot(char_id);
    return (slot >= 0) ? content_save_is_musou_cleared(slot) : 0;
}

int __cdecl __attribute__((used)) sm5_musou_is_slot_cleared_c(int musou_slot)
{
    return content_save_is_musou_cleared(musou_slot);
}

void __cdecl __attribute__((used)) sm5_musou_mark_slot_cleared_c(int musou_slot)
{
    content_save_set_musou_cleared(musou_slot, 1);
    SM5_LOGI("musou", "musou: marked musou_slot=%d (cid=%d) CLEARED",
                 musou_slot, content_musou_slot_to_char(musou_slot));
}

void __cdecl __attribute__((used)) sm5_musou_unlock_next_stage_c(int scen_id)
{
    content_save_unlock_stage(scen_id);
}

int __cdecl __attribute__((used)) sm5_musou_remap_narration_voice_c(int narr_idx)
{
    if (narr_idx >= 204) {
        int voice_id = (narr_idx - 204) + 4529; /* packs/voice_ext.bin 4529..4600 */
        InterlockedIncrement(&g_stat_narr_voice_remaps);
        SM5_LOGD("musou", "musou: narration voice remap idx=%d -> PC voice_id=%d", narr_idx, voice_id);
        return voice_id;
    }
    return narr_idx + 3812;
}

int __cdecl __attribute__((used)) sm5_musou_slot_to_char_c(int musou_slot)
{
    return content_musou_slot_to_char(musou_slot);
}

int __cdecl __attribute__((used)) sm5_musou_init_start_c(int n_difficulty, int n_slot, int32_t *p_game_data)
{
    int32_t *p_prog = p_game_data + 84;
    uintptr_t fn_init = g_va.musou.fn_musou_prog_init;
    __asm__ __volatile__(
        "call %1\n\t"
        : "+a"(p_prog)
        : "r"(fn_init)
        : "ecx", "edx", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "memory"
    );
    int slot_mod = n_slot % (int)SM5_MUSOU_COUNT;
    if (slot_mod < 0) slot_mod += (int)SM5_MUSOU_COUNT;
    p_game_data[113] = slot_mod;
    p_game_data[114] = n_difficulty % 5;
    p_game_data[115] = 0;
    return n_difficulty / 5;
}

/* ============================================================================
 * Inline Intel-Syntax x86 Stubs
 * ============================================================================ */

extern void sm5_detour_init_musou_start(void);
extern void sm5_stub_setup_musou_battle_cid(void);
extern void sm5_detour_camsel_build_table(void);
extern void sm5_detour_camsel_submit_ring(void);
extern void sm5_stub_camsel_handle_input_idx(void);
extern void sm5_stub_camsel_handle_input_idx_ebp(void);
extern void sm5_stub_camsel_handle_input_load(void);
extern void sm5_stub_camsel_update_menu_load(void);
extern void sm5_stub_camsel_update_menu_load_ebp(void);
extern void sm5_stub_camsel_desc_cleared_check(void);
extern void sm5_stub_camsel_desc_cleared_check_en(void);
extern void sm5_stub_narration_voice_remap(void);
extern void sm5_stub_narration_map_tag_dispatch(void);
extern void sm5_stub_saveload_face_icon_wrap(void);
extern void sm5_detour_count_cleared_by_faction(void);
extern void sm5_detour_has_any_cleared_musou(void);
extern void sm5_stub_check_unlocks_cleared(void);
extern void sm5_stub_commit_unlock_next_stage(void);
extern void sm5_stub_commit_set_musou_cleared(void);
extern void sm5_stub_coption_any_cleared(void);

__asm__(
".text\n"

".globl _sm5_call_camsel_setup_quad4\n"
"_sm5_call_camsel_setup_quad4:\n"
"    push esi\n"
"    push edi\n"
"    mov  ecx, dword ptr [esp + 12]\n"
"    mov  edi, dword ptr [esp + 16]\n"
"    mov  esi, dword ptr [esp + 20]\n"
"    movss xmm0, dword ptr [esp + 24]\n"
"    push dword ptr [esp + 40]\n"
"    push dword ptr [esp + 40]\n"
"    push dword ptr [esp + 40]\n"
"    push dword ptr [esp + 40]\n"
"    call dword ptr [_g_fn_camsel_layout_card]\n"
"    pop  edi\n"
"    pop  esi\n"
"    ret\n"

".globl _sm5_detour_init_musou_start\n"
"_sm5_detour_init_musou_start:\n"
"    push dword ptr [esp + 4]\n"
"    push ecx\n"
"    push eax\n"
"    call _sm5_musou_init_start_c\n"
"    add  esp, 12\n"
"    ret  4\n"

".globl _sm5_stub_setup_musou_battle_cid\n"
"_sm5_stub_setup_musou_battle_cid:\n"
"    push eax\n"
"    push ecx\n"
"    push edx\n"
"    push edi\n"
"    call _sm5_musou_slot_to_char_c\n"
"    add  esp, 4\n"
"    mov  dword ptr [esi + 0x69C], eax\n"
"    pop  edx\n"
"    pop  ecx\n"
"    pop  eax\n"
"    ret\n"

".globl _sm5_detour_camsel_build_table\n"
"_sm5_detour_camsel_build_table:\n"
"    push esi\n"
"    call _sm5_camsel_build_table_c\n"
"    add  esp, 4\n"
"    ret\n"

".globl _sm5_detour_camsel_submit_ring\n"
"_sm5_detour_camsel_submit_ring:\n"
"    push ecx\n"
"    call _sm5_camsel_submit_ring_c\n"
"    add  esp, 4\n"
"    ret\n"

".globl _sm5_stub_camsel_handle_input_idx\n"
"_sm5_stub_camsel_handle_input_idx:\n"
"    lea  ecx, [eax*8]\n"
"    add  ecx, dword ptr [esi + eax*4 + 0xBC]\n"
"    ret\n"

".globl _sm5_stub_camsel_handle_input_idx_ebp\n"
"_sm5_stub_camsel_handle_input_idx_ebp:\n"
"    lea  ecx, [eax*8]\n"
"    add  ecx, dword ptr [ebp + eax*4 + 0xBC]\n"
"    ret\n"

".globl _sm5_stub_camsel_handle_input_load\n"
"_sm5_stub_camsel_handle_input_load:\n"
"    mov  ecx, dword ptr [_g_sm5_camsel_members + ecx*4]\n"
"    xor  ebx, ebx\n"
"    cmp  ecx, 23\n"
"    ret\n"

".globl _sm5_stub_camsel_update_menu_load\n"
"_sm5_stub_camsel_update_menu_load:\n"
"    lea  ecx, [eax*8]\n"
"    add  ecx, dword ptr [esi + eax*4 + 0xBC]\n"
"    mov  eax, dword ptr [_g_sm5_camsel_members + ecx*4]\n"
"    ret\n"

".globl _sm5_stub_camsel_update_menu_load_ebp\n"
"_sm5_stub_camsel_update_menu_load_ebp:\n"
"    lea  ecx, [eax*8]\n"
"    add  ecx, dword ptr [ebp + eax*4 + 0xBC]\n"
"    mov  eax, dword ptr [_g_sm5_camsel_members + ecx*4]\n"
"    ret\n"

".globl _sm5_stub_camsel_desc_cleared_check\n"
"_sm5_stub_camsel_desc_cleared_check:\n"
"    push ecx\n"
"    push edx\n"
"    mov  eax, dword ptr [_g_camsel_cur_slot_off]\n"
"    push dword ptr [edi + eax]\n"
"    call _sm5_musou_is_slot_cleared_c\n"
"    add  esp, 4\n"
"    pop  edx\n"
"    pop  ecx\n"
"    test eax, eax\n"
"    ret\n"

/* EN 23B variant (0x5A4B60): p_camsel is in esi and original block zeroes edx! */
".globl _sm5_stub_camsel_desc_cleared_check_en\n"
"_sm5_stub_camsel_desc_cleared_check_en:\n"
"    push ecx\n"
"    mov  eax, dword ptr [_g_camsel_cur_slot_off]\n"
"    push dword ptr [esi + eax]\n"
"    call _sm5_musou_is_slot_cleared_c\n"
"    add  esp, 4\n"
"    pop  ecx\n"
"    xor  edx, edx\n"
"    test eax, eax\n"
"    ret\n"

".globl _sm5_stub_narration_voice_remap\n"
"_sm5_stub_narration_voice_remap:\n"
"    push eax\n"
"    push ecx\n"
"    push edx\n"
"    push esi\n"
"    call _sm5_musou_remap_narration_voice_c\n"
"    add  esp, 4\n"
"    mov  ebx, eax\n"
"    pop  edx\n"
"    pop  ecx\n"
"    pop  eax\n"
"    ret\n"

".globl _sm5_stub_narration_map_tag_dispatch\n"
"_sm5_stub_narration_map_tag_dispatch:\n"
"    mov  eax, dword ptr [esp + 12]\n"
"    cmp  eax, 24\n"
"    jb   .L_sm5_nt_stock\n"
"    cmp  eax, 28\n"
"    ja   .L_sm5_nt_clamp\n"
"    test edx, edx\n"
"    jz   .L_sm5_nt_clamp\n"
"    cmp  dword ptr [edx + 8], 5\n"
"    jb   .L_sm5_nt_clamp\n"
"    sub  eax, 24\n"
"    mov  dword ptr [esp + 12], eax\n"
"    mov  dword ptr [esp + 8], 5\n"
"    mov  ecx, offset _g_narr_tex4_rect\n"
"    jmp  .L_sm5_nt_go\n"
".L_sm5_nt_clamp:\n"
"    mov  dword ptr [esp + 12], 0\n"
"    jmp  .L_sm5_nt_go\n"
".L_sm5_nt_stock:\n"
"    cmp  eax, 19\n"
"    jb   .L_sm5_nt_go\n"
"    mov  dword ptr [esp + 12], 0\n"
".L_sm5_nt_go:\n"
"    jmp  dword ptr [_g_fn_coord_xform_apply]\n"

".globl _sm5_stub_saveload_face_icon_wrap\n"
"_sm5_stub_saveload_face_icon_wrap:\n"
"    push ecx\n"
"    push edx\n"
"    push eax\n"
"    call _sm5_musou_slot_to_char_c\n"
"    add  esp, 4\n"
"    pop  edx\n"
"    pop  ecx\n"
"    jmp  dword ptr [_g_fn_face_icon_set_uv]\n"

".globl _sm5_detour_count_cleared_by_faction\n"
"_sm5_detour_count_cleared_by_faction:\n"
"    push dword ptr [esp + 4]\n"
"    call _sm5_musou_count_cleared_by_faction_c\n"
"    add  esp, 4\n"
"    ret  4\n"

".globl _sm5_detour_has_any_cleared_musou\n"
"_sm5_detour_has_any_cleared_musou:\n"
"    call _sm5_musou_has_any_cleared_c\n"
"    ret\n"

".globl _sm5_stub_check_unlocks_cleared\n"
"_sm5_stub_check_unlocks_cleared:\n"
"    mov  ebx, eax\n"
"    push ecx\n"
"    push edx\n"
"    push ebp\n"
"    call _sm5_musou_is_char_cleared_c\n"
"    add  esp, 4\n"
"    pop  edx\n"
"    pop  ecx\n"
"    test eax, eax\n"
"    ret\n"

".globl _sm5_stub_commit_unlock_next_stage\n"
"_sm5_stub_commit_unlock_next_stage:\n"
"    push ecx\n"
"    push edx\n"
"    push eax\n"
"    call _sm5_musou_unlock_next_stage_c\n"
"    add  esp, 4\n"
"    pop  edx\n"
"    pop  ecx\n"
"    ret\n"

".globl _sm5_stub_commit_set_musou_cleared\n"
"_sm5_stub_commit_set_musou_cleared:\n"
"    push eax\n"
"    push ecx\n"
"    push edx\n"
"    push ebp\n"
"    call _sm5_musou_mark_slot_cleared_c\n"
"    add  esp, 4\n"
"    pop  edx\n"
"    pop  ecx\n"
"    pop  eax\n"
"    ret\n"

".globl _sm5_stub_coption_any_cleared\n"
"_sm5_stub_coption_any_cleared:\n"
"    push ecx\n"
"    push edx\n"
"    call _sm5_musou_has_any_cleared_c\n"
"    pop  edx\n"
"    pop  ecx\n"
"    test eax, eax\n"
"    ret\n"
);

/* ============================================================================
 * Table Initialization & Public Hook Installer
 * ============================================================================ */

static void init_relocated_ui_tables(uint32_t station_base)
{
    /* 1. #5 station_*.lzp Musou nameplate UV table (0..16 stock, 17..22 -> tex[station_base + 1]) */
    memcpy(g_musou_nameplate_uv, (const void *)g_va.musou.dat_musou_nameplate_uv, 17u * 16u);
    for (uint16_t k = 0; k < 6u; k++) {
        uint16_t *r = g_musou_nameplate_uv[17 + k];
        r[0] = (uint16_t)(station_base + 1u); /* TW: 36, EN: 40 */
        r[1] = (uint16_t)(163u + k);
        r[2] = (uint16_t)((k & 1u) * 320u);
        r[3] = (uint16_t)((k >> 1) * 120u);
        r[4] = 320u;
        r[5] = 120u;
        r[6] = 1024u;
        r[7] = 512u;
    }

    /* 2. #28 stsel_t.lzp portrait+mask UV table (0..35 stock, 36..47 -> tex[37..48]) */
    memcpy(g_stsel_portrait_uv, (const void *)g_va.musou.dat_stsel_portrait_uv, 36u * 16u);
    for (uint16_t k = 0; k < 6u; k++) {
        uint16_t tex_rgb  = (uint16_t)(37u + k * 2u);
        uint16_t tex_mask = (uint16_t)(38u + k * 2u);
        uint16_t *rgb_r   = g_stsel_portrait_uv[36 + k * 2];
        uint16_t *msk_r   = g_stsel_portrait_uv[37 + k * 2];
        rgb_r[0] = tex_rgb;  rgb_r[1] = tex_rgb;  rgb_r[2] = 0u; rgb_r[3] = 0u;
        rgb_r[4] = 1024u;    rgb_r[5] = 1024u;    rgb_r[6] = 1024u; rgb_r[7] = 1024u;
        msk_r[0] = tex_mask; msk_r[1] = tex_mask; msk_r[2] = 0u; msk_r[3] = 0u;
        msk_r[4] = 512u;     msk_r[5] = 512u;     msk_r[6] = 512u;  msk_r[7] = 512u;
    }

    /* 3. #44 stend_t.lzp result card UV table (0..18 stock, 19..23 dummy, 24..28 -> tex[3]) */
    memcpy(g_stend_card_uv, (const void *)g_va.musou.dat_stend_card_uv, 19u * 16u);
    for (uint16_t i = 19; i < 24u; i++) {
        memcpy(g_stend_card_uv[i], g_stend_card_uv[0], 16u);
    }
    for (uint16_t k = 0; k < 5u; k++) {
        uint16_t *r = g_stend_card_uv[24 + k];
        r[0] = 3u;
        r[1] = (uint16_t)(24u + k);
        r[2] = (uint16_t)(k * 192u);
        r[3] = 0u;
        r[4] = 192u;
        r[5] = 112u;
        r[6] = 1024u;
        r[7] = 128u;
    }
}

int content_musou_install(void)
{
    const sm5_exe_profile_t *prof = cnt_exe_profile();
    const sm5_content_offsets_t *co = &prof->content_offs;
    uint32_t stock_mov    = prof->stock_movie_count ? prof->stock_movie_count : 192u;
    uint32_t station_base = co->station_ext_tex_base ? co->station_ext_tex_base : 35u;

    if (!g_cfg_enable) {
        SM5_LOGI("musou", "musou: disabled via config (EnableMusouExt=0)");
        return 1;
    }
    if (!sm5_exe_has_cap(SM5_CAP_CONTENT_B2)) {
        SM5_LOGI("musou", "musou: skipped cleanly (SM5_CAP_CONTENT_B2 not set on active EXE profile)");
        return 1;
    }

    g_fn_camsel_layout_card = (uint32_t)g_va.musou.fn_camsel_layout_card;
    g_fn_coord_xform_apply  = (uint32_t)g_va.musou.fn_coord_xform_apply;
    g_fn_face_icon_set_uv   = (uint32_t)g_va.musou.fn_face_icon_set_uv;
    g_camsel_cur_slot_off   = co->camsel_cur_slot_off   ? co->camsel_cur_slot_off   : 0x4B6Cu;
    g_camsel_ring_arr_off   = co->camsel_ring_arr_off   ? co->camsel_ring_arr_off   : 0x4F84u;
    g_camsel_ring_state_off = co->camsel_ring_state_off ? co->camsel_ring_state_off : 0x4FE4u;
    g_narr_tex4_rect[4]     = (uint16_t)(co->narr_tex4_w ? co->narr_tex4_w : 288u);

    if (!g_va.musou.dat_musou_nameplate_uv || !g_va.musou.dat_stsel_portrait_uv ||
        !g_va.musou.dat_stend_card_uv || !g_fn_camsel_layout_card ||
        !g_fn_coord_xform_apply || !g_fn_face_icon_set_uv ||
        !g_va.musou.va_prog_init_sent || !g_va.musou.dat_old_unlock_tbl) {
        SM5_LOGW("musou", "skipping 23-slot Musou expansion (incomplete EXE profile VAs)");
        return 1;
    }

    init_relocated_ui_tables(station_base);

    /* ---- A. Musou State Machine & 6 Relocated Static Tables ---- */
    {
        static const uint8_t e_pi[7]  = { 0xC7,0x40,0x74, 0x11,0x00,0x00,0x00 };
        static const uint8_t e_rcf[3] = { 0x83,0xE8,0x11 };
        static const uint8_t e_smb[6] = { 0x89,0xBE,0x9C,0x06,0x00,0x00 };
        static const uint8_t e_ims[5] = { 0x53, 0x8B,0x5C,0x24,0x08 };
        if (!patch_imm32(g_va.musou.va_prog_init_sent, e_pi, 7, 3, SM5_MUSOU_COUNT) ||
            !patch_u8   (g_va.musou.va_run_camp_sent,  e_rcf, 3, 2, (uint8_t)SM5_MUSOU_COUNT) ||
            !cnt_verify_bytes(g_va.musou.va_setup_battle_cid, e_smb, 6) ||
            !cnt_install_inline_call(g_va.musou.va_setup_battle_cid, 6, (void *)sm5_stub_setup_musou_battle_cid, "musou") ||
            !cnt_verify_bytes(g_va.musou.fn_init_musou_start, e_ims, 5) ||
            !cnt_install_detour(g_va.musou.fn_init_musou_start, 5, (void *)sm5_detour_init_musou_start, NULL, "musou")) {
            SM5_LOGE("musou", "musou: state machine hooks failed");
            return 0;
        }

        /* A2. Relocate MusouStageScenarioTable (10 sites) */
        uint32_t scen_va = (uint32_t)(uintptr_t)k_musou_stage_scenario;
        static const uint8_t e_s1[8] = { 0x0F,0xB6,0x84,0x53, 0xB0,0x91,0x71,0x00 };
        static const uint8_t e_s2[8] = { 0x0F,0xB6,0x8C,0x51, 0xB0,0x91,0x71,0x00 };
        static const uint8_t e_s3[7] = { 0x0F,0xB6,0x82,      0xB0,0x91,0x71,0x00 };
        static const uint8_t e_s4[8] = { 0x0F,0xB6,0x84,0x4A, 0xB0,0x91,0x71,0x00 };
        static const uint8_t e_s5[8] = { 0x0F,0xB6,0x8C,0x42, 0xB0,0x91,0x71,0x00 };
        static const uint8_t e_s6[8] = { 0x0F,0xB6,0x04,0x45, 0xB0,0x91,0x71,0x00 };
        static const uint8_t e_s7[8] = { 0x0F,0xB6,0x84,0x47, 0xB1,0x91,0x71,0x00 };
        if (!patch_imm32(g_va.musou.va_scen_tbl_sites[0], e_s1, 8, 4, scen_va) ||
            !patch_imm32(g_va.musou.va_scen_tbl_sites[1], e_s2, 8, 4, scen_va) ||
            !patch_imm32(g_va.musou.va_scen_tbl_sites[2], e_s3, 7, 3, scen_va) ||
            !patch_imm32(g_va.musou.va_scen_tbl_sites[3], e_s4, 8, 4, scen_va) ||
            !patch_imm32(g_va.musou.va_scen_tbl_sites[4], e_s2, 8, 4, scen_va) ||
            !patch_imm32(g_va.musou.va_scen_tbl_sites[5], e_s5, 8, 4, scen_va) ||
            !patch_imm32(g_va.musou.va_scen_tbl_sites[6], e_s6, 8, 4, scen_va) ||
            !patch_imm32(g_va.musou.va_scen_tbl_sites[7], e_s6, 8, 4, scen_va) ||
            !patch_imm32(g_va.musou.va_scen_tbl_sites[8], e_s6, 8, 4, scen_va) ||
            !patch_imm32(g_va.musou.va_scen_tbl_sites[9], e_s7, 8, 4, scen_va + 1u)) {
            SM5_LOGE("musou", "musou: MusouStageScenarioTable relocations failed");
            return 0;
        }

        /* A3. Relocate 4 Musou movie tables & upgrade empty sentinel (0xC0 TW / 0xC1 EN) -> 0xFF */
        static const uint8_t e_mi[8]   = { 0x0F,0xB6,0x84,0x50, 0x18,0x92,0x71,0x00 };
        static const uint8_t e_mpb[8]  = { 0x0F,0xB6,0x84,0x4A, 0x80,0x92,0x71,0x00 };
        static const uint8_t e_mpr1[8] = { 0x0F,0xB6,0x84,0x50, 0xE8,0x92,0x71,0x00 };
        static const uint8_t e_mpr2[8] = { 0x0F,0xB6,0x84,0x57, 0xE8,0x92,0x71,0x00 };
        static const uint8_t e_me1[7]  = { 0x0F,0xB6,0x88,      0x50,0x93,0x71,0x00 };
        static const uint8_t e_me2[7]  = { 0x0F,0xB6,0x85,      0x50,0x93,0x71,0x00 };
        uint8_t e_c0[5] = { 0x3D, 0,0,0,0 };
        memcpy(e_c0 + 1, &stock_mov, 4u);
        if (!patch_imm32(g_va.musou.va_movie_tbl_sites[0], e_mi,   8, 4, (uint32_t)(uintptr_t)k_musou_intro_movie) ||
            !patch_imm32(g_va.musou.va_movie_tbl_sites[1], e_c0,   5, 1, 0xFFu) ||
            !patch_imm32(g_va.musou.va_movie_tbl_sites[2], e_mpb,  8, 4, (uint32_t)(uintptr_t)k_musou_post_battle_movie) ||
            !patch_imm32(g_va.musou.va_movie_tbl_sites[3], e_c0,   5, 1, 0xFFu) ||
            !patch_imm32(g_va.musou.va_movie_tbl_sites[4], e_mpr1, 8, 4, (uint32_t)(uintptr_t)k_musou_post_result_movie) ||
            !patch_imm32(g_va.musou.va_movie_tbl_sites[5], e_c0,   5, 1, 0xFFu) ||
            !patch_imm32(g_va.musou.va_movie_tbl_sites[6], e_mpr2, 8, 4, (uint32_t)(uintptr_t)k_musou_post_result_movie) ||
            !patch_imm32(g_va.musou.va_movie_tbl_sites[7], e_c0,   5, 1, 0xFFu) ||
            !patch_imm32(g_va.musou.va_movie_tbl_sites[8], e_me1,  7, 3, (uint32_t)(uintptr_t)k_musou_ending_movie) ||
            !patch_imm32(g_va.musou.va_movie_tbl_sites[9], e_me2,  7, 3, (uint32_t)(uintptr_t)k_musou_ending_movie)) {
            SM5_LOGE("musou", "musou: movie table relocations failed");
            return 0;
        }

        /* A4. Relocate MusouOfficerMaskTable */
        uint32_t mask_va = (uint32_t)(uintptr_t)k_musou_officer_mask;
        static const uint8_t e_mk0[8] = { 0x66,0x8B,0x8C,0x40, 0x38,0x89,0x71,0x00 };
        static const uint8_t e_mk2[7] = { 0x8A,0x94,0x40,      0x3A,0x89,0x71,0x00 };
        if (!patch_imm32(g_va.musou.va_mask_tbl_0, e_mk0, 8, 4, mask_va) ||
            !patch_imm32(g_va.musou.va_mask_tbl_2, e_mk2, 7, 3, mask_va + 2u)) {
            SM5_LOGE("musou", "musou: MusouOfficerMaskTable relocations failed");
            return 0;
        }
    }

    /* ---- B. CCamSelRoutine 7-Character 3D Carousel Ring & Portrait/Nameplate Tables ---- */
    {
        static const uint8_t e_bt[6]      = { 0x83,0xEC,0x0C, 0x53, 0x55, 0x57 };
        static const uint8_t e_hi1_esi[10]= { 0x8D,0x0C,0x80, 0x03,0x8C,0x86,0xBC,0x00,0x00,0x00 };
        static const uint8_t e_hi1_ebp[10]= { 0x8D,0x0C,0x80, 0x03,0x8C,0x85,0xBC,0x00,0x00,0x00 };
        static const uint8_t e_hi2_m[9]   = { 0x8B,0x4C,0x00,0x54, 0x33,0xDB, 0x83,0xF9,0x11 };
        static const uint8_t m_hi2[9]     = { 0xFF,0xFF,0x00,0xFF, 0xFF,0xFF, 0xFF,0xFF,0xFF };
        static const uint8_t e_umi_esi[14]= { 0x8D,0x0C,0x80, 0x03,0x8C,0x86,0xBC,0x00,0x00,0x00, 0x8B,0x44,0x8E,0x54 };
        static const uint8_t e_umi_ebp[14]= { 0x8D,0x0C,0x80, 0x03,0x8C,0x85,0xBC,0x00,0x00,0x00, 0x8B,0x44,0x8D,0x54 };
        static const uint8_t e_lr[6]      = { 0x55, 0x8B,0xEC, 0x83,0xE4,0xF8 };
        uint8_t e_sub[7] = { 0x83,0xB9, 0,0,0,0, 0x0B };
        memcpy(e_sub + 2, &g_camsel_ring_state_off, 4u);

        uint8_t e_dsc_tw[21] = {
            0x8B,0x8F, 0,0,0,0, 0x83,0xF9,0x11, 0x7C,0x02, 0x33,0xC9,
            0x80,0xBC,0x88,0xC5,0x29,0x00,0x00,0x00
        };
        uint8_t e_dsc_en[23] = {
            0x8B,0x8E, 0,0,0,0, 0x33,0xD2, 0x83,0xF9,0x11, 0x7C,0x02, 0x33,0xC9,
            0x80,0xBC,0x88,0xC5,0x29,0x00,0x00,0x00
        };
        memcpy(e_dsc_tw + 2, &g_camsel_cur_slot_off, 4u);
        memcpy(e_dsc_en + 2, &g_camsel_cur_slot_off, 4u);

        void *fn_hi1 = NULL, *fn_umi = NULL;
        if (cnt_verify_bytes(g_va.musou.va_camsel_hi1, e_hi1_esi, 10))      fn_hi1 = (void *)sm5_stub_camsel_handle_input_idx;
        else if (cnt_verify_bytes(g_va.musou.va_camsel_hi1, e_hi1_ebp, 10)) fn_hi1 = (void *)sm5_stub_camsel_handle_input_idx_ebp;
        if (cnt_verify_bytes(g_va.musou.va_camsel_umi, e_umi_esi, 14))      fn_umi = (void *)sm5_stub_camsel_update_menu_load;
        else if (cnt_verify_bytes(g_va.musou.va_camsel_umi, e_umi_ebp, 14)) fn_umi = (void *)sm5_stub_camsel_update_menu_load_ebp;

        int dsc_ok = 0;
        if (cnt_verify_bytes(g_va.musou.va_camsel_desc_clr, e_dsc_tw, 21)) {
            dsc_ok = cnt_install_inline_call(g_va.musou.va_camsel_desc_clr, 21, (void *)sm5_stub_camsel_desc_cleared_check, "musou");
        } else if (cnt_verify_bytes(g_va.musou.va_camsel_desc_clr, e_dsc_en, 23)) {
            dsc_ok = cnt_install_inline_call(g_va.musou.va_camsel_desc_clr, 23, (void *)sm5_stub_camsel_desc_cleared_check_en, "musou");
        }

        if (!fn_hi1 || !fn_umi || !dsc_ok ||
            !cnt_verify_bytes(g_va.musou.fn_camsel_build_tbl, e_bt, 6) ||
            !cnt_install_detour(g_va.musou.fn_camsel_build_tbl, 6, (void *)sm5_detour_camsel_build_table, NULL, "musou") ||
            !cnt_install_inline_call(g_va.musou.va_camsel_hi1, 10, fn_hi1, "musou") ||
            !cnt_verify_masked(g_va.musou.va_camsel_hi2, e_hi2_m, m_hi2, 9) ||
            !cnt_install_inline_call(g_va.musou.va_camsel_hi2, 9, (void *)sm5_stub_camsel_handle_input_load, "musou") ||
            !cnt_install_inline_call(g_va.musou.va_camsel_umi, 14, fn_umi, "musou") ||
            !cnt_verify_bytes(g_va.musou.fn_camsel_layout_ring, e_lr, 6) ||
            !cnt_install_detour(g_va.musou.fn_camsel_layout_ring, 6, (void *)camsel_layout_ring_stdcall, NULL, "musou") ||
            !cnt_verify_bytes(g_va.musou.fn_camsel_submit_ring, e_sub, 7) ||
            !cnt_install_detour(g_va.musou.fn_camsel_submit_ring, 7, (void *)sm5_detour_camsel_submit_ring, NULL, "musou")) {
            SM5_LOGE("musou", "musou: CCamSelRoutine 3D ring hooks failed");
            return 0;
        }

        uint32_t port_va = (uint32_t)(uintptr_t)g_stsel_portrait_uv;
        uint32_t anch_va = (uint32_t)(uintptr_t)k_stsel_anchors;
        uint32_t np_va   = (uint32_t)(uintptr_t)g_musou_nameplate_uv;
        static const uint8_t e_anc[9] = { 0xF3,0x0F,0x10,0x14,0x8D, 0xB0,0x32,0x71,0x00 };
        static const uint8_t e_p70[6] = { 0x8D,0x80, 0x70,0x30,0x71,0x00 };
        static const uint8_t e_p60[6] = { 0x8D,0x80, 0x60,0x30,0x71,0x00 };
        static const uint8_t e_np[5]  = { 0x05,      0x20,0x46,0x71,0x00 };
        if (!patch_imm32(g_va.musou.va_camsel_uv_sites[0], e_anc, 9, 5, anch_va) ||
            !patch_imm32(g_va.musou.va_camsel_uv_sites[1], e_p70, 6, 2, port_va + 16u) ||
            !patch_imm32(g_va.musou.va_camsel_uv_sites[2], e_p70, 6, 2, port_va + 16u) ||
            !patch_imm32(g_va.musou.va_camsel_uv_sites[3], e_p60, 6, 2, port_va) ||
            !patch_imm32(g_va.musou.va_camsel_uv_sites[4], e_np,  5, 1, np_va) ||
            !patch_imm32(g_va.musou.va_camsel_uv_sites[5], e_np,  5, 1, np_va) ||
            !patch_imm32(g_va.musou.va_camsel_uv_sites[6], e_np,  5, 1, np_va)) {
            SM5_LOGE("musou", "musou: CCamSel/Nameplate UV table relocations failed");
            return 0;
        }
    }

    /* ---- C. CNarrationRoutine (276 Cast Layout, 29 Map Coords, #46 tex[4] Tags, 72 SP Voices) ---- */
    {
        uint32_t cast_va = (uint32_t)(uintptr_t)k_narration_cast_layout;
        uint32_t map_va  = (uint32_t)(uintptr_t)k_narration_map_coords;
        static const uint8_t e_c1a[7] = { 0x8D,0x9C,0x80,      0x61,0x28,0x71,0x00 };
        static const uint8_t e_c1b[7] = { 0x8D,0x94,0xBF,      0x61,0x28,0x71,0x00 };
        static const uint8_t e_c0[8]  = { 0x0F,0xB6,0x94,0xBF, 0x60,0x28,0x71,0x00 };
        static const uint8_t e_mx[9]  = { 0xF3,0x0F,0x10,0x0C,0xC5, 0x28,0x55,0x75,0x00 };
        static const uint8_t e_my[7]  = { 0x8D,0x04,0xC5,           0x28,0x55,0x75,0x00 };
        static const uint8_t e_nv[6]  = { 0x8D,0x9E, 0xE4,0x0E,0x00,0x00 };

        if (!patch_imm32(g_va.musou.va_narr_cast_sites[0], e_c1a, 7, 3, cast_va + 1u) ||
            !patch_imm32(g_va.musou.va_narr_cast_sites[1], e_c1b, 7, 3, cast_va + 1u) ||
            !patch_imm32(g_va.musou.va_narr_cast_sites[2], e_c0,  8, 4, cast_va) ||
            !patch_imm32(g_va.musou.va_narr_map_x, e_mx, 9, 5, map_va) ||
            !patch_imm32(g_va.musou.va_narr_map_y, e_my, 7, 3, map_va) ||
            !cnt_verify_bytes(g_va.musou.va_narr_voice, e_nv, 6) ||
            !cnt_install_inline_call(g_va.musou.va_narr_voice, 6, (void *)sm5_stub_narration_voice_remap, "musou") ||
            !cnt_verify_rel_call(g_va.musou.va_narr_tag_call) ||
            !cnt_patch_rel_call(g_va.musou.va_narr_tag_call, (void *)sm5_stub_narration_map_tag_dispatch, NULL, "musou")) {
            SM5_LOGE("musou", "musou: CNarrationRoutine hooks failed");
            return 0;
        }
    }

    /* ---- D. CCamEndRoutine & CMusouSaveLoad ---- */
    {
        uint32_t stend_va = (uint32_t)(uintptr_t)g_stend_card_uv;
        static const uint8_t e_se1[7] = { 0x0F,0xB7,0xB1, 0x58,0x33,0x71,0x00 };
        static const uint8_t e_se2[6] = { 0x8D,0x89,      0x58,0x33,0x71,0x00 };
        static const uint8_t e_sl1[8] = { 0x83,0xBC,0x01,0x7C,0x01,0x00,0x00, 0x11 };
        static const uint8_t e_sl2[3] = { 0x83,0xF8, 0x11 };

        if (!patch_imm32(g_va.musou.va_stend_uv1, e_se1, 7, 3, stend_va) ||
            !patch_imm32(g_va.musou.va_stend_uv2, e_se2, 6, 2, stend_va) ||
            !patch_u8   (g_va.musou.va_saveload_cnt1, e_sl1, 8, 7, (uint8_t)SM5_MUSOU_COUNT) ||
            !patch_u8   (g_va.musou.va_saveload_cnt2, e_sl2, 3, 2, (uint8_t)SM5_MUSOU_COUNT) ||
            !cnt_verify_rel_call(g_va.musou.va_saveload_face_call) ||
            !cnt_patch_rel_call(g_va.musou.va_saveload_face_call, (void *)sm5_stub_saveload_face_icon_wrap, NULL, "musou")) {
            SM5_LOGE("musou", "musou: CCamEnd/CMusouSaveLoad hooks failed");
            return 0;
        }
    }

    /* ---- E. Unlock & Clear Integration ---- */
    {
        static const uint8_t e_ccf[6] = { 0x53, 0x55, 0x8B,0x6C,0x24,0x0C };
        static const uint8_t e_hac[8] = { 0x33,0xC0, 0x81,0xC1,0xC5,0x29,0x00,0x00 };
        static const uint8_t e_cu[19] = {
            0x83,0xFD,0x11, 0x8B,0xD8, 0x8B,0xC5, 0x7C,0x02, 0x33,0xC0,
            0x80,0xBC,0x87,0xC5,0x29,0x00,0x00,0x00
        };
        static const uint8_t e_ns[18] = {
            0x83,0xF8,0x2C, 0x76,0x02, 0x33,0xC0, 0x8D,0x0C,0x80,
            0xC6,0x84,0x8B,0x50,0x26,0x00,0x00,0x01
        };
        static const uint8_t e_mc[17] = {
            0x83,0xFD,0x11, 0x8B,0xC5, 0x7C,0x02, 0x33,0xC0,
            0xC6,0x84,0x83,0xC5,0x29,0x00,0x00,0x01
        };
        static const uint8_t e_opt[20] = {
            0xE8,0x00,0x00,0x00,0x00, 0x83,0xFD,0x11, 0x8B,0xCD,
            0x0F,0x4D,0xCB, 0x38,0x9C,0x88,0xC5,0x29,0x00,0x00
        };
        static const uint8_t m_opt[20] = {
            0xFF,0x00,0x00,0x00,0x00, 0xFF,0xFF,0xFF, 0xFF,0xFF,
            0xFF,0xFF,0xFF, 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF
        };
        static const uint8_t e_opt2[3] = { 0x83,0xFD,0x11 };

        if (!cnt_verify_bytes(g_va.musou.fn_count_clr_fac, e_ccf, 6) ||
            !cnt_install_detour(g_va.musou.fn_count_clr_fac, 6, (void *)sm5_detour_count_cleared_by_faction, NULL, "musou") ||
            !cnt_verify_bytes(g_va.musou.fn_has_any_clr, e_hac, 8) ||
            !cnt_install_detour(g_va.musou.fn_has_any_clr, 8, (void *)sm5_detour_has_any_cleared_musou, NULL, "musou") ||
            !cnt_verify_bytes(g_va.musou.va_check_unlocks_clr, e_cu, 19) ||
            !cnt_install_inline_call(g_va.musou.va_check_unlocks_clr, 19, (void *)sm5_stub_check_unlocks_cleared, "musou") ||
            !cnt_verify_bytes(g_va.musou.va_commit_next_stage, e_ns, 18) ||
            !cnt_install_inline_call(g_va.musou.va_commit_next_stage, 18, (void *)sm5_stub_commit_unlock_next_stage, "musou") ||
            !cnt_verify_bytes(g_va.musou.va_commit_musou_clr, e_mc, 17) ||
            !cnt_install_inline_call(g_va.musou.va_commit_musou_clr, 17, (void *)sm5_stub_commit_set_musou_cleared, "musou") ||
            !cnt_verify_masked(g_va.musou.va_coption_any_clr, e_opt, m_opt, 20) ||
            !cnt_install_inline_call(g_va.musou.va_coption_any_clr, 20, (void *)sm5_stub_coption_any_cleared, "musou") ||
            !patch_u8(g_va.musou.va_coption_any_cmp, e_opt2, 3, 2, 1u)) {
            SM5_LOGE("musou", "musou: unlock/clear integration hooks failed");
            return 0;
        }

        /* Disable old vanilla battle-target unlock rows for the 6 SP officers */
        static const struct { int cid; uint8_t exp[2]; } k_old_unlocks[6] = {
            { 20, { 0x24u, 1u } }, /* Zhang He */
            { 22, { 0x18u, 0u } }, /* Cao Pi   */
            { 23, { 0x06u, 1u } }, /* Taishi Ci*/
            { 27, { 0x26u, 0u } }, /* Ling Tong*/
            { 30, { 0x23u, 1u } }, /* Ma Chao  */
            { 40, { 0x2Bu, 0u } }, /* Yueying  */
        };
        static const uint8_t k_disabled_row[2] = { 0x3Fu, 0x00u };
        for (int i = 0; i < 6; i++) {
            uintptr_t row_va = g_va.musou.dat_old_unlock_tbl + (uintptr_t)(k_old_unlocks[i].cid * 2);
            if (!cnt_verify_bytes(row_va, k_old_unlocks[i].exp, 2) ||
                !cnt_write_bytes(row_va, k_disabled_row, 2, "musou")) {
                SM5_LOGE("musou", "musou: failed disabling old unlock row for cid=%d @ 0x%08X",
                            k_old_unlocks[i].cid, (unsigned)row_va);
                return 0;
            }
        }
    }

    g_installed = 1;

    /* Defensive live-state sync: upgrade sentinel 17 -> 23 if GameData already constructed */
    if (g_va.vfs.fn_gamedata_get) {
        typedef int32_t *(__cdecl *fn_gd_t)(void);
        int32_t *gd = ((fn_gd_t)g_va.vfs.fn_gamedata_get)();
        if (sm5_is_valid_ptr(gd) && gd[113] == 17 && gd[114] == 5 && gd[115] == 0) {
            gd[113] = (int32_t)SM5_MUSOU_COUNT;
        }
        content_save_apply_sp_starter_unlocks();
    }

    SM5_LOGI("musou", "musou: active (23-slot Musou Mode, 7-char 3D ring, 276 narration + 72 SP voices, 29 map coords)");
    return 1;
}

void content_musou_log_stats(void)
{
    if (!g_installed) return;
    SM5_LOGI("musou", "musou stats: ring_layouts=%ld narr_voice_remaps=%ld",
                 (long)g_stat_ring_layouts, (long)g_stat_narr_voice_remaps);
}
