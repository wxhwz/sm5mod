/* ============================================================================
 * fps_interp_unit.c - Coalesced SSE2 Bone/Skin Matrix & CClothObject Lerp
 *
 * - CActionMgrComposite double-buffered MatrixBuf0/1 coalesced SSE2 in-place
 *   interpolation across ClothList (+0xF7F78) & AttachList (+0xF94B0).
 * - Direct native gfx/unitcap query for unitcap > 150 distance culling.
 * - CClothObject Verlet-safe SSE2 vertex interpolation (always restored before
 *   the next 60Hz Sim tick to prevent Verlet velocity drift).
 * ============================================================================ */
#include "fps_internal.h"
#include "gfx/unit/unit_cap.h"
#include "sm5_log.h"

#include <stdlib.h>

/* CActionMgrComposite invariant offsets (verified in IDA + live CE) */
#define COMP_OFF_BANKS       0x00u
#define COMP_OFF_TOGGLE      0x18u
#define COMP_OFF_CLOTH_HEAD  0xF7F78u
#define COMP_OFF_ATT_HEAD    0xF94B0u

#define FPS_MAX_MAT_ENTRIES  4096u
#define FPS_HASH_SIZE        8192u
#define FPS_HASH_MASK        (FPS_HASH_SIZE - 1u)

#define FPS_MAX_CLOTH_OBJS   128u
#define FPS_MAX_CLOTH_VEC4   8192u

typedef struct {
    void    *node;
    void    *p_model;
    void    *p_owner;
    uint32_t lod;
    uint32_t m44_off;
    uint32_t m44_bytes;
    uint32_t skin_off;
    uint32_t skin_bytes;
    uint8_t  is_attach;
    uint8_t  visible;
    uint16_t pad;
} fps_mat_entry_t;

typedef struct {
    uint32_t cur_off;
    uint32_t prev_off;
    uint32_t vec4_cnt;
} fps_blend_job_t;

typedef struct {
    void    *obj;
    float   *live_ptr;
    uint32_t cur_vec_off;
    uint32_t prev_vec_off;
    uint32_t vec4_cnt;
    uint32_t interp_ok;
} fps_cloth_slot_t;

/* Bone/Skin matrix double-buffered snapshot state */
static void            *g_snap_comp           = NULL;
static int              g_snap_cur_bank_idx   = -1;
static uint8_t         *g_snap_cur_bank_base  = NULL;
static uint8_t         *g_snap_prev_bank_base = NULL;
static uint32_t         g_snap_cur_cursor     = 0;
static uint32_t         g_snap_prev_cursor    = 0;

static fps_mat_entry_t *g_mat_prev_entries    = NULL;
static fps_mat_entry_t *g_mat_cur_entries     = NULL;
static uint32_t         g_mat_prev_count      = 0;
static uint32_t         g_mat_cur_count       = 0;
static int32_t         *g_mat_prev_hash       = NULL;
static fps_blend_job_t *g_blend_jobs          = NULL;
static uint32_t         g_blend_job_count     = 0;
static int              g_mat_jobs_valid      = 0;
static int              g_mat_dirty           = 0;

static uint8_t         *g_cur_mat_snap        = NULL;
static uint32_t         g_cur_mat_snap_cap    = 0;

/* CClothObject vertex double-buffered snapshot state */
static fps_cloth_slot_t *g_cloth_prev_slots   = NULL;
static fps_cloth_slot_t *g_cloth_cur_slots    = NULL;
static uint32_t          g_cloth_prev_count   = 0;
static uint32_t          g_cloth_cur_count    = 0;
static float            *g_cloth_prev_vecs    = NULL;
static float            *g_cloth_cur_vecs     = NULL;
static int               g_cloth_dirty        = 0;

static inline uint32_t fps_hash_ptr(const void *p)
{
    uint32_t x = (uint32_t)(uintptr_t)p;
    x = ((x >> 4) ^ (x >> 16)) * 0x45D9F3Bu;
    x ^= x >> 16;
    return x & FPS_HASH_MASK;
}

static inline void fps_get_unitcap_info(uint32_t *out_cap, const uint8_t **out_p1)
{
    if (gfx_unitcap_is_active()) {
        *out_cap = gfx_unitcap_get_cap();
        *out_p1  = (const uint8_t *)gfx_unitcap_get_p1_states();
        if (*out_p1) return;
    }
    *out_cap = 150u;
    if (g_va.fps.dat_stage_ctx_ptr) {
        const uint8_t *sc = *(const uint8_t * const *)(uintptr_t)g_va.fps.dat_stage_ctx_ptr;
        *out_p1 = sm5_is_valid_ptr(sc) ? (sc + 0x32200u) : NULL;
    } else {
        *out_p1 = NULL;
    }
}

