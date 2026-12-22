/* ============================================================================
 * unit_visibility.c - G12 Density Fade Removal & B84 Far-Unit / Camp Management
 * ============================================================================ */
#include "unit_visibility.h"
#include "unit_cap.h"
#include "sm5_hook.h"
#include "sm5_log.h"
#include "sm5_param.h"
#include "sm5_va.h"

#include <string.h>

/* ---- Struct offsets & constants ------------------------------------- */
#define B84_GATE_DISP      3u
#define B84_OFF_CMD        0x002A0u    /* StageCtx.commander_units[80] (0xF8) */
#define B84_STRIDE_CMD     0x000F8u
#define B84_OFF_ROWS       0x05020u    /* StageCtx.stage_time_rows[300](0x268)*/
#define B84_STRIDE_ROW     0x00268u
#define B84_OFF_QUEUE      0x34F34u    /* StageCtx.init_buffers (inline ring) */
#define B84_OFF_Q_COUNT    0x35194u    /* init_buffers.n_state_count (+0x260) */

#define B84_OFF_TABLEA_POS 0x02D40u    /* BattleSingleton.tableA[r].pos (+64) */
#define B84_STRIDE_TABLEA  0x000B0u

#define B84_OFF_PBR_CNT    0x001F0u    /* player_count (1 or 2)               */
#define B84_STRIDE_PBR     0x000F8u

#define B84_OFF_CAMP_LISTS 0x54F60u    /* CampIdList[4] (stride 16)           */
#define B84_OFF_CAMP_LIMS  0x54FA0u    /* uint32_t limits[4]                  */
#define B84_OFF_CAMP_RCUR  0x54FB4u    /* n_scan_row_cursor                   */
#define B84_OFF_CAMP_SCUR  0x54FB8u    /* n_scan_slot_cursor                  */
#define B84_OFF_CAMPWORD   0x54FBCu    /* int16_t n_retire_base               */

#define B84_WORD_MAX       29767       /* base+3000 must stay <= 32767        */
#define B84_MAX_ENTRIES    1024        /* matches unitcap max N=1024          */
#define B84_NUM_ROWS       300u
#define B84_IMMUNE         (-2147483647 - 1)

/* ---- Configuration & live state ------------------------------------- */
static int g_cfg_no_density_fade = 1;
static int g_cfg_b84_enable      = 1;
static int g_cfg_ufar            = 1;
static int g_cfg_gate_dist       = 14000;
static int g_cfg_camp            = 1;
static int g_cfg_camp_base       = 12000;
static int g_cfg_camp_word       = 1;
static int g_cfg_off_bias        = 5000;
static int g_cfg_scan            = 1;
static int g_cfg_off_cap         = 0;
static int g_cfg_spawn_cap       = 0;

static float g_gate_value        = 14000.0f;

static void b84_on_gate_dist_change(const sm5_param_t *p)
{
    (void)p;
    if (g_cfg_gate_dist < 100) g_cfg_gate_dist = 100;
    if (g_cfg_gate_dist > 500000) g_cfg_gate_dist = 500000;
    g_gate_value = (float)g_cfg_gate_dist;
}

static const sm5_param_t k_unit_vis_params[] = {
    {
        .section = "Unit", .key = "NoDensityFade", .env_alias = "SM5GFX_DENSITY",
        .label = "Remove Unit Density Fade (G12)",
        .tooltip = "Disable vanilla crowd-count alpha fade that makes nearby soldiers turn transparent",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_no_density_fade, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Unit", .key = "UnitFarEnable", .env_alias = "SM5GFX_B84",
        .label = "Extended Unit Distance & Camp (B84)",
        .tooltip = "Master switch for far-unit render gate, 32-bit camp retire, officer bias, and two-pass spawn scan",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_b84_enable, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Unit", .key = "UnitRenderGate", .env_alias = "SM5GFX_B84UFAR",
        .label = "Far Unit Render Gate",
        .tooltip = "Expand the 10000u hard unit render cutoff to UnitRenderGateDist",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_ufar, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Unit", .key = "UnitRenderGateDist", .env_alias = "SM5GFX_B84UFARDIST",
        .label = "Unit Render Gate Distance",
        .tooltip = "Maximum unit render distance in game units (stock 10000, default 14000)",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_gate_dist, .def_val = 14000, .min_val = 100, .max_val = 500000, .step = 500,
        .on_change = b84_on_gate_dist_change
    },
    {
        .section = "Unit", .key = "CampRetire32", .env_alias = "SM5GFX_B84CAMP",
        .label = "32-Bit Camp Retire & Sort",
        .tooltip = "Replace 16-bit camp retire/sort to prevent wraparound at extended distances",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_camp, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Unit", .key = "CampRetireBase", .env_alias = "SM5GFX_B84CAMPBASE",
        .label = "Camp Retire Base Distance",
        .tooltip = "Base retire distance (retires at Base+3000; 0=follow game camp word)",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_camp_base, .def_val = 12000, .min_val = 0, .max_val = 500000, .step = 500
    },
    {
        .section = "Unit", .key = "CampWordSync", .env_alias = "SM5GFX_B84CAMPWORD",
        .label = "Sync Camp Retire Word",
        .tooltip = "Sync camp+0x54FBC retire base word with CampRetireBase (clamped to 29767)",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_camp_word, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Unit", .key = "OfficerSortBias", .env_alias = "SM5GFX_B84OFFBIAS",
        .label = "Named Officer Priority Bias",
        .tooltip = "Sort priority bonus for named officers (stock 1000, default 5000, 0=unchanged)",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_off_bias, .def_val = 5000, .min_val = 0, .max_val = 12000, .step = 500
    },
    {
        .section = "Unit", .key = "SmartRowScan", .env_alias = "SM5GFX_B84SCAN",
        .label = "Two-Pass Officer-First Spawn Scan",
        .tooltip = "Fast-track nearby officers before round-robin soldier sweep",
        .type = SM5_PARAM_BOOL, .apply = SM5_APPLY_RESTART, .flags = SM5_PF_NONE,
        .value_ptr = &g_cfg_scan, .def_val = 1, .min_val = 0, .max_val = 1, .step = 1
    },
    {
        .section = "Unit", .key = "OfficerSpawnCap", .env_alias = "SM5GFX_B84OFFCAP",
        .label = "Officer Spawns Per Frame",
        .tooltip = "0=Auto (3 at stock 150, 4 at UnitCap>150); 1..8 explicit override",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_off_cap, .def_val = 0, .min_val = 0, .max_val = 8, .step = 1
    },
    {
        .section = "Unit", .key = "FrameSpawnCap", .env_alias = "SM5GFX_B84SPAWNCAP",
        .label = "Total Spawns Per Frame",
        .tooltip = "0=Auto (scales with UnitCap); 1..32 explicit override",
        .type = SM5_PARAM_INT, .apply = SM5_APPLY_LIVE, .flags = SM5_PF_ADVANCED,
        .value_ptr = &g_cfg_spawn_cap, .def_val = 0, .min_val = 0, .max_val = 32, .step = 1
    }
};

