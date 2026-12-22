/* ============================================================================
 * sm5_hook.c - Single-Arena Trampoline Allocator, Masked Patcher & Conflict Guard
 * ============================================================================ */
#include "sm5_hook.h"
#include "sm5_log.h"
#include "sm5_exe_detect.h"
#include <stdio.h>
#include <string.h>

#define SM5_ARENA_CAPACITY    (64u * 1024u)
#define SM5_MAX_HOOK_RECORDS  4096u
#define SM5_MAX_TRAMP_RECORDS 512u

typedef struct sm5_hook_rec_s {
    uintptr_t   va;
    uint32_t    len;
    const char *tag;
} sm5_hook_rec_t;

typedef struct sm5_tramp_rec_s {
    uintptr_t   tramp_va;
    uint32_t    tramp_len;
    uintptr_t   orig_va;
    const char *tag;
} sm5_tramp_rec_t;

static CRITICAL_SECTION g_hook_cs;
static int              g_hook_inited = 0;
static uint8_t         *g_arena_base  = NULL;
static size_t           g_arena_used  = 0;
static sm5_hook_rec_t   g_recs[SM5_MAX_HOOK_RECORDS];
static volatile uint32_t g_rec_count  = 0;
static sm5_tramp_rec_t  g_tramps[SM5_MAX_TRAMP_RECORDS];
static volatile uint32_t g_tramp_count = 0;

static void record_trampoline(uintptr_t tramp_va, uint32_t tramp_len,
                              uintptr_t orig_va, const char *tag)
{
    uint32_t idx;
    if (!g_hook_inited)
        return;
    EnterCriticalSection(&g_hook_cs);
    idx = g_tramp_count;
    if (idx < SM5_MAX_TRAMP_RECORDS) {
        g_tramps[idx].tramp_va  = tramp_va;
        g_tramps[idx].tramp_len = tramp_len;
        g_tramps[idx].orig_va   = orig_va;
        g_tramps[idx].tag       = tag ? tag : "?";
        __asm__ __volatile__("" ::: "memory");
        g_tramp_count = idx + 1u;
    }
    LeaveCriticalSection(&g_hook_cs);
}

int sm5_hook_init(void)
{
    if (g_hook_inited)
        return 1;
    InitializeCriticalSection(&g_hook_cs);
    g_arena_base = (uint8_t *)VirtualAlloc(NULL, SM5_ARENA_CAPACITY,
                                           MEM_COMMIT | MEM_RESERVE,
                                           PAGE_EXECUTE_READWRITE);
    if (!g_arena_base) {
        SM5_LOGE("hook", "VirtualAlloc(%u) failed err=%lu",
                 SM5_ARENA_CAPACITY, (unsigned long)GetLastError());
        return 0;
    }
    memset(g_arena_base, 0xCC, SM5_ARENA_CAPACITY);
    g_arena_used  = 0;
    g_rec_count   = 0;
    g_hook_inited = 1;
    SM5_LOGD("hook", "Trampoline arena ready at %p (%u KiB)",
             (void *)g_arena_base, SM5_ARENA_CAPACITY / 1024u);
    return 1;
}

uint8_t *sm5_hook_arena_alloc(size_t size)
{
    uint8_t *ptr = NULL;
    size_t aligned;

    if (!g_hook_inited && !sm5_hook_init())
        return NULL;
    if (size == 0)
        return NULL;

    aligned = (size + 15u) & ~(size_t)15u;
    EnterCriticalSection(&g_hook_cs);
    if (g_arena_used + aligned <= SM5_ARENA_CAPACITY) {
        ptr = g_arena_base + g_arena_used;
        g_arena_used += aligned;
    }
    LeaveCriticalSection(&g_hook_cs);

    if (!ptr)
        SM5_LOGE("hook", "Trampoline arena exhausted (need %u, used %u/%u)",
                 (unsigned)aligned, (unsigned)g_arena_used, SM5_ARENA_CAPACITY);
    return ptr;
}

int sm5_hook_verify_masked(uintptr_t va, const uint8_t *expect,
                           const uint8_t *mask, size_t len)
{
    const uint8_t *p = (const uint8_t *)va;
    size_t i;

    if (!sm5_is_user_ptr(va) || !expect || len == 0)
        return 0;

    if (!mask)
        return memcmp(p, expect, len) == 0;

    for (i = 0; i < len; i++) {
        if ((p[i] & mask[i]) != (expect[i] & mask[i]))
            return 0;
    }
    return 1;
}