static inline int fps_is_player_or_officer(const uint8_t *p_act, uint32_t cap_n, const uint8_t *p1_states)
{
    if (!sm5_is_valid_ptr(p_act)) return 0;
    if ((*(const uint32_t *)(p_act + 0xE8u) & 3u) != 0u)
        return 1;
    if (p1_states) {
        int eid = (int)*(const int16_t *)(p_act + 0x38u);
        if (eid >= 0 && (uint32_t)eid < cap_n &&
            *(const uint32_t *)(p1_states + (uint32_t)eid * 0x2Cu + 0x18u) == 0u)
            return 1;
    }
    return 0;
}

static inline const uint8_t *fps_cloth_node_human_act(const uint8_t *node)
{
    uint8_t kind = node[0x56Cu];
    if (kind == 0u)
        return *(const uint8_t * const *)(node + 0x70u);
    if (kind == 3u) {
        uintptr_t u44 = *(const uintptr_t *)(node + 0x44u);
        if (u44 >= 0x10034u && sm5_is_valid_ptr((const void *)u44)) {
            const uint8_t *par = (const uint8_t *)(u44 - 0x34u);
            if (par[0x56Cu] == 0u)
                return *(const uint8_t * const *)(par + 0x70u);
        }
    }
    return NULL;
}

