/* ============================================================================
 * content_common.h - Internal Hook & Logging Helpers for Content Subsystems
 * ============================================================================ */
#ifndef SM5_CONTENT_COMMON_H
#define SM5_CONTENT_COMMON_H

#include "sm5_core.h"
#include "sm5_log.h"
#include "sm5_hook.h"
#include "sm5_exe_detect.h"

static inline const sm5_exe_profile_t *cnt_exe_profile(void)
{
    return sm5_exe_get_info()->profile;
}

static inline int cnt_verify_bytes(uintptr_t va, const uint8_t *sig, size_t len)
{
    return sm5_hook_verify_masked(va, sig, NULL, len);
}

static inline int cnt_verify_masked(uintptr_t va, const uint8_t *sig, const uint8_t *mask, size_t len)
{
    return sm5_hook_verify_masked(va, sig, mask, len);
}

static inline int cnt_verify_rel_call(uintptr_t va)
{
    static const uint8_t k_e8[1] = { 0xE8 };
    return sm5_hook_verify_masked(va, k_e8, NULL, 1u);
}

/* Verifies instruction bytes at `va` and patches the 32-bit operand at `va + off`.
 * Automatically masks the 4-byte operand when the reference signature holds an EXE VA
 * in [0x00400000, 0x00800000) so table relocations remain valid across language EXEs. */
static inline int cnt_patch_imm32_ex(uintptr_t va, const uint8_t *exp, size_t len,
                                     size_t off, uint32_t val, const char *tag)
{
    uint8_t mask_buf[32];
    const uint8_t *mask = NULL;
    if (exp && len <= sizeof(mask_buf) && off + 4u <= len) {
        uint32_t exp_u32 = (uint32_t)exp[off] |
                           ((uint32_t)exp[off + 1u] << 8) |
                           ((uint32_t)exp[off + 2u] << 16) |
                           ((uint32_t)exp[off + 3u] << 24);
        if (exp_u32 >= 0x00400000u && exp_u32 < 0x00800000u) {
            for (size_t i = 0; i < len; ++i) mask_buf[i] = 0xFFu;
            mask_buf[off] = mask_buf[off + 1u] = mask_buf[off + 2u] = mask_buf[off + 3u] = 0x00u;
            mask = mask_buf;
        }
    }
    if (!sm5_hook_verify_masked(va, exp, mask, len)) {
        SM5_LOGE(tag, "byte mismatch at 0x%08X", (unsigned)va);
        return 0;
    }
    return sm5_hook_write_bytes(va + off, &val, 4u, tag, SM5_HOOK_FLAG_NONE);
}

static inline int cnt_write_bytes(uintptr_t va, const void *data, size_t len, const char *tag)
{
    return sm5_hook_write_bytes(va, data, len, tag, SM5_HOOK_FLAG_NONE);
}

static inline int cnt_install_detour(uintptr_t va, size_t stolen_len, void *detour_fn,
                                     void **out_trampoline, const char *tag)
{
    return sm5_hook_install_detour(va, NULL, NULL, stolen_len, detour_fn, out_trampoline, tag);
}

static inline int cnt_install_inline_call(uintptr_t va, size_t patch_len, void *callee_fn,
                                          const char *tag)
{
    return sm5_hook_install_inline_call(va, NULL, NULL, patch_len, callee_fn, tag);
}

static inline int cnt_patch_rel_call(uintptr_t call_va, void *target_fn,
                                     uintptr_t *out_orig_target, const char *tag)
{
    return sm5_hook_patch_rel_call(call_va, target_fn, 0u, out_orig_target, tag);
}

#endif /* SM5_CONTENT_COMMON_H */