int sm5_hook_verify_rel32_target(uintptr_t va, uint8_t opcode, uintptr_t expected_target)
{
    const uint8_t *p = (const uint8_t *)va;
    int32_t rel;
    uintptr_t actual;

    if (!sm5_is_user_ptr(va) || p[0] != opcode)
        return 0;
    memcpy(&rel, p + 1, 4);
    actual = va + 5u + (uintptr_t)(intptr_t)rel;
    if (expected_target != 0 && actual != expected_target)
        return 0;
    return 1;
}

int sm5_hook_verify_abs32_operand(uintptr_t va, size_t op_off, uintptr_t expected_target)
{
    uint32_t val;
    if (!sm5_is_user_ptr(va))
        return 0;
    memcpy(&val, (const uint8_t *)va + op_off, 4);
    return (uintptr_t)val == expected_target;
}

int sm5_hook_verify_iat_slot(uintptr_t va, size_t op_off,
                             uintptr_t expected_iat_slot, const char *tag)
{
    uint32_t iat_slot = 0u;
    uintptr_t op_va;
    const sm5_exe_info_t *exe;

    if (!sm5_is_user_ptr(va))
        return 0;
    op_va = va + op_off;
    if (op_va < va || !sm5_is_user_ptr(op_va))
        return 0;
    if (expected_iat_slot == 0u)
        return 1;

    memcpy(&iat_slot, (const uint8_t *)op_va, 4);
    if ((uintptr_t)iat_slot == expected_iat_slot)
        return 1;

    /* SafeDisc M4 permanently shuffles USER32/GDI32/SHELL32/ole32 IAT slot
     * indices within the host EXE's original IAT table in .rdata. When running
     * on a detected packed shell, accept any 4-byte-aligned slot fully inside
     * that profile-verified IAT range. */
    exe = sm5_exe_get_info();
    if (exe && exe->is_packed_shell &&
        exe->iat_range_start != 0u &&
        exe->iat_range_end > exe->iat_range_start &&
        (exe->iat_range_end - exe->iat_range_start) >= 4u &&
        ((uintptr_t)iat_slot & 3u) == 0u &&
        (uintptr_t)iat_slot >= exe->iat_range_start &&
        (uintptr_t)iat_slot <= exe->iat_range_end - 4u) {
        SM5_LOGD("hook", "[%s] packed-shell IAT at 0x%08X uses scrambled slot 0x%08X (unpacked=0x%08X)",
                 tag ? tag : "?", (unsigned)va, (unsigned)iat_slot,
                 (unsigned)expected_iat_slot);
        return 1;
    }

    SM5_LOGE("hook", "[%s] IAT ref at 0x%08X targets slot 0x%08X, expected 0x%08X",
             tag ? tag : "?", (unsigned)va, (unsigned)iat_slot,
             (unsigned)expected_iat_slot);
    return 0;
}

static int check_and_register_region_locked(uintptr_t va, uint32_t len,
                                            const char *tag, uint32_t flags)
{
    uint32_t i;
    uintptr_t end = va + len;

    if (!(flags & SM5_HOOK_ALLOW_OVERLAP)) {
        for (i = 0; i < g_rec_count; i++) {
            uintptr_t r_start = g_recs[i].va;
            uintptr_t r_end   = r_start + g_recs[i].len;
            if (va < r_end && end > r_start) {
                SM5_LOGE("hook", "OVERLAP REJECTED: [%s] 0x%08X+%u overlaps [%s] 0x%08X+%u",
                         tag ? tag : "?", (unsigned)va, len,
                         g_recs[i].tag ? g_recs[i].tag : "?",
                         (unsigned)r_start, g_recs[i].len);
                return 0;
            }
        }
    } else {
        for (i = 0; i < g_rec_count; i++) {
            if (g_recs[i].va == va && g_recs[i].len == len)
                return 1;
        }
    }

    if (g_rec_count < SM5_MAX_HOOK_RECORDS) {
        uint32_t idx = g_rec_count;
        g_recs[idx].va  = va;
        g_recs[idx].len = len;
        g_recs[idx].tag = tag ? tag : "?";
        __asm__ __volatile__("" ::: "memory");
        g_rec_count = idx + 1u;
    }
    return 1;
}