static uint32_t fps_scan_matrix_entries(uint8_t *comp, const fps_bank_desc_t *bank,
                                        fps_mat_entry_t *out, uint32_t max_entries)
{
    uint32_t count = 0;
    uintptr_t b_start = (uintptr_t)bank->base;
    uintptr_t b_end   = b_start + (uintptr_t)bank->cursor;
    uint8_t *node;
    uint32_t guard;
    uint32_t cap_n = 150u;
    const uint8_t *p1_states = NULL;
    int do_dist_filter = 0, n_cams = 0;
    float cam_x[2] = { 0.0f, 0.0f }, cam_z[2] = { 0.0f, 0.0f };
    float dist_sq_lim = 0.0f;

    if (!bank->base || bank->cursor == 0 || bank->cursor > bank->capacity)
        return 0;

    fps_get_unitcap_info(&cap_n, &p1_states);
    if (cap_n > 150u && g_fps_cfg.unit_interp_dist > 0.0f &&
        fps_cam_get_eye_xz(0, &cam_x[0], &cam_z[0])) {
        n_cams = 1;
        if (fps_cam_get_eye_xz(1, &cam_x[1], &cam_z[1]))
            n_cams = 2;
        dist_sq_lim = g_fps_cfg.unit_interp_dist * g_fps_cfg.unit_interp_dist;
        do_dist_filter = 1;
    }

    /* 1) ClothList @ comp + 0xF7F78 (next=+0x6C, owner=+0x70) */
    node = *(uint8_t * const *)(comp + COMP_OFF_CLOTH_HEAD);
    for (guard = 0; sm5_is_valid_ptr(node) && guard < 4096u && count < max_entries; guard++) {
        uint32_t *dw      = (uint32_t *)node;
        uint32_t  lod     = dw[13]; /* +0x34 */
        uint8_t  *p_model = (uint8_t *)(uintptr_t)dw[15]; /* +0x3C */
        uintptr_t p_m44   = (uintptr_t)dw[16]; /* +0x40 */
        uintptr_t p_skin  = (uintptr_t)dw[22]; /* +0x58 */
        uint16_t  flags   = *(const uint16_t *)(node + 0x564u);
        float     fade0   = *(const float *)(node + 0x540u);
        float     fade1   = *(const float *)(node + 0x544u);

        if (sm5_is_valid_ptr(p_model) && p_m44 >= b_start && p_m44 < b_end && lod < 16u) {
            uint8_t  *t1  = *(uint8_t * const *)(p_model + 48u);
            uint8_t  *t2  = sm5_is_valid_ptr(t1) ? *(uint8_t * const *)(t1 + 12u) : NULL;
            uint32_t *v4  = sm5_is_valid_ptr(t2) ? *(uint32_t * const *)(t2 + 4u * lod) : NULL;
            uint8_t  *hdr = sm5_is_valid_ptr(v4) ? (uint8_t *)(uintptr_t)v4[0] : NULL;
            if (sm5_is_valid_ptr(hdr)) {
                int16_t m44_cnt_s = *(const int16_t *)(hdr + 4u);
                if (m44_cnt_s > 0) {
                    uint32_t m44_bytes = (uint32_t)m44_cnt_s << 6;
                    uint32_t skin_bytes = 0, skin_off = 0;
                    int ok = (p_m44 + m44_bytes <= b_end);
                    if (ok && p_skin != 0) {
                        uint32_t skin_cnt = v4[4];
                        if (skin_cnt >= 2u && skin_cnt <= 255u) {
                            skin_bytes = skin_cnt * 48u;
                            if (p_skin >= b_start && p_skin + skin_bytes <= b_end)
                                skin_off = (uint32_t)(p_skin - b_start);
                            else
                                skin_bytes = 0;
                        }
                    }
                    if (ok) {
                        uint8_t *p_owner = (uint8_t *)(uintptr_t)dw[28]; /* +0x70 */
                        uint8_t vis = ((flags & 8u) == 0 &&
                                       (fade0 > 0.0f || fade1 > 0.0f || (flags & 0x800u) != 0))
                                      ? 1u : 0u;
                        if (vis && do_dist_filter) {
                            if ((flags & 0x2E00u) == 0u) {
                                vis = 0u;
                            } else if (!fps_is_player_or_officer(fps_cloth_node_human_act(node), cap_n, p1_states)) {
                                const float *m0 = (const float *)(uintptr_t)p_m44;
                                float dx = m0[12] - cam_x[0], dz = m0[14] - cam_z[0];
                                float d2 = dx * dx + dz * dz;
                                if (n_cams > 1) {
                                    float dx1 = m0[12] - cam_x[1], dz1 = m0[14] - cam_z[1];
                                    float d2_1 = dx1 * dx1 + dz1 * dz1;
                                    if (d2_1 < d2) d2 = d2_1;
                                }
                                if (d2 > dist_sq_lim) vis = 0u;
                            }
                        }
                        {
                            fps_mat_entry_t *e = &out[count++];
                            e->node       = node;
                            e->p_model    = p_model;
                            e->p_owner    = p_owner;
                            e->lod        = lod;
                            e->m44_off    = (uint32_t)(p_m44 - b_start);
                            e->m44_bytes  = m44_bytes;
                            e->skin_off   = skin_off;
                            e->skin_bytes = skin_bytes;
                            e->is_attach  = 0;
                            e->visible    = vis;
                            e->pad        = 0;
                        }
                    }
                }
            }
        }
        node = *(uint8_t * const *)(node + 0x6Cu);
    }

    /* 2) AttachList @ comp + 0xF94B0 (next=+0x74, owner=+0x7C) */
    node = *(uint8_t * const *)(comp + COMP_OFF_ATT_HEAD);
    for (guard = 0; sm5_is_valid_ptr(node) && guard < 2048u && count < max_entries; guard++) {
        uint32_t *dw      = (uint32_t *)node;
        uint32_t  lod     = dw[33]; /* +0x84 */
        uint8_t  *p_model = (uint8_t *)(uintptr_t)dw[35]; /* +0x8C */
        uintptr_t p_m44   = (uintptr_t)dw[36]; /* +0x90 */
        uintptr_t p_skin  = (uintptr_t)dw[42]; /* +0xA8 */

        if (sm5_is_valid_ptr(p_model) && p_m44 >= b_start && p_m44 < b_end && lod < 16u) {
            uint8_t  *t1  = *(uint8_t * const *)(p_model + 48u);
            uint8_t  *t2  = sm5_is_valid_ptr(t1) ? *(uint8_t * const *)(t1 + 12u) : NULL;
            uint32_t *v4  = sm5_is_valid_ptr(t2) ? *(uint32_t * const *)(t2 + 4u * lod) : NULL;
            uint8_t  *hdr = sm5_is_valid_ptr(v4) ? (uint8_t *)(uintptr_t)v4[0] : NULL;
            if (sm5_is_valid_ptr(hdr)) {
                int16_t m44_cnt_s = *(const int16_t *)(hdr + 4u);
                if (m44_cnt_s > 0) {
                    uint32_t m44_bytes = (uint32_t)m44_cnt_s << 6;
                    uint32_t skin_bytes = 0, skin_off = 0;
                    int ok = (p_m44 + m44_bytes <= b_end);
                    if (ok && p_skin != 0) {
                        uint32_t skin_cnt = v4[4];
                        if (skin_cnt >= 2u && skin_cnt <= 255u) {
                            skin_bytes = skin_cnt * 48u;
                            if (p_skin >= b_start && p_skin + skin_bytes <= b_end)
                                skin_off = (uint32_t)(p_skin - b_start);
                            else
                                skin_bytes = 0;
                        }
                    }
                    if (ok) {
                        uint8_t *p_owner = (uint8_t *)(uintptr_t)dw[31]; /* +0x7C */
                        uint8_t vis = 1u;
                        if (do_dist_filter) {
                            const float *m0 = (const float *)(uintptr_t)p_m44;
                            float dx = m0[12] - cam_x[0], dz = m0[14] - cam_z[0];
                            float d2 = dx * dx + dz * dz;
                            if (n_cams > 1) {
                                float dx1 = m0[12] - cam_x[1], dz1 = m0[14] - cam_z[1];
                                float d2_1 = dx1 * dx1 + dz1 * dz1;
                                if (d2_1 < d2) d2 = d2_1;
                            }
                            if (d2 > dist_sq_lim) vis = 0u;
                        }
                        {
                            fps_mat_entry_t *e = &out[count++];
                            e->node       = node;
                            e->p_model    = p_model;
                            e->p_owner    = p_owner;
                            e->lod        = lod;
                            e->m44_off    = (uint32_t)(p_m44 - b_start);
                            e->m44_bytes  = m44_bytes;
                            e->skin_off   = skin_off;
                            e->skin_bytes = skin_bytes;
                            e->is_attach  = 1;
                            e->visible    = vis;
                            e->pad        = 0;
                        }
                    }
                }
            }
        }
        node = *(uint8_t * const *)(node + 0x74u);
    }

    return count;
}