/* ---- Asm stubs & shared state --------------------------------------- */
extern void  b84_sortkey_probe(void);
extern void  b84_retire_hook(void);
extern int   b84_retire_impl(int p_array, int camp);
extern void  b84_scan_hook(void);
extern void *b84_scan_impl(void *camp);

extern int   b84_call_sortkey(int id);
extern void  b84_call_retireslot(int id);
extern void  b84_call_queuepush(void *p_init_buffers, int state_index);
extern void  b84_call_getworldpos4(const void *p_pbr_entry, float *p_out4);
extern int   b84_call_row_getstate(int row_idx);
extern int   b84_call_sortoffset(int row_idx, int bit_slot);
extern void  b84_call_spawn_entry(int slot_cursor, void *camp, int row_idx,
                                  int bit_slot, int list_idx);

volatile int __attribute__((used)) g_b84_dist32 = 0;
volatile int __attribute__((used)) g_b84_key32  = 0;
void *__attribute__((used)) g_b84_ftol2          = NULL;
void *__attribute__((used)) g_b84_fn_sortkey     = NULL;
void *__attribute__((used)) g_b84_fn_retireslot  = NULL;
void *__attribute__((used)) g_b84_fn_queuepush   = NULL;
void *__attribute__((used)) g_b84_fn_getworldpos4= NULL;
void *__attribute__((used)) g_b84_fn_row_getstate= NULL;
void *__attribute__((used)) g_b84_fn_sortoffset  = NULL;
void *__attribute__((used)) g_b84_fn_spawn_entry = NULL;

__asm__(
".text\n"

".globl _b84_sortkey_probe\n"
"_b84_sortkey_probe:\n"
"    call dword ptr [_g_b84_ftol2]\n"
"    mov  dword ptr [_g_b84_dist32], eax\n"
"    add  eax, edi\n"
"    mov  dword ptr [_g_b84_key32], eax\n"
"    ret\n"

".globl _b84_retire_hook\n"
"_b84_retire_hook:\n"
"    mov  eax, dword ptr [esp+4]\n"
"    push eax\n"
"    push esi\n"
"    call _b84_retire_impl\n"
"    add  esp, 8\n"
"    ret  4\n"

".globl _b84_scan_hook\n"
"_b84_scan_hook:\n"
"    push dword ptr [esp+4]\n"
"    call _b84_scan_impl\n"
"    add  esp, 4\n"
"    ret  4\n"

".globl _b84_call_sortkey\n"
"_b84_call_sortkey:\n"
"    mov  eax, dword ptr [esp+4]\n"
"    call dword ptr [_g_b84_fn_sortkey]\n"
"    ret\n"

".globl _b84_call_retireslot\n"
"_b84_call_retireslot:\n"
"    push dword ptr [esp+4]\n"
"    call dword ptr [_g_b84_fn_retireslot]\n"
"    ret\n"

".globl _b84_call_queuepush\n"
"_b84_call_queuepush:\n"
"    push edi\n"
"    mov  ecx, dword ptr [esp+8]\n"
"    mov  edi, dword ptr [esp+12]\n"
"    call dword ptr [_g_b84_fn_queuepush]\n"
"    pop  edi\n"
"    ret\n"

".globl _b84_call_getworldpos4\n"
"_b84_call_getworldpos4:\n"
"    push esi\n"
"    mov  eax, dword ptr [esp+8]\n"
"    mov  esi, dword ptr [esp+12]\n"
"    call dword ptr [_g_b84_fn_getworldpos4]\n"
"    pop  esi\n"
"    ret\n"

".globl _b84_call_row_getstate\n"
"_b84_call_row_getstate:\n"
"    mov  eax, dword ptr [esp+4]\n"
"    call dword ptr [_g_b84_fn_row_getstate]\n"
"    ret\n"

".globl _b84_call_sortoffset\n"
"_b84_call_sortoffset:\n"
"    mov  eax, dword ptr [esp+4]\n"
"    push dword ptr [esp+8]\n"
"    call dword ptr [_g_b84_fn_sortoffset]\n"
"    ret\n"

".globl _b84_call_spawn_entry\n"
"_b84_call_spawn_entry:\n"
"    mov  ecx, dword ptr [esp+4]\n"
"    push dword ptr [esp+20]\n"
"    push dword ptr [esp+20]\n"
"    push dword ptr [esp+20]\n"
"    push dword ptr [esp+20]\n"
"    call dword ptr [_g_b84_fn_spawn_entry]\n"
"    ret\n"
);

/* ---- Helpers -------------------------------------------------------- */
static inline void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline float b84_sqrtf(float x)
{
    float r;
    __asm__("sqrtss %0, %1" : "=x"(r) : "x"(x));
    return r;
}

/* ---- C body of 32-bit CampData_RetireFarUnits (0x52FC70) ------------ */
typedef struct {
    int      key;
    int      dist;
    uint16_t id;
} b84_ent_t;