int sm5_hook_write_bytes(uintptr_t va, const void *data, size_t len,
                         const char *tag, uint32_t flags)
{
    DWORD old_prot = 0, tmp_prot = 0;
    int ok = 0;

    uint32_t prev_count;

    if (!g_hook_inited && !sm5_hook_init())
        return 0;
    if (!sm5_is_user_ptr(va) || !data || len == 0)
        return 0;

    EnterCriticalSection(&g_hook_cs);
    prev_count = g_rec_count;
    if (!check_and_register_region_locked(va, (uint32_t)len, tag, flags)) {
        LeaveCriticalSection(&g_hook_cs);
        return 0;
    }
    if (VirtualProtect((LPVOID)va, len, PAGE_EXECUTE_READWRITE, &old_prot)) {
        memcpy((void *)va, data, len);
        FlushInstructionCache(GetCurrentProcess(), (LPCVOID)va, len);
        VirtualProtect((LPVOID)va, len, old_prot, &tmp_prot);
        ok = 1;
    } else {
        g_rec_count = prev_count;
        SM5_LOGE("hook", "[%s] VirtualProtect(0x%08X, %u) failed err=%lu",
                 tag ? tag : "?", (unsigned)va, (unsigned)len, (unsigned long)GetLastError());
    }
    LeaveCriticalSection(&g_hook_cs);
    return ok;
}

int sm5_hook_patch_masked(uintptr_t va, const uint8_t *expect, const uint8_t *mask,
                          const uint8_t *patch, size_t len, const char *tag)
{
    if (expect && !sm5_hook_verify_masked(va, expect, mask, len)) {
        SM5_LOGE("hook", "[%s] masked verify failed at 0x%08X (len=%u)",
                 tag ? tag : "?", (unsigned)va, (unsigned)len);
        return 0;
    }
    return sm5_hook_write_bytes(va, patch, len, tag, SM5_HOOK_FLAG_NONE);
}

int sm5_hook_patch_rel_call(uintptr_t call_va, void *target_fn,
                            uintptr_t expected_orig_target,
                            uintptr_t *out_orig_target, const char *tag)
{
    const uint8_t *p = (const uint8_t *)call_va;
    int32_t old_rel, new_rel;
    uintptr_t orig_target;
    uint8_t patch[5];

    if (!sm5_is_user_ptr(call_va) || !target_fn)
        return 0;
    if (p[0] != 0xE8u) {
        SM5_LOGE("hook", "[%s] expected E8 call at 0x%08X, got 0x%02X",
                 tag ? tag : "?", (unsigned)call_va, p[0]);
        return 0;
    }
    memcpy(&old_rel, p + 1, 4);
    orig_target = call_va + 5u + (uintptr_t)(intptr_t)old_rel;
    if (expected_orig_target != 0 && orig_target != expected_orig_target) {
        SM5_LOGE("hook", "[%s] call at 0x%08X targets 0x%08X, expected 0x%08X",
                 tag ? tag : "?", (unsigned)call_va, (unsigned)orig_target,
                 (unsigned)expected_orig_target);
        return 0;
    }
    if (out_orig_target)
        *out_orig_target = orig_target;

    patch[0] = 0xE8u;
    new_rel  = (int32_t)((intptr_t)target_fn - (intptr_t)(call_va + 5u));
    memcpy(patch + 1, &new_rel, 4);
    return sm5_hook_write_bytes(call_va, patch, 5u, tag, SM5_HOOK_FLAG_NONE);
}