static inline void fps_append_coalesced_job(uint32_t cur_off, uint32_t prev_off, uint32_t bytes)
{
    uint32_t v4 = bytes >> 4;
    if (v4 == 0) return;

    if (g_blend_job_count > 0) {
        fps_blend_job_t *last = &g_blend_jobs[g_blend_job_count - 1u];
        uint32_t last_bytes = last->vec4_cnt << 4;
        if (last->cur_off + last_bytes == cur_off &&
            last->prev_off + last_bytes == prev_off) {
            last->vec4_cnt += v4;
            return;
        }
    }
    if (g_blend_job_count < (FPS_MAX_MAT_ENTRIES * 2u)) {
        fps_blend_job_t *job = &g_blend_jobs[g_blend_job_count++];
        job->cur_off  = cur_off;
        job->prev_off = prev_off;
        job->vec4_cnt = v4;
    }
}

static void fps_scan_cloth_objects(uint8_t *comp, fps_cloth_slot_t *out_slots, uint32_t *out_count,
                                   float *out_vecs, uint32_t *out_vec_used)
{
    typedef struct {
        uint8_t *cloth_ctr;
        uint32_t sub_cnt;
        float    score;
    } cloth_cand_t;
    static cloth_cand_t s_cands[1024];
    uint32_t n_cands = 0, total_sub = 0, sc = 0, vu = 0, guard, ci;
    uint8_t *node;
    float cam_x = 0.0f, cam_z = 0.0f;
    int has_cam = fps_cam_get_eye_xz(0, &cam_x, &cam_z);
    uint32_t cap_n = 150u;
    const uint8_t *p1_states = NULL;
    uint32_t vt_cloth = (uint32_t)g_va.fps.vft_cloth_object;

    *out_count = 0;
    *out_vec_used = 0;
    if (!comp || !vt_cloth) return;

    fps_get_unitcap_info(&cap_n, &p1_states);

    node = *(uint8_t * const *)(comp + COMP_OFF_CLOTH_HEAD);
    for (guard = 0; sm5_is_valid_ptr(node) && guard < 4096u && n_cands < 1024u; guard++) {
        uint16_t flags = *(const uint16_t *)(node + 0x564u);
        uint8_t *cloth_ctr = ((flags & 8u) == 0) ? *(uint8_t * const *)(node + 0x64u) : NULL;
        if (sm5_is_valid_ptr(cloth_ctr)) {
            uint32_t sub_cnt = *(const uint32_t *)(cloth_ctr + 12u);
            uint8_t **sub_arr = *(uint8_t ** const *)(cloth_ctr + 20u);
            if (sub_arr == (uint8_t **)(cloth_ctr + 0x20u) && sub_cnt > 0 && sub_cnt <= 32u) {
                float score = 0.0f;
                const uint8_t *p_hact = fps_cloth_node_human_act(node);
                if (has_cam) {
                    const uint8_t *pos_node = node;
                    if (node[0x56Cu] == 3u) {
                        uintptr_t u44 = *(const uintptr_t *)(node + 0x44u);
                        if (u44 >= 0x10034u && sm5_is_valid_ptr((const void *)u44))
                            pos_node = (const uint8_t *)(u44 - 0x34u);
                    }
                    {
                        float dx = *(const float *)(pos_node + 0xB0u) - cam_x;
                        float dz = *(const float *)(pos_node + 0xB8u) - cam_z;
                        score = dx * dx + dz * dz;
                    }
                }
                if (sm5_is_valid_ptr(p_hact)) {
                    if ((*(const uint32_t *)(p_hact + 0xE8u) & 3u) != 0u) {
                        score = -1.0e12f;
                    } else if (p1_states) {
                        int eid = (int)*(const int16_t *)(p_hact + 0x38u);
                        if (eid >= 0 && (uint32_t)eid < cap_n &&
                            *(const uint32_t *)(p1_states + (uint32_t)eid * 0x2Cu + 0x18u) == 0u)
                            score -= 1.0e9f;
                    }
                }
                s_cands[n_cands].cloth_ctr = cloth_ctr;
                s_cands[n_cands].sub_cnt   = sub_cnt;
                s_cands[n_cands].score     = score;
                n_cands++;
                total_sub += sub_cnt;
            }
        }
        node = *(uint8_t * const *)(node + 0x6Cu);
    }

    if (total_sub > FPS_MAX_CLOTH_OBJS && n_cands > 1u) {
        static const uint32_t gaps[] = { 132u, 57u, 23u, 10u, 4u, 1u };
        uint32_t g, i, j;
        for (g = 0u; g < 6u; g++) {
            uint32_t gap = gaps[g];
            if (gap >= n_cands) continue;
            for (i = gap; i < n_cands; i++) {
                cloth_cand_t t = s_cands[i];
                for (j = i; j >= gap && t.score < s_cands[j - gap].score; j -= gap)
                    s_cands[j] = s_cands[j - gap];
                s_cands[j] = t;
            }
        }
    }

    for (ci = 0u; ci < n_cands && sc < FPS_MAX_CLOTH_OBJS; ci++) {
        uint8_t *cloth_ctr = s_cands[ci].cloth_ctr;
        uint32_t sub_cnt   = s_cands[ci].sub_cnt;
        uint8_t **sub_arr  = *(uint8_t ** const *)(cloth_ctr + 20u);
        uint32_t k;
        for (k = 0; k < sub_cnt && sc < FPS_MAX_CLOTH_OBJS; k++) {
            uint8_t *v5 = sub_arr[k];
            if (!sm5_is_valid_ptr(v5) || *(const uint32_t *)v5 != vt_cloth) continue;
            {
                uint32_t *p_cfg = *(uint32_t * const *)(v5 + 320u);
                float *p_buf    = *(float * const *)(v5 + 348u);
                if (sm5_is_valid_ptr(p_cfg) && sm5_is_valid_ptr(p_buf)) {
                    uint32_t vtx_cnt = p_cfg[1];
                    if (vtx_cnt > 0 && vtx_cnt <= 512u && (vu + vtx_cnt) <= FPS_MAX_CLOTH_VEC4) {
                        fps_cloth_slot_t *s = &out_slots[sc++];
                        s->obj          = v5;
                        s->live_ptr     = p_buf;
                        s->vec4_cnt     = vtx_cnt;
                        s->cur_vec_off  = vu;
                        s->prev_vec_off = 0;
                        s->interp_ok    = 0;
                        memcpy(&out_vecs[vu * 4u], p_buf, (size_t)vtx_cnt * 16u);
                        vu += vtx_cnt;
                    }
                }
            }
        }
    }

    *out_count = sc;
    *out_vec_used = vu;
}