static b84_ent_t g_b84_retire_buf[B84_MAX_ENTRIES];

static inline int b84_ent_less(const b84_ent_t *a, const b84_ent_t *b)
{
    return (a->key < b->key) || (a->key == b->key && a->id < b->id);
}

static void b84_sort_kept(b84_ent_t *e, int n)
{
    static const int gaps[] = { 132, 57, 23, 10, 4, 1 };
    int i, j, inv = 0;

    if (n <= 1)
        return;

    for (i = 1; i < n; i++) {
        if (b84_ent_less(&e[i], &e[i - 1]))
            inv++;
    }
    if (inv == 0)
        return;

    if (n <= 48 || inv * 8 <= n) {
        for (i = 1; i < n; i++) {
            b84_ent_t t = e[i];
            if (!b84_ent_less(&t, &e[i - 1]))
                continue;
            j = i - 1;
            do {
                e[j + 1] = e[j];
                j--;
            } while (j >= 0 && b84_ent_less(&t, &e[j]));
            e[j + 1] = t;
        }
    } else {
        int g;
        for (g = 0; g < (int)SM5_ARRAY_LEN(gaps); g++) {
            int gap = gaps[g];
            if (gap >= n)
                continue;
            for (i = gap; i < n; i++) {
                b84_ent_t t = e[i];
                for (j = i; j >= gap && b84_ent_less(&t, &e[j - gap]); j -= gap)
                    e[j] = e[j - gap];
                e[j] = t;
            }
        }
    }
}

int __attribute__((used, noinline, force_align_arg_pointer))
b84_retire_impl(int p_array, int camp)
{
    uint32_t *ctx = (uint32_t *)(uintptr_t)p_array;
    uint32_t *arr;
    int cap, count, n, i, kept;
    int threshold, hard_dist;
    void *stage, *queue;
    b84_ent_t *e = g_b84_retire_buf;
    static uint32_t s_calls, s_retired, s_retired_hard;
    static int s_bad_logged, s_null_logged;

    if (!sm5_is_valid_ptr(ctx))
        return 0;
    arr = (uint32_t *)(uintptr_t)ctx[0];
    cap = (int)ctx[1];
    count = (int)ctx[2];
    n = count;
    if (n <= 0) {
        ctx[2] = 0;
        return 0;
    }
    if (!sm5_is_valid_ptr(arr) || n > B84_MAX_ENTRIES || cap < 0) {
        if (!s_bad_logged++)
            SM5_LOGW("unit_vis", "B84 camp: bad ctx %p arr=%p cap=%d n=%d",
                     (void *)ctx, (void *)arr, cap, n);
        return 0;
    }

    stage = *(void **)g_va.unit.dat_stage_ctx_ptr;
    if (!sm5_is_valid_ptr(stage)) {
        if (!s_null_logged++)
            SM5_LOGW("unit_vis", "B84 camp: StageCtx is null");
        return 0;
    }
    queue = (uint8_t *)stage + B84_OFF_QUEUE;

    if (g_cfg_camp_base > 0) {
        threshold = g_cfg_camp_base + 3000;
    } else if (sm5_is_user_ptr((uintptr_t)camp)) {
        int16_t w;
        memcpy(&w, (const void *)((uintptr_t)camp + B84_OFF_CAMPWORD), 2);
        threshold = (int)w + 3000;
    } else {
        threshold = 32767;
    }
    hard_dist = threshold + 2000;

    {
        uint8_t *stage_b = (uint8_t *)stage;
        const uint8_t *pbr = *(const uint8_t *const *)g_va.unit.dat_pbr_ptr;
        const uint8_t *actmgr = *(const uint8_t *const *)g_va.unit.dat_actmgr_ptr;
        const uint8_t *act_data = NULL;
        const uint8_t *p1_states = (const uint8_t *)gfx_unitcap_get_p1_states();
        const uint8_t *p2_main = (const uint8_t *)gfx_unitcap_get_p2_main();
        uint32_t cap_n = gfx_unitcap_get_cap();
        uint32_t n_players = 0u, enemy_mask = 0u;
        int pid0 = -1, pid1 = -1;
        float ppos[2][4];
        int fast_ok = 0;

        if (!sm5_is_valid_ptr(actmgr))
            actmgr = *(const uint8_t *const *)g_va.unit.dat_ifacemgr_ptr;
        if (sm5_is_valid_ptr(actmgr))
            act_data = *(const uint8_t *const *)(actmgr + 8u);
        if (!p1_states)
            p1_states = stage_b + 0x32200u;
        if (!p2_main && sm5_is_valid_ptr(act_data))
            p2_main = act_data + 0x1410u;

        if (sm5_is_valid_ptr(pbr) && sm5_is_valid_ptr(act_data) && sm5_is_valid_ptr(p2_main)) {
            n_players = *(const uint32_t *)(pbr + B84_OFF_PBR_CNT);
            if (n_players > 2u) n_players = 2u;
            if (n_players >= 1u) {
                uint32_t pi;
                uint32_t pbr_fac = *(const uint32_t *)(pbr + 0x94u);
                for (pi = 0u; pi < n_players; pi++)
                    b84_call_getworldpos4(pbr + pi * B84_STRIDE_PBR, ppos[pi]);
                enemy_mask = *(const uint32_t *)(stage_b + 0x18u + pbr_fac * 0xDCu);
                pid0 = (int)*(const int16_t *)(act_data + 0x46E48u);
                pid1 = (int)*(const int16_t *)(act_data + 0x46E4Au);
                fast_ok = 1;
            }
        }

        kept = 0;
        for (i = 0; i < n; i++) {
            uint32_t id = arr[i] & 0xFFFFu;
            int key = 0, dist = -1, retire = 0;
            int did_fast = 0;

            if (fast_ok && id < cap_n) {
                const uint8_t *st = p1_states + id * 0x2Cu;
                if ((st[0x28u] & 8u) != 0u) {
                    key = B84_IMMUNE;
                    dist = -1;
                    did_fast = 1;
                } else {
                    int eid = *(const int *)(st + 0x0Cu);
                    const uint8_t *slot = NULL;
                    if (eid == pid0)
                        slot = act_data + 0x0E30u;
                    else if (eid == pid1)
                        slot = act_data + 0x0E30u + 0x2F0u;
                    else if (eid >= 0 && (uint32_t)eid < cap_n)
                        slot = p2_main + (uint32_t)eid * 0x2D8u;

                    if (sm5_is_valid_ptr(slot)) {
                        const uint32_t *vt = *(const uint32_t *const *)slot;
                        if (sm5_is_valid_ptr(vt) && vt[30] == (uint32_t)g_va.unit.fn_act_human_vt30) {
                            uint32_t row_idx = *(const uint32_t *)(st + 0x14u);
                            uint32_t bit_slot = *(const uint32_t *)(st + 0x18u);
                            float ax = *(const float *)(slot + 0x1A0u);
                            float az = *(const float *)(slot + 0x1A8u);
                            float dx = ax - ppos[0][0];
                            float dz = az - ppos[0][2];
                            float dsq = dx * dx + dz * dz;
                            int sort_off = 0;

                            if (n_players > 1u) {
                                float dx1 = ax - ppos[1][0];
                                float dz1 = az - ppos[1][2];
                                float d1 = dx1 * dx1 + dz1 * dz1;
                                if (d1 < dsq) dsq = d1;
                            }
                            dist = (int)b84_sqrtf(dsq);
                            if (bit_slot == 0u) {
                                sort_off = b84_call_sortoffset((int)row_idx, 0);
                            } else if (row_idx < B84_NUM_ROWS) {
                                const uint8_t *row = stage_b + B84_OFF_ROWS + row_idx * B84_STRIDE_ROW;
                                uint32_t cmd_slot = *(const uint32_t *)(row + 0x44u);
                                if (cmd_slot < 80u) {
                                    const uint8_t *cmd = stage_b + B84_OFF_CMD + cmd_slot * B84_STRIDE_CMD;
                                    uint32_t fac = *(const uint32_t *)(cmd + 0x40u);
                                    if (((1u << (fac & 31u)) & enemy_mask) != 0u)
                                        sort_off = -1000;
                                    if ((cmd[0x5Eu] & 0x10u) != 0u)
                                        sort_off -= 1500;
                                }
                            }
                            key = dist + sort_off;
                            if (key >= threshold) {
                                retire = 1;
                            } else if (dist >= hard_dist) {
                                retire = 1;
                                s_retired_hard++;
                            }
                            did_fast = 1;
                        }
                    }
                }
            }

            if (!did_fast) {
                int ax = b84_call_sortkey((int)id) & 0xFFFF;
                if (ax == 0x8000) {
                    key = B84_IMMUNE;
                    dist = -1;
                } else {
                    key = g_b84_key32;
                    dist = g_b84_dist32;
                    if (key >= threshold) {
                        retire = 1;
                    } else if (dist >= hard_dist) {
                        retire = 1;
                        s_retired_hard++;
                    }
                }
            }

            if (retire) {
                b84_call_retireslot((int)id);
                b84_call_queuepush(queue, (int)id);
                s_retired++;
            } else {
                e[kept].id   = (uint16_t)id;
                e[kept].key  = key;
                e[kept].dist = dist;
                kept++;
            }
        }
    }

    b84_sort_kept(e, kept);

    if (kept > cap)
        kept = cap;
    for (i = 0; i < kept; i++) {
        int k = e[i].key;
        int k16;
        if (k == B84_IMMUNE)
            k16 = 0x8000;
        else if (k > 32767)
            k16 = 32767;
        else if (k < -32768)
            k16 = -32768;
        else
            k16 = k;
        arr[i] = (uint32_t)e[i].id | ((uint32_t)(uint16_t)k16 << 16);
    }
    ctx[2] = (uint32_t)kept;

    s_calls++;
    if (s_calls == 1u || (s_calls % 600u) == 0u) {
        SM5_LOGD("unit_vis", "B84 camp: called=%u n=%d kept=%d retired=%u(hard=%u) thr=%d",
                 s_calls, n, kept, s_retired, s_retired_hard, threshold);
    }
    return 0;
}