int sm5_hook_patch_iat_call6(uintptr_t call_va, void *target_fn,
                             uintptr_t expected_iat_slot, const char *tag)
{
    const uint8_t *p = (const uint8_t *)call_va;
    int32_t rel;
    uint8_t patch[6];

    if (!sm5_is_user_ptr(call_va) || !target_fn)
        return 0;
    if (p[0] != 0xFFu || p[1] != 0x15u) {
        SM5_LOGE("hook", "[%s] expected FF 15 call at 0x%08X, got %02X %02X",
                 tag ? tag : "?", (unsigned)call_va, p[0], p[1]);
        return 0;
    }
    if (!sm5_hook_verify_iat_slot(call_va, 2u, expected_iat_slot, tag))
        return 0;

    patch[0] = 0xE8u;
    rel      = (int32_t)((intptr_t)target_fn - (intptr_t)(call_va + 5u));
    memcpy(patch + 1, &rel, 4);
    patch[5] = 0x90u;
    return sm5_hook_write_bytes(call_va, patch, 6u, tag, SM5_HOOK_FLAG_NONE);
}

int sm5_hook_install_lookup6(uintptr_t va, const uint8_t *expect,
                             void *target_fn, uintptr_t resume_va,
                             const char *tag)
{
    uint8_t *stub;
    uint8_t  patch[6];
    int32_t  rel;

    if (!sm5_is_user_ptr(va) || !target_fn || !sm5_is_user_ptr(resume_va))
        return 0;
    if (expect && !sm5_hook_verify_masked(va, expect, NULL, 6u)) {
        SM5_LOGE("hook", "[%s] lookup6 verify failed at 0x%08X",
                 tag ? tag : "?", (unsigned)va);
        return 0;
    }

    stub = sm5_hook_arena_alloc(10u);
    if (!stub)
        return 0;

    stub[0] = 0xE8u;
    rel     = (int32_t)((intptr_t)target_fn - (intptr_t)(stub + 5u));
    memcpy(stub + 1, &rel, 4);
    stub[5] = 0xE9u;
    rel     = (int32_t)((intptr_t)resume_va - (intptr_t)(stub + 10u));
    memcpy(stub + 6, &rel, 4);
    FlushInstructionCache(GetCurrentProcess(), stub, 10u);

    patch[0] = 0xE9u;
    rel      = (int32_t)((intptr_t)stub - (intptr_t)(va + 5u));
    memcpy(patch + 1, &rel, 4);
    patch[5] = 0x90u;
    if (!sm5_hook_write_bytes(va, patch, 6u, tag, SM5_HOOK_FLAG_NONE))
        return 0;
    record_trampoline((uintptr_t)stub, 10u, va, tag);
    return 1;
}

int sm5_hook_install_replace(uintptr_t va, const uint8_t *expect, const uint8_t *mask,
                             size_t verify_len, void *replace_fn, const char *tag)
{
    uint8_t patch[5];
    int32_t rel;

    if (!sm5_is_user_ptr(va) || !replace_fn)
        return 0;
    if (expect && verify_len > 0 && !sm5_hook_verify_masked(va, expect, mask, verify_len)) {
        SM5_LOGE("hook", "[%s] replace verify failed at 0x%08X", tag ? tag : "?", (unsigned)va);
        return 0;
    }
    patch[0] = 0xE9u;
    rel      = (int32_t)((intptr_t)replace_fn - (intptr_t)(va + 5u));
    memcpy(patch + 1, &rel, 4);
    return sm5_hook_write_bytes(va, patch, 5u, tag, SM5_HOOK_FLAG_NONE);
}

/* Fix up rel32 branch/call operands inside copied prologue bytes when moving
 * them from `src_va` to `tramp`. Walks common prologue instructions so both
 * offset-0 and post-push E8/E9/0F 8x instructions (e.g. `push ecx; push esi;
 * push edi; call rel32`) are relocated safely without mis-parsing immediates. */