/* ---- Snapshot / Apply / Restore / Invalidate ---- */

int fps_unit_is_dirty(void)
{
    return g_mat_dirty || g_cloth_dirty;
}

void fps_unit_restore_live(void)
{
    uint8_t *comp = (uint8_t *)fps_get_composite();

    if (g_mat_dirty) {
        if (comp && comp == (uint8_t *)g_snap_comp && g_cur_mat_snap && g_snap_cur_bank_idx >= 0) {
            const fps_bank_desc_t *banks = (const fps_bank_desc_t *)(comp + COMP_OFF_BANKS);
            const fps_bank_desc_t *cb = &banks[g_snap_cur_bank_idx];
            if (cb->base == g_snap_cur_bank_base && cb->cursor == g_snap_cur_cursor) {
                uint32_t j;
                for (j = 0; j < g_blend_job_count; j++) {
                    uint32_t off   = g_blend_jobs[j].cur_off;
                    uint32_t bytes = g_blend_jobs[j].vec4_cnt * 16u;
                    memcpy(cb->base + off, g_cur_mat_snap + off, bytes);
                }
            }
        }
        g_mat_dirty = 0;
    }

    if (g_cloth_dirty) {
        uint32_t vt_cloth = (uint32_t)g_va.fps.vft_cloth_object;
        if (comp && comp == (uint8_t *)g_snap_comp && vt_cloth) {
            uint32_t k;
            for (k = 0; k < g_cloth_cur_count; k++) {
                const fps_cloth_slot_t *s = &g_cloth_cur_slots[k];
                if (s->interp_ok && s->obj && s->live_ptr && s->vec4_cnt > 0 &&
                    *(const uint32_t *)s->obj == vt_cloth &&
                    *(float * const *)((const uint8_t *)s->obj + 348u) == s->live_ptr) {
                    memcpy(s->live_ptr, &g_cloth_cur_vecs[s->cur_vec_off * 4u], (size_t)s->vec4_cnt * 16u);
                }
            }
        }
        g_cloth_dirty = 0;
    }
}