/* ---- C body of two-pass ScanNearbyRows (0x5305E0) ------------------- */
static inline float b84_min_dist_sq(float rx, float rz,
                                    const float ppos[2][4], uint32_t n_players)
{
    float dx = rx - ppos[0][0];
    float dz = rz - ppos[0][2];
    float best = dx * dx + dz * dz;
    if (n_players > 1u) {
        float dx1 = rx - ppos[1][0];
        float dz1 = rz - ppos[1][2];
        float d1 = dx1 * dx1 + dz1 * dz1;
        if (d1 < best)
            best = d1;
    }
    return best;
}

static inline float b84_row_dist_sq(const uint8_t *stage, const uint8_t *bsing,
                                    uint32_t row_idx, uint32_t cmd_slot,
                                    const float ppos[2][4], uint32_t n_players)
{
    const uint8_t *cmd = stage + B84_OFF_CMD + cmd_slot * B84_STRIDE_CMD;
    float rx, rz;
    if ((*(const uint32_t *)(cmd + 0x5Cu) & 0x00E00000u) != 0u) {
        const uint8_t *row = stage + B84_OFF_ROWS + row_idx * B84_STRIDE_ROW;
        rx = *(const float *)(row + 0x00u);
        rz = *(const float *)(row + 0x08u);
    } else {
        const uint8_t *ta = bsing + B84_OFF_TABLEA_POS + row_idx * B84_STRIDE_TABLEA;
        rx = *(const float *)(ta + 0x00u);
        rz = *(const float *)(ta + 0x08u);
    }
    return b84_min_dist_sq(rx, rz, ppos, n_players);
}

