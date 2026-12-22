/* ============================================================================
 * sm5_hook.h - Unified Trampoline Arena, Masked Verification & Overlap Guard
 * ============================================================================ */
#ifndef SM5_HOOK_H
#define SM5_HOOK_H

#include "sm5_core.h"

#define SM5_HOOK_FLAG_NONE        0u
#define SM5_HOOK_ALLOW_OVERLAP    (1u << 0) /* Explicit chained site only */

/* Initializes the single 64 KiB executable trampoline arena & conflict table. */
int sm5_hook_init(void);

/* Allocates 16-byte aligned executable memory inside the shared arena
 * (for trampolines and boot-time emitted multi-EXE stubs). */
uint8_t *sm5_hook_arena_alloc(size_t size);

/* Read-only masked byte verification:
 *   mask == NULL -> exact match on all `len` bytes.
 *   mask != NULL -> for each i, checks (mem[i] & mask[i]) == (expect[i] & mask[i]). */
int sm5_hook_verify_masked(uintptr_t va, const uint8_t *expect,
                           const uint8_t *mask, size_t len);

/* Verifies a 5-byte E8/E9 relative instruction at `va` resolves to `expected_target`
 * (when expected_target != 0). */
int sm5_hook_verify_rel32_target(uintptr_t va, uint8_t opcode, uintptr_t expected_target);

/* Verifies a 4-byte absolute address operand at `va + op_off` equals `expected_target`. */
int sm5_hook_verify_abs32_operand(uintptr_t va, size_t op_off, uintptr_t expected_target);

/* Verifies a 4-byte IAT slot operand at `va + op_off`.
 * If `expected_iat_slot == 0`, skips slot verification and returns 1.
 * On unpacked EXEs requires exact equality with `expected_iat_slot`.
 * On packed shells (e.g. SafeDisc M4), also accepts any 4-byte-aligned slot
 * fully inside the profile's verified game IAT range [iat_range_start, iat_range_end). */
int sm5_hook_verify_iat_slot(uintptr_t va, size_t op_off,
                             uintptr_t expected_iat_slot, const char *tag);

/* Low-level write with VirtualProtect + FlushInstructionCache + overlap guard. */
int sm5_hook_write_bytes(uintptr_t va, const void *data, size_t len,
                         const char *tag, uint32_t flags);

/* Verify (masked) then write `patch[0..len]` to `va`. */
int sm5_hook_patch_masked(uintptr_t va, const uint8_t *expect, const uint8_t *mask,
                          const uint8_t *patch, size_t len, const char *tag);

/* Patches a 5-byte E8 rel32 call at `call_va` to jump to `target_fn`.
 * If `expected_orig_target != 0`, verifies the call currently targets it.
 * Writes the previous call target into `*out_orig_target` (if non-NULL). */
int sm5_hook_patch_rel_call(uintptr_t call_va, void *target_fn,
                            uintptr_t expected_orig_target,
                            uintptr_t *out_orig_target, const char *tag);

/* Patches a 6-byte indirect IAT call (`FF 15 <iat32>`) at `call_va` to
 * `E8 <rel32> 90` targeting `target_fn`. If `expected_iat_slot != 0`,
 * verifies the 4-byte IAT slot operand matches it. */
int sm5_hook_patch_iat_call6(uintptr_t call_va, void *target_fn,
                             uintptr_t expected_iat_slot, const char *tag);

/* Replaces a 6-byte instruction sequence at `va` (verified against `expect`)
 * with `E9 <rel32> 90` to a 10-byte arena stub: `call target_fn; jmp resume_va`. */
int sm5_hook_install_lookup6(uintptr_t va, const uint8_t *expect,
                             void *target_fn, uintptr_t resume_va,
                             const char *tag);

/* Whole-function takeover: writes 5-byte E9 rel32 (no trampoline created). */
int sm5_hook_install_replace(uintptr_t va, const uint8_t *expect, const uint8_t *mask,
                             size_t verify_len, void *replace_fn, const char *tag);

/* Installs a 5-byte E9 detour at `va` (stolen_len >= 5), copying `stolen_len`
 * bytes into the shared arena with automatic rel32 fixup for E8 / E9 / 0F 8x
 * instructions, followed by a jump back to `va + stolen_len`. */
int sm5_hook_install_detour(uintptr_t va, const uint8_t *expect, const uint8_t *mask,
                            size_t stolen_len, void *detour_fn,
                            void **out_trampoline, const char *tag);

/* Replaces `patch_len` bytes (>= 5, <= 128) at `va` (verified against `expect`/`mask`)
 * with `E8 <rel32>` targeting `callee_fn` padded with 0x90 NOPs. */
int sm5_hook_install_inline_call(uintptr_t va, const uint8_t *expect, const uint8_t *mask,
                                 size_t patch_len, void *callee_fn, const char *tag);

/* Diagnostics & atomic-install rollback helpers */
uint32_t sm5_hook_count(void);
uint32_t sm5_hook_region_mark(void);
void     sm5_hook_rollback_regions(uint32_t mark);
size_t   sm5_hook_arena_used(void);
void     sm5_hook_log_summary(void);

/* Crash-safe lock-free address lookup for trampoline arena & patched sites.
 * Returns 1 if `addr` matches a trampoline or patched hook region. */
int      sm5_hook_is_in_arena(uintptr_t addr);
int      sm5_hook_describe_addr(uintptr_t addr, char *out_buf, size_t out_cap);

#endif /* SM5_HOOK_H */