void fps_unit_invalidate(int restore_live)
{
    if (restore_live && (g_mat_dirty || g_cloth_dirty))
        fps_unit_restore_live();
    g_snap_comp = NULL;
    g_snap_cur_bank_idx = -1;
    g_snap_cur_bank_base = NULL;
    g_snap_prev_bank_base = NULL;
    g_snap_cur_cursor = 0;
    g_snap_prev_cursor = 0;
    g_mat_prev_count = 0;
    g_mat_cur_count = 0;
    g_blend_job_count = 0;
    g_mat_jobs_valid = 0;
    g_mat_dirty = 0;
    g_cloth_prev_count = 0;
    g_cloth_cur_count = 0;
    g_cloth_dirty = 0;
    g_fps_cfg.bone_jobs_last = 0;
    g_fps_cfg.cloth_objs_last = 0;
}

void fps_unit_capture_after_sim(int sim_ticks)
{
    uint8_t *comp = (uint8_t *)fps_get_composite();
    uint32_t flags = (uint32_t)g_fps_cfg.interp_flags;

    /* 1) Bone/Skin matrix bank capture & diff */
    g_mat_jobs_valid = 0;
    g_blend_job_count = 0;

    if ((flags & FPS_IFLAG_MAT) && sm5_is_valid_ptr(comp) &&
        g_mat_prev_entries && g_mat_cur_entries && g_mat_prev_hash && g_blend_jobs) {
        /* comp+0x18 holds the NEXT write toggle; current sim tick wrote banks[tog ^ 1], prev is banks[tog]. */
        int tog = *(const int32_t *)(comp + COMP_OFF_TOGGLE);
        if (tog == 0 || tog == 1) {
            int cur_b = tog ^ 1;
            const fps_bank_desc_t *banks = (const fps_bank_desc_t *)(comp + COMP_OFF_BANKS);
            const fps_bank_desc_t *cb = &banks[cur_b];
            const fps_bank_desc_t *pb = &banks[tog];

            {
                fps_mat_entry_t *tmp = g_mat_prev_entries;
                g_mat_prev_entries = g_mat_cur_entries;
                g_mat_cur_entries  = tmp;
                g_mat_prev_count   = g_mat_cur_count;
            }
            int old_bank = g_snap_cur_bank_idx;
            uint8_t *old_base = g_snap_cur_bank_base;
            uint32_t old_cur  = g_snap_cur_cursor;

            g_snap_comp           = comp;
            g_snap_cur_bank_idx   = cur_b;
            g_snap_cur_bank_base  = cb->base;
            g_snap_cur_cursor     = cb->cursor;
            g_snap_prev_bank_base = pb->base;
            g_snap_prev_cursor    = pb->cursor;

            if (sm5_is_valid_ptr(cb->base) && cb->cursor > 0u && cb->cursor <= cb->capacity) {
                if (cb->cursor > g_cur_mat_snap_cap) {
                    uint32_t new_cap = (cb->cursor + 65535u) & ~65535u;
                    uint8_t *nbuf = (uint8_t *)realloc(g_cur_mat_snap, new_cap);
                    if (nbuf) {
                        g_cur_mat_snap = nbuf;
                        g_cur_mat_snap_cap = new_cap;
                    }
                }
                g_mat_cur_count = fps_scan_matrix_entries(comp, cb, g_mat_cur_entries, FPS_MAX_MAT_ENTRIES);
                if (g_cur_mat_snap && cb->cursor <= g_cur_mat_snap_cap)
                    memcpy(g_cur_mat_snap, cb->base, cb->cursor);

                if (sim_ticks == 1 && old_bank >= 0 && cur_b != old_bank &&
                    pb->base == old_base && pb->cursor == old_cur &&
                    g_mat_cur_count > 0u && g_mat_prev_count > 0u && g_cur_mat_snap) {
                    uint32_t i;
                    int order_exact = (g_mat_cur_count == g_mat_prev_count);
                    if (order_exact) {
                        for (i = 0; i < g_mat_cur_count; i++) {
                            if (g_mat_cur_entries[i].node != g_mat_prev_entries[i].node) {
                                order_exact = 0;
                                break;
                            }
                        }
                    }
                    if (!order_exact) {
                        memset(g_mat_prev_hash, 0xFF, FPS_HASH_SIZE * sizeof(int32_t));
                        for (i = 0; i < g_mat_prev_count; i++) {
                            uint32_t h = fps_hash_ptr(g_mat_prev_entries[i].node);
                            while (g_mat_prev_hash[h] != -1)
                                h = (h + 1u) & FPS_HASH_MASK;
                            g_mat_prev_hash[h] = (int32_t)i;
                        }
                    }

                    for (i = 0; i < g_mat_cur_count; i++) {
                        const fps_mat_entry_t *ce = &g_mat_cur_entries[i];
                        const fps_mat_entry_t *pe = NULL;
                        if (!ce->visible) continue;

                        if (order_exact) {
                            pe = &g_mat_prev_entries[i];
                        } else {
                            uint32_t h = fps_hash_ptr(ce->node);
                            while (g_mat_prev_hash[h] != -1) {
                                int32_t idx = g_mat_prev_hash[h];
                                if (g_mat_prev_entries[idx].node == ce->node) {
                                    pe = &g_mat_prev_entries[idx];
                                    break;
                                }
                                h = (h + 1u) & FPS_HASH_MASK;
                            }
                        }
                        if (!pe || pe->p_model != ce->p_model || pe->p_owner != ce->p_owner ||
                            pe->lod != ce->lod || pe->m44_bytes != ce->m44_bytes)
                            continue;

                        /* Teleport / flip guard on root m44 matrix */
                        {
                            const float *cm = (const float *)(g_cur_mat_snap + ce->m44_off);
                            const float *pm = (const float *)(pb->base + pe->m44_off);
                            float dx = cm[12] - pm[12];
                            float dy = cm[13] - pm[13];
                            float dz = cm[14] - pm[14];
                            float dot_r0 = cm[0] * pm[0] + cm[1] * pm[1] + cm[2] * pm[2];
                            if ((dx * dx + dy * dy + dz * dz) > (180.0f * 180.0f) || dot_r0 < -0.25f)
                                continue;
                        }

                        fps_append_coalesced_job(ce->m44_off, pe->m44_off, ce->m44_bytes);
                        if (ce->skin_bytes > 0u && ce->skin_bytes == pe->skin_bytes)
                            fps_append_coalesced_job(ce->skin_off, pe->skin_off, ce->skin_bytes);
                    }
                    g_mat_jobs_valid = (g_blend_job_count > 0u) ? 1 : 0;
                }
            }
        }
    }
    g_fps_cfg.bone_jobs_last = (int)g_blend_job_count;

    /* 2) CClothObject vertex capture & match */
    {
        uint32_t matched_cloth = 0;
        if ((flags & FPS_IFLAG_CLOTH) && sm5_is_valid_ptr(comp) &&
            g_cloth_prev_slots && g_cloth_cur_slots && g_cloth_prev_vecs && g_cloth_cur_vecs) {
            fps_cloth_slot_t *ts = g_cloth_prev_slots;
            float *tv = g_cloth_prev_vecs;
            uint32_t vu = 0;
            g_cloth_prev_slots = g_cloth_cur_slots; g_cloth_cur_slots = ts;
            g_cloth_prev_vecs  = g_cloth_cur_vecs;  g_cloth_cur_vecs  = tv;
            g_cloth_prev_count = g_cloth_cur_count;

            fps_scan_cloth_objects(comp, g_cloth_cur_slots, &g_cloth_cur_count, g_cloth_cur_vecs, &vu);
            if (sim_ticks == 1 && g_cloth_cur_count > 0u && g_cloth_prev_count > 0u) {
                uint32_t ci;
                for (ci = 0; ci < g_cloth_cur_count; ci++) {
                    fps_cloth_slot_t *cs = &g_cloth_cur_slots[ci];
                    uint32_t pi = ci;
                    int found = 0;
                    if (pi < g_cloth_prev_count && g_cloth_prev_slots[pi].obj == cs->obj &&
                        g_cloth_prev_slots[pi].vec4_cnt == cs->vec4_cnt) {
                        found = 1;
                    } else {
                        for (pi = 0; pi < g_cloth_prev_count; pi++) {
                            if (g_cloth_prev_slots[pi].obj == cs->obj &&
                                g_cloth_prev_slots[pi].vec4_cnt == cs->vec4_cnt) {
                                found = 1;
                                break;
                            }
                        }
                    }
                    if (found) {
                        const float *cp = &g_cloth_cur_vecs[cs->cur_vec_off * 4u];
                        const float *pp = &g_cloth_prev_vecs[g_cloth_prev_slots[pi].cur_vec_off * 4u];
                        float dx = cp[0] - pp[0], dy = cp[1] - pp[1], dz = cp[2] - pp[2];
                        if ((dx * dx + dy * dy + dz * dz) <= (180.0f * 180.0f)) {
                            cs->prev_vec_off = g_cloth_prev_slots[pi].cur_vec_off;
                            cs->interp_ok = 1u;
                            matched_cloth++;
                        }
                    }
                }
            }
        } else {
            g_cloth_cur_count = 0;
        }
        g_fps_cfg.cloth_objs_last = (int)matched_cloth;
    }
}