static inline int b84_can_beat_tail(const uint8_t *camp, const uint8_t *stage,
                                    int is_2p, int list_idx,
                                    float row_dist, int sort_off)
{
    int free_cnt = *(const int *)(stage + B84_OFF_Q_COUNT)
                 - (is_2p ? (int)gfx_unitcap_get_2p_reserve() : 0);
    const uint8_t *list_hdr;
    int list_cnt, list_lim, tail_key, est_key;
    const uint32_t *entries;

    if (free_cnt > 0)
        return 1;
    if ((uint32_t)list_idx >= 4u)
        return 0;

    list_hdr = camp + B84_OFF_CAMP_LISTS + (uint32_t)list_idx * 16u;
    list_cnt = *(const int *)(list_hdr + 8u);
    list_lim = *(const int *)(camp + B84_OFF_CAMP_LIMS + (uint32_t)list_idx * 4u);
    if (list_cnt < list_lim || list_cnt <= 0)
        return 1;

    entries = *(const uint32_t *const *)list_hdr;
    if (!sm5_is_valid_ptr(entries))
        return 0;

    tail_key = (int)(int16_t)(entries[list_cnt - 1] >> 16);
    if (tail_key == -32768)
        return 0;

    est_key = (int)row_dist + sort_off;
    return (est_key - 1700 <= tail_key);
}