static void relocate_tramp_rel32(uintptr_t src_va, uint8_t *tramp, size_t stolen_len)
{
    size_t off = 0u;
    while (off < stolen_len) {
        uint8_t op = tramp[off];
        if ((op >= 0x50u && op <= 0x5Fu) || op == 0x90u) {
            off += 1u;
        } else if (op == 0x6Au && off + 2u <= stolen_len) {
            off += 2u;
        } else if (op == 0x68u && off + 5u <= stolen_len) {
            off += 5u;
        } else if (op == 0x64u && off + 6u <= stolen_len && tramp[off + 1u] == 0xA1u) {
            off += 6u; /* mov eax, fs:[imm32] (common MSVC SEH prologue) */
        } else if ((op == 0x8Bu && off + 2u <= stolen_len && tramp[off + 1u] == 0xECu) ||
                   (op == 0x89u && off + 2u <= stolen_len && tramp[off + 1u] == 0xE5u)) {
            off += 2u;
        } else if (op == 0x83u && off + 3u <= stolen_len &&
                   (tramp[off + 1u] == 0xECu || tramp[off + 1u] == 0xE4u)) {
            off += 3u;
        } else if (op == 0x81u && off + 6u <= stolen_len && tramp[off + 1u] == 0xECu) {
            off += 6u;
        } else if ((op == 0xE8u || op == 0xE9u) && off + 5u <= stolen_len) {
            int32_t old_rel;
            uintptr_t target, new_rel;
            memcpy(&old_rel, tramp + off + 1u, 4);
            target = src_va + off + 5u + (uintptr_t)(intptr_t)old_rel;
            if (!(op == 0xE8u && old_rel == 0) &&
                !(target >= src_va && target < src_va + stolen_len)) {
                new_rel = target - (uintptr_t)(tramp + off + 5u);
                memcpy(tramp + off + 1u, &new_rel, 4);
            }
            off += 5u;
        } else if (op == 0x0Fu && off + 6u <= stolen_len && (tramp[off + 1u] & 0xF0u) == 0x80u) {
            int32_t old_rel;
            uintptr_t target, new_rel;
            memcpy(&old_rel, tramp + off + 2u, 4);
            target = src_va + off + 6u + (uintptr_t)(intptr_t)old_rel;
            if (!(target >= src_va && target < src_va + stolen_len)) {
                new_rel = target - (uintptr_t)(tramp + off + 6u);
                memcpy(tramp + off + 2u, &new_rel, 4);
            }
            off += 6u;
        } else {
            break;
        }
    }
}

int sm5_hook_install_detour(uintptr_t va, const uint8_t *expect, const uint8_t *mask,
                            size_t stolen_len, void *detour_fn,
                            void **out_trampoline, const char *tag)
{
    uint8_t *tramp;
    uint8_t  patch[32];
    int32_t  rel_back, rel_detour;
    size_t   i;

    if (!sm5_is_user_ptr(va) || !detour_fn || stolen_len < 5u || stolen_len > sizeof(patch))
        return 0;
    if (expect && !sm5_hook_verify_masked(va, expect, mask, stolen_len)) {
        SM5_LOGE("hook", "[%s] detour verify failed at 0x%08X (len=%u)",
                 tag ? tag : "?", (unsigned)va, (unsigned)stolen_len);
        return 0;
    }

    tramp = sm5_hook_arena_alloc(stolen_len + 5u);
    if (!tramp)
        return 0;

    memcpy(tramp, (const void *)va, stolen_len);
    relocate_tramp_rel32(va, tramp, stolen_len);

    tramp[stolen_len] = 0xE9u;
    rel_back = (int32_t)((intptr_t)(va + stolen_len) - (intptr_t)(tramp + stolen_len + 5u));
    memcpy(tramp + stolen_len + 1u, &rel_back, 4);
    FlushInstructionCache(GetCurrentProcess(), tramp, stolen_len + 5u);

    patch[0]   = 0xE9u;
    rel_detour = (int32_t)((intptr_t)detour_fn - (intptr_t)(va + 5u));
    memcpy(patch + 1, &rel_detour, 4);
    for (i = 5u; i < stolen_len; i++)
        patch[i] = 0x90u;

    /* Publish trampoline BEFORE patching the live jump so concurrent threads
     * entering detour_fn can never jump through an uninitialized NULL pointer. */
    if (out_trampoline) {
        *out_trampoline = (void *)tramp;
        __asm__ __volatile__("" ::: "memory");
    }

    if (!sm5_hook_write_bytes(va, patch, stolen_len, tag, SM5_HOOK_FLAG_NONE)) {
        if (out_trampoline)
            *out_trampoline = NULL;
        return 0;
    }

    record_trampoline((uintptr_t)tramp, (uint32_t)(stolen_len + 5u), va, tag);
    return 1;
}