int fps_unit_apply_before_draw(float alpha, uint32_t flags)
{
    int did_any = 0;
    uint8_t *comp = (uint8_t *)fps_get_composite();

    if ((flags & FPS_IFLAG_MAT) && g_mat_jobs_valid && g_cur_mat_snap) {
        if (comp && comp == (uint8_t *)g_snap_comp && g_snap_cur_bank_idx >= 0) {
            const fps_bank_desc_t *banks = (const fps_bank_desc_t *)(comp + COMP_OFF_BANKS);
            const fps_bank_desc_t *cb = &banks[g_snap_cur_bank_idx];
            const fps_bank_desc_t *pb = &banks[g_snap_cur_bank_idx ^ 1];
            if (cb->base == g_snap_cur_bank_base && cb->cursor == g_snap_cur_cursor &&
                pb->base == g_snap_prev_bank_base && pb->cursor == g_snap_prev_cursor) {
                uint32_t j;
                for (j = 0; j < g_blend_job_count; j++) {
                    const fps_blend_job_t *job = &g_blend_jobs[j];
                    fps_lerp_vec4_sse2((float *)(cb->base + job->cur_off),
                                       (const float *)(pb->base + job->prev_off),
                                       (const float *)(g_cur_mat_snap + job->cur_off),
                                       job->vec4_cnt, alpha);
                }
                g_mat_dirty = 1;
                did_any = 1;
            }
        }
    } else if (g_mat_dirty) {
        fps_unit_restore_live();
    }

    if ((flags & FPS_IFLAG_CLOTH) && g_cloth_cur_count > 0u) {
        uint32_t vt_cloth = (uint32_t)g_va.fps.vft_cloth_object;
        if (comp && comp == (uint8_t *)g_snap_comp && vt_cloth) {
            uint32_t k;
            for (k = 0; k < g_cloth_cur_count; k++) {
                const fps_cloth_slot_t *s = &g_cloth_cur_slots[k];
                if (!s->interp_ok || !s->obj || !s->live_ptr || s->vec4_cnt == 0) continue;
                if (*(const uint32_t *)s->obj != vt_cloth ||
                    *(float * const *)((const uint8_t *)s->obj + 348u) != s->live_ptr)
                    continue;
                fps_lerp_vec4_sse2(s->live_ptr,
                                   &g_cloth_prev_vecs[s->prev_vec_off * 4u],
                                   &g_cloth_cur_vecs[s->cur_vec_off * 4u],
                                   s->vec4_cnt, alpha);
                g_cloth_dirty = 1;
                did_any = 1;
            }
        }
    } else if (g_cloth_dirty) {
        fps_unit_restore_live();
    }

    return did_any;
}