void * __attribute__((used, noinline, force_align_arg_pointer))
b84_scan_impl(void *camp_ptr)
{
    uint8_t *camp = (uint8_t *)camp_ptr;
    uint8_t *stage, *bsing, *pbr, *srun;
    uint32_t n_players, i;
    int is_2p;
    float ppos[2][4];
    float scan_radius, scan_radius_sq;
    int spawned = 0;
    int attempts = 0;

    static void    *s_last_camp;
    static uint32_t s_scan_tick;
    static uint32_t s_fail_until[B84_NUM_ROWS];
    static uint32_t s_fast_officers, s_fast_skips;

    if (!sm5_is_valid_ptr(camp))
        return camp_ptr;

    stage = *(uint8_t **)g_va.unit.dat_stage_ctx_ptr;
    bsing = *(uint8_t **)g_va.unit.dat_bs_ptr;
    pbr   = *(uint8_t **)g_va.unit.dat_pbr_ptr;
    if (!sm5_is_valid_ptr(stage) || !sm5_is_valid_ptr(bsing) || !sm5_is_valid_ptr(pbr))
        return camp_ptr;

    n_players = *(const uint32_t *)(pbr + B84_OFF_PBR_CNT);
    if (n_players == 0u)
        return camp_ptr;
    if (n_players > 2u)
        n_players = 2u;

    for (i = 0u; i < n_players; i++)
        b84_call_getworldpos4(pbr + i * B84_STRIDE_PBR, ppos[i]);

    srun = *(uint8_t **)g_va.unit.dat_stage_rt_ptr;
    is_2p = (sm5_is_valid_ptr(srun) && (srun[0] & 1u) != 0u) ? 1 : 0;

    if (camp_ptr != s_last_camp) {
        memset(s_fail_until, 0, sizeof(s_fail_until));
        s_last_camp = camp_ptr;
        s_scan_tick = 0u;
    }
    s_scan_tick++;

    if (g_cfg_camp_word && g_cfg_camp_base > 0) {
        int32_t eff_base = (g_cfg_camp_base < B84_WORD_MAX) ? g_cfg_camp_base : B84_WORD_MAX;
        int16_t *p_word = (int16_t *)(camp + B84_OFF_CAMPWORD);
        if (*p_word != (int16_t)eff_base)
            *p_word = (int16_t)eff_base;
        scan_radius = (float)eff_base + 1500.0f;
    } else {
        scan_radius = (float)(*(const int16_t *)(camp + B84_OFF_CAMPWORD)) + 1500.0f;
    }
    if (scan_radius < 500.0f)
        scan_radius = 500.0f;
    scan_radius_sq = scan_radius * scan_radius;

    {
        uint32_t cap_n = gfx_unitcap_get_cap();
        int free_cnt = *(const int *)(stage + B84_OFF_Q_COUNT)
                     - (is_2p ? (int)gfx_unitcap_get_2p_reserve() : 0);
        int off_cap, spawn_cap, attempt_cap;

        if (g_cfg_off_cap > 0)
            off_cap = g_cfg_off_cap;
        else
            off_cap = (cap_n > 150u) ? 4 : 3;
        if (off_cap > 8) off_cap = 8;

        if (g_cfg_spawn_cap > 0) {
            spawn_cap = g_cfg_spawn_cap;
            if (spawn_cap > 32) spawn_cap = 32;
        } else if (cap_n <= 150u) {
            spawn_cap = 5;
        } else if (free_cnt > 0) {
            spawn_cap = (int)(cap_n / 48u);
            if (spawn_cap < 6) spawn_cap = 6;
            if (spawn_cap > 16) spawn_cap = 16;
        } else {
            spawn_cap = 6;
        }
        attempt_cap = spawn_cap * 4;
        if (attempt_cap < 20) attempt_cap = 20;

        /* PASS 1: Officer / Leader (bit 0) Fast-Track */
        {
            uint32_t best_r[8];
            int best_k[8];
            int best_l[8];
            int n_best = 0;
            uint32_t r;

            for (r = 0u; r < B84_NUM_ROWS; r++) {
                const uint8_t *row = stage + B84_OFF_ROWS + r * B84_STRIDE_ROW;
                uint32_t cmd_slot, f10, f14, v24;
                float dsq, dist;
                int list_idx, sort_off, est_key, pos, k;

                if (s_fail_until[r] > s_scan_tick)
                    continue;
                f10 = *(const uint32_t *)(row + 0x10u);
                f14 = *(const uint32_t *)(row + 0x14u);
                if ((f10 & 1u) == 0u || (f14 & 1u) != 0u)
                    continue;
                cmd_slot = *(const uint32_t *)(row + 0x44u);
                if (cmd_slot >= 80u)
                    continue;
                if ((row[0x50u] & 5u) != 0u)
                    continue;
                v24 = *(const uint32_t *)(row + 0x24u);
                if (v24 == 0u)
                    continue;

                dsq = b84_row_dist_sq(stage, bsing, r, cmd_slot, ppos, n_players);
                if (dsq > scan_radius_sq)
                    continue;

                dist = b84_sqrtf(dsq);
                list_idx = b84_call_row_getstate((int)r);
                sort_off = b84_call_sortoffset((int)r, 0);
                if (!b84_can_beat_tail(camp, stage, is_2p, list_idx, dist, sort_off))
                    continue;

                est_key = (int)dist + sort_off;
                pos = n_best;
                while (pos > 0 && est_key < best_k[pos - 1])
                    pos--;
                if (pos < off_cap) {
                    if (n_best < off_cap)
                        n_best++;
                    for (k = n_best - 1; k > pos; k--) {
                        best_r[k] = best_r[k - 1];
                        best_k[k] = best_k[k - 1];
                        best_l[k] = best_l[k - 1];
                    }
                    best_r[pos] = r;
                    best_k[pos] = est_key;
                    best_l[pos] = list_idx;
                }
            }

            for (i = 0u; i < (uint32_t)n_best && spawned < off_cap; i++) {
                uint32_t r_pick = best_r[i];
                uint8_t *row = stage + B84_OFF_ROWS + r_pick * B84_STRIDE_ROW;
                uint32_t before_f14 = *(const uint32_t *)(row + 0x14u);
                b84_call_spawn_entry(0, camp, (int)r_pick, 0, best_l[i]);
                attempts++;
                if ((*(const uint32_t *)(row + 0x14u) & 1u) != 0u &&
                    *(const uint32_t *)(row + 0x14u) != before_f14) {
                    spawned++;
                    s_fast_officers++;
                } else {
                    s_fail_until[r_pick] = s_scan_tick + 15u;
                }
            }
        }

        /* PASS 2: Fast Round-Robin Soldier Sweep */
        {
            uint32_t row_cur  = *(const uint32_t *)(camp + B84_OFF_CAMP_RCUR);
            uint32_t slot_cur = *(const uint32_t *)(camp + B84_OFF_CAMP_SCUR);
            uint32_t visited;

            if (row_cur >= B84_NUM_ROWS) {
                row_cur = 0u;
                slot_cur = 0u;
            }

            for (visited = 0u; visited < B84_NUM_ROWS && spawned < spawn_cap && attempts < attempt_cap; visited++) {
                uint8_t *row = stage + B84_OFF_ROWS + row_cur * B84_STRIDE_ROW;
                uint32_t cmd_slot = *(const uint32_t *)(row + 0x44u);
                uint32_t f10, f14, v24;

                if (cmd_slot < 80u && (row[0x50u] & 5u) == 0u) {
                    f10 = *(const uint32_t *)(row + 0x10u);
                    f14 = *(const uint32_t *)(row + 0x14u);
                    if (f10 != f14) {
                        float dsq = b84_row_dist_sq(stage, bsing, row_cur, cmd_slot,
                                                    ppos, n_players);
                        if (dsq <= scan_radius_sq) {
                            v24 = *(const uint32_t *)(row + 0x24u);
                            if (v24 > 32u)
                                v24 = 32u;
                            if (slot_cur < v24) {
                                float dist = b84_sqrtf(dsq);
                                int list_idx = b84_call_row_getstate((int)row_cur);
                                int sort_mook = b84_call_sortoffset((int)row_cur, 1);
                                int mook_ok = b84_can_beat_tail(camp, stage, is_2p,
                                                                list_idx, dist, sort_mook);
                                int has_bit0 = (slot_cur == 0u &&
                                                (f10 & 1u) != 0u && (f14 & 1u) == 0u &&
                                                s_fail_until[row_cur] <= s_scan_tick);
                                if (!mook_ok && !has_bit0) {
                                    s_fast_skips++;
                                } else {
                                    while (slot_cur < v24) {
                                        uint32_t mask = 1u << slot_cur;
                                        f10 = *(const uint32_t *)(row + 0x10u);
                                        f14 = *(const uint32_t *)(row + 0x14u);
                                        if ((f10 & mask) != 0u && (f14 & mask) == 0u) {
                                            if (slot_cur > 0u && !mook_ok) {
                                                s_fast_skips++;
                                                break;
                                            }
                                            b84_call_spawn_entry((int)slot_cur, camp,
                                                                 (int)row_cur, (int)slot_cur,
                                                                 list_idx);
                                            attempts++;
                                            if (*(const uint32_t *)(row + 0x14u) != f14) {
                                                spawned++;
                                                mook_ok = b84_can_beat_tail(camp, stage, is_2p,
                                                                            list_idx, dist,
                                                                            sort_mook);
                                            } else if (slot_cur == 0u) {
                                                s_fail_until[row_cur] = s_scan_tick + 15u;
                                            }
                                            if (spawned >= spawn_cap || attempts >= attempt_cap) {
                                                *(uint32_t *)(camp + B84_OFF_CAMP_SCUR) = slot_cur + 1u;
                                                *(uint32_t *)(camp + B84_OFF_CAMP_RCUR) = row_cur;
                                                return camp_ptr;
                                            }
                                        }
                                        slot_cur++;
                                    }
                                }
                            }
                        }
                    }
                }

                slot_cur = 0u;
                row_cur++;
                if (row_cur >= B84_NUM_ROWS)
                    row_cur = 0u;
            }

            *(uint32_t *)(camp + B84_OFF_CAMP_SCUR) = 0u;
            *(uint32_t *)(camp + B84_OFF_CAMP_RCUR) = row_cur;
        }
    }

    if (s_scan_tick == 1u || (s_scan_tick % 600u) == 0u) {
        SM5_LOGD("unit_vis", "B84 scan: tick=%u fast_off=%u fast_skip=%u radius=%.0f cap=%u",
                 s_scan_tick, s_fast_officers, s_fast_skips, scan_radius, gfx_unitcap_get_cap());
    }
    return camp_ptr;
}

/* ---- B84 atomic site installer -------------------------------------- */
typedef struct {
    uintptr_t   va;
    uint8_t     orig[8];
    uint8_t     pat[8];
    size_t      len;
    int         written;
    const char *tag;
} b84_site_t;