int sm5_hook_install_inline_call(uintptr_t va, const uint8_t *expect, const uint8_t *mask,
                                 size_t patch_len, void *callee_fn, const char *tag)
{
    uint8_t patch[128];
    int32_t rel;
    size_t  i;

    if (!sm5_is_user_ptr(va) || !callee_fn || patch_len < 5u || patch_len > sizeof(patch))
        return 0;
    if (expect && !sm5_hook_verify_masked(va, expect, mask, patch_len)) {
        SM5_LOGE("hook", "[%s] inline_call verify failed at 0x%08X (len=%u)",
                 tag ? tag : "?", (unsigned)va, (unsigned)patch_len);
        return 0;
    }

    patch[0] = 0xE8u;
    rel      = (int32_t)((intptr_t)callee_fn - (intptr_t)(va + 5u));
    memcpy(patch + 1, &rel, 4);
    for (i = 5u; i < patch_len; i++)
        patch[i] = 0x90u;

    return sm5_hook_write_bytes(va, patch, patch_len, tag, SM5_HOOK_FLAG_NONE);
}

uint32_t sm5_hook_count(void)
{
    return g_rec_count;
}

uint32_t sm5_hook_region_mark(void)
{
    uint32_t mark;
    if (!g_hook_inited)
        return 0;
    EnterCriticalSection(&g_hook_cs);
    mark = g_rec_count;
    LeaveCriticalSection(&g_hook_cs);
    return mark;
}

void sm5_hook_rollback_regions(uint32_t mark)
{
    if (!g_hook_inited)
        return;
    EnterCriticalSection(&g_hook_cs);
    if (mark < g_rec_count)
        g_rec_count = mark;
    LeaveCriticalSection(&g_hook_cs);
}

size_t sm5_hook_arena_used(void)
{
    return g_arena_used;
}

void sm5_hook_log_summary(void)
{
    SM5_LOGI("hook", "Installed %u patch/hook regions (arena used: %u / %u bytes)",
             g_rec_count, (unsigned)g_arena_used, SM5_ARENA_CAPACITY);
}

int sm5_hook_is_in_arena(uintptr_t addr)
{
    uintptr_t base = (uintptr_t)g_arena_base;
    size_t used = g_arena_used;
    if (!base || used == 0)
        return 0;
    return (addr >= base && addr < base + used) ? 1 : 0;
}

int sm5_hook_describe_addr(uintptr_t addr, char *out_buf, size_t out_cap)
{
    uintptr_t base = (uintptr_t)g_arena_base;
    size_t used = g_arena_used;
    uint32_t i, n;

    if (!out_buf || out_cap == 0)
        return 0;
    out_buf[0] = '\0';

    /* 1. Check trampoline arena (lock-free snapshot) */
    if (base && used > 0 && addr >= base && addr < base + used) {
        n = g_tramp_count;
        if (n > SM5_MAX_TRAMP_RECORDS) n = SM5_MAX_TRAMP_RECORDS;
        for (i = 0; i < n; i++) {
            uintptr_t t0 = g_tramps[i].tramp_va;
            uintptr_t t1 = t0 + g_tramps[i].tramp_len;
            if (addr >= t0 && addr < t1) {
                _snprintf(out_buf, out_cap, "tramp[%s @ 0x%08X]+0x%X",
                          g_tramps[i].tag ? g_tramps[i].tag : "?",
                          (unsigned)g_tramps[i].orig_va,
                          (unsigned)(addr - t0));
                out_buf[out_cap - 1] = '\0';
                return 1;
            }
        }
        _snprintf(out_buf, out_cap, "hook_arena+0x%X", (unsigned)(addr - base));
        out_buf[out_cap - 1] = '\0';
        return 1;
    }

    /* 2. Check patched game code regions (exact range [r0, r1)) */
    n = g_rec_count;
    if (n > SM5_MAX_HOOK_RECORDS) n = SM5_MAX_HOOK_RECORDS;
    for (i = 0; i < n; i++) {
        uintptr_t r0 = g_recs[i].va;
        uintptr_t r1 = r0 + g_recs[i].len;
        if (addr >= r0 && addr < r1) {
            _snprintf(out_buf, out_cap, "hook[%s @ 0x%08X+%u]",
                      g_recs[i].tag ? g_recs[i].tag : "?",
                      (unsigned)r0, (unsigned)g_recs[i].len);
            out_buf[out_cap - 1] = '\0';
            return 1;
        }
    }
    return 0;
}