int fps_unit_install(void)
{
    g_mat_prev_entries = (fps_mat_entry_t *)calloc(FPS_MAX_MAT_ENTRIES, sizeof(fps_mat_entry_t));
    g_mat_cur_entries  = (fps_mat_entry_t *)calloc(FPS_MAX_MAT_ENTRIES, sizeof(fps_mat_entry_t));
    g_mat_prev_hash    = (int32_t *)malloc(FPS_HASH_SIZE * sizeof(int32_t));
    g_blend_jobs       = (fps_blend_job_t *)calloc(FPS_MAX_MAT_ENTRIES * 2u, sizeof(fps_blend_job_t));
    g_cloth_prev_slots = (fps_cloth_slot_t *)calloc(FPS_MAX_CLOTH_OBJS, sizeof(fps_cloth_slot_t));
    g_cloth_cur_slots  = (fps_cloth_slot_t *)calloc(FPS_MAX_CLOTH_OBJS, sizeof(fps_cloth_slot_t));
    g_cloth_prev_vecs  = (float *)malloc(FPS_MAX_CLOTH_VEC4 * 4u * sizeof(float));
    g_cloth_cur_vecs   = (float *)malloc(FPS_MAX_CLOTH_VEC4 * 4u * sizeof(float));

    if (!g_mat_prev_entries || !g_mat_cur_entries || !g_mat_prev_hash || !g_blend_jobs ||
        !g_cloth_prev_slots || !g_cloth_cur_slots || !g_cloth_prev_vecs || !g_cloth_cur_vecs) {
        SM5_LOGE("fps", "Failed to allocate unit/cloth interpolation buffers");
        return 0;
    }
    return 1;
}

void fps_unit_shutdown(int process_terminating)
{
    /* Never restore live game pointers during process termination: the game
     * has already freed its CActionMgrComposite/CClothObject heaps before detach. */
    fps_unit_invalidate(process_terminating ? 0 : 1);
    if (process_terminating) return;
    free(g_mat_prev_entries); g_mat_prev_entries = NULL;
    free(g_mat_cur_entries);  g_mat_cur_entries  = NULL;
    free(g_mat_prev_hash);    g_mat_prev_hash    = NULL;
    free(g_blend_jobs);       g_blend_jobs       = NULL;
    free(g_cur_mat_snap);     g_cur_mat_snap     = NULL; g_cur_mat_snap_cap = 0;
    free(g_cloth_prev_slots); g_cloth_prev_slots = NULL;
    free(g_cloth_cur_slots);  g_cloth_cur_slots  = NULL;
    free(g_cloth_prev_vecs);  g_cloth_prev_vecs  = NULL;
    free(g_cloth_cur_vecs);   g_cloth_cur_vecs   = NULL;
}