static b84_site_t g_b84_sites[8];
static int        g_b84_nsites = 0;

static void b84_restore_direct(uintptr_t va, const uint8_t *orig, size_t len)
{
    uint8_t *p = (uint8_t *)va;
    DWORD old = 0;
    if (VirtualProtect(p, len, PAGE_EXECUTE_READWRITE, &old)) {
        memcpy(p, orig, len);
        VirtualProtect(p, len, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, len);
    }
}

static int b84_add_site(uintptr_t va, const uint8_t *pat, size_t len, const char *tag)
{
    b84_site_t *s;
    if (g_b84_nsites >= (int)SM5_ARRAY_LEN(g_b84_sites) || len > 8u)
        return 0;
    s = &g_b84_sites[g_b84_nsites++];
    s->va      = va;
    s->len     = len;
    s->written = 0;
    s->tag     = tag;
    memcpy(s->orig, (const void *)va, len);
    memcpy(s->pat, pat, len);
    return 1;
}

static uint32_t g_b84_hook_mark = 0;

static void b84_undo_all(void)
{
    int i;
    for (i = g_b84_nsites - 1; i >= 0; --i) {
        if (g_b84_sites[i].written)
            b84_restore_direct(g_b84_sites[i].va, g_b84_sites[i].orig, g_b84_sites[i].len);
    }
    g_b84_nsites = 0;
    sm5_hook_rollback_regions(g_b84_hook_mark);
}

static int install_g12(void)
{
    static const uint8_t k_exp[6] = { 0x8B, 0x83, 0xBC, 0xA8, 0x0F, 0x00 };
    static const uint8_t k_pat[6] = { 0x31, 0xC0, 0x90, 0x90, 0x90, 0x90 };

    if (!g_cfg_no_density_fade) {
        SM5_LOGI("unit_vis", "G12 density-fade: OFF");
        return 1;
    }
    if (!g_va.unit.va_g12_density_load)
        return 0;
    if (!sm5_hook_patch_masked(g_va.unit.va_g12_density_load, k_exp, NULL,
                               k_pat, 6u, "unit.g12_density"))
        return 0;
    SM5_LOGI("unit_vis", "G12 density-fade armed @ 0x%08X", (unsigned)g_va.unit.va_g12_density_load);
    return 1;
}

static int install_b84(void)
{
    static const uint8_t k_gate_exp[8]    = { 0x0F,0x2F,0x05,0,0,0,0,0x0F };
    static const uint8_t k_gate_mask[8]   = { 0xFF,0xFF,0xFF,0,0,0,0,0xFF };
    static const uint8_t k_key_exp[7]     = { 0xE8,0,0,0,0,0x03,0xC7 };
    static const uint8_t k_key_mask[7]    = { 0xFF,0,0,0,0,0xFF,0xFF };
    static const uint8_t k_base_exp[6]    = { 0x81,0xC2,0x20,0x4E,0x00,0x00 };
    static const uint8_t k_retire_exp[5]  = { 0x83,0xEC,0x0C,0x53,0x8B };
    static const uint8_t k_offbias_exp[6] = { 0x81,0xEB,0xE8,0x03,0x00,0x00 };
    static const uint8_t k_scan_exp[5]    = { 0x55,0x8B,0xEC,0x83,0xE4 };

    uint8_t pat[8];
    uint8_t gate_new[4];
    uint32_t rel = 0;
    int word_val = B84_WORD_MAX;
    int i;

    if (!g_cfg_b84_enable) {
        SM5_LOGI("unit_vis", "B84 unit-far/camp32: OFF");
        return 1;
    }

    if (g_cfg_camp_base < 0) g_cfg_camp_base = 0;
    if (g_cfg_camp_base > 500000) g_cfg_camp_base = 500000;
    if (g_cfg_off_bias < 0) g_cfg_off_bias = 0;
    if (g_cfg_off_bias > 12000) g_cfg_off_bias = 12000;
    if (g_cfg_gate_dist < 100 || g_cfg_gate_dist > 500000) g_cfg_gate_dist = 14000;
    g_gate_value = (float)g_cfg_gate_dist;
    put32(gate_new, (uint32_t)(uintptr_t)&g_gate_value);

    if (g_cfg_camp_base > 0 && g_cfg_camp_base < B84_WORD_MAX)
        word_val = g_cfg_camp_base;

    if (!g_cfg_ufar && !g_cfg_camp)
        return 1;

    /* Populate engine callable pointers from g_va.unit.* */
    g_b84_fn_sortkey      = (void *)g_va.unit.fn_b84_sortkey;
    g_b84_fn_retireslot   = (void *)g_va.unit.fn_b84_retireslot;
    g_b84_fn_queuepush    = (void *)g_va.unit.fn_queue_push;
    g_b84_fn_getworldpos4 = (void *)g_va.unit.fn_b84_getworldpos4;
    g_b84_fn_row_getstate = (void *)g_va.unit.fn_b84_row_getstate;
    g_b84_fn_sortoffset   = (void *)g_va.unit.fn_b84_sortoffset;
    g_b84_fn_spawn_entry  = (void *)g_va.unit.fn_b84_spawn_entry;

    /* Pre-flight verify all requested sites */
    if (g_cfg_ufar) {
        if (!g_va.unit.va_b84_gate_a || !g_va.unit.va_b84_gate_b || !g_va.unit.dat_f10000)
            return 0;
        if (!sm5_hook_verify_masked(g_va.unit.va_b84_gate_a, k_gate_exp, k_gate_mask, 8u) ||
            !sm5_hook_verify_masked(g_va.unit.va_b84_gate_b, k_gate_exp, k_gate_mask, 8u) ||
            !sm5_hook_verify_abs32_operand(g_va.unit.va_b84_gate_a, B84_GATE_DISP, g_va.unit.dat_f10000) ||
            !sm5_hook_verify_abs32_operand(g_va.unit.va_b84_gate_b, B84_GATE_DISP, g_va.unit.dat_f10000)) {
            SM5_LOGW("unit_vis", "B84 gate signature mismatch");
            return 0;
        }
    }

    if (g_cfg_camp) {
        if (!g_va.unit.va_b84_keyprobe || !g_va.unit.va_b84_retire ||
            !g_va.unit.dat_stage_ctx_ptr || !g_va.unit.dat_pbr_ptr ||
            !g_va.unit.dat_bs_ptr || !g_va.unit.dat_actmgr_ptr ||
            !g_va.unit.dat_ifacemgr_ptr || !g_va.unit.dat_stage_rt_ptr ||
            !g_b84_fn_sortkey || !g_b84_fn_retireslot || !g_b84_fn_queuepush ||
            !g_b84_fn_getworldpos4 || !g_b84_fn_row_getstate ||
            !g_b84_fn_sortoffset || !g_b84_fn_spawn_entry)
            return 0;

        if (!sm5_hook_verify_masked(g_va.unit.va_b84_keyprobe, k_key_exp, k_key_mask, 7u) ||
            !sm5_hook_verify_masked(g_va.unit.va_b84_retire, k_retire_exp, NULL, 5u)) {
            SM5_LOGW("unit_vis", "B84 camp keyprobe/retire signature mismatch");
            return 0;
        }
        if (g_cfg_camp_word && (!g_va.unit.va_b84_baseimm ||
            !sm5_hook_verify_masked(g_va.unit.va_b84_baseimm, k_base_exp, NULL, 6u))) {
            SM5_LOGW("unit_vis", "B84 camp baseimm signature mismatch");
            return 0;
        }
        if (g_cfg_off_bias > 0 && (!g_va.unit.va_b84_offbias ||
            !sm5_hook_verify_masked(g_va.unit.va_b84_offbias, k_offbias_exp, NULL, 6u))) {
            SM5_LOGW("unit_vis", "B84 camp offbias signature mismatch");
            return 0;
        }
        if (g_cfg_scan && (!g_va.unit.va_b84_scan ||
            !sm5_hook_verify_masked(g_va.unit.va_b84_scan, k_scan_exp, NULL, 5u))) {
            SM5_LOGW("unit_vis", "B84 camp scan signature mismatch");
            return 0;
        }
    }

    g_b84_nsites = 0;

    if (g_cfg_ufar) {
        if (!b84_add_site(g_va.unit.va_b84_gate_a + B84_GATE_DISP, gate_new, 4u, "unit.b84_gate_a") ||
            !b84_add_site(g_va.unit.va_b84_gate_b + B84_GATE_DISP, gate_new, 4u, "unit.b84_gate_b"))
            return 0;
    }

    if (g_cfg_camp) {
        memcpy(&rel, (const void *)(g_va.unit.va_b84_keyprobe + 1u), 4u);
        g_b84_ftol2 = (void *)(g_va.unit.va_b84_keyprobe + 5u + (uintptr_t)rel);

        pat[0] = 0xE8u;
        rel = (uint32_t)((uintptr_t)b84_sortkey_probe - (g_va.unit.va_b84_keyprobe + 5u));
        put32(pat + 1, rel);
        pat[5] = 0x90u; pat[6] = 0x90u;
        if (!b84_add_site(g_va.unit.va_b84_keyprobe, pat, 7u, "unit.b84_keyprobe"))
            return 0;

        if (g_cfg_camp_word) {
            pat[0] = 0xBAu;
            put32(pat + 1, (uint32_t)word_val);
            pat[5] = 0x90u;
            if (!b84_add_site(g_va.unit.va_b84_baseimm, pat, 6u, "unit.b84_baseimm"))
                return 0;
        }

        pat[0] = 0xE9u;
        rel = (uint32_t)((uintptr_t)b84_retire_hook - (g_va.unit.va_b84_retire + 5u));
        put32(pat + 1, rel);
        if (!b84_add_site(g_va.unit.va_b84_retire, pat, 5u, "unit.b84_retire"))
            return 0;

        if (g_cfg_off_bias > 0) {
            pat[0] = 0x81u; pat[1] = 0xEBu;
            put32(pat + 2, (uint32_t)g_cfg_off_bias);
            if (!b84_add_site(g_va.unit.va_b84_offbias, pat, 6u, "unit.b84_offbias"))
                return 0;
        }

        if (g_cfg_scan) {
            pat[0] = 0xE9u;
            rel = (uint32_t)((uintptr_t)b84_scan_hook - (g_va.unit.va_b84_scan + 5u));
            put32(pat + 1, rel);
            if (!b84_add_site(g_va.unit.va_b84_scan, pat, 5u, "unit.b84_scan"))
                return 0;
        }
    }

    g_b84_hook_mark = sm5_hook_region_mark();
    for (i = 0; i < g_b84_nsites; ++i) {
        if (!sm5_hook_write_bytes(g_b84_sites[i].va, g_b84_sites[i].pat,
                                  g_b84_sites[i].len, g_b84_sites[i].tag,
                                  SM5_HOOK_FLAG_NONE)) {
            SM5_LOGE("unit_vis", "B84 install failed at %s - rolling back", g_b84_sites[i].tag);
            b84_undo_all();
            return 0;
        }
        g_b84_sites[i].written = 1;
    }

    SM5_LOGI("unit_vis", "B84 installed: %d site(s) ufar=%d(%d) camp32=%d(base=%d word=%d) offbias=%d scan=%d",
             g_b84_nsites, g_cfg_ufar, g_cfg_gate_dist,
             g_cfg_camp, g_cfg_camp_base, word_val, g_cfg_off_bias, g_cfg_scan);
    return 1;
}

void gfx_unit_vis_register_params(void)
{
    sm5_param_register_list(k_unit_vis_params, SM5_ARRAY_LEN(k_unit_vis_params));
}

int gfx_unit_vis_install(void)
{
    int ok_g12 = install_g12();
    int ok_b84 = install_b84();
    return (ok_g12 || ok_b84);
}
