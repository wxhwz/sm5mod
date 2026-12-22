/* ============================================================================
 * sm5_exe_detect.h - Runtime PE Fingerprinting, Base Rebasing & Anchor Check
 * ============================================================================ */
#ifndef SM5_EXE_DETECT_H
#define SM5_EXE_DETECT_H

#include "sm5_exe_profile.h"

typedef struct sm5_exe_info_s {
    uintptr_t                image_base;
    uintptr_t                iat_range_start;   /* Rebased game IAT start VA */
    uintptr_t                iat_range_end;     /* Rebased game IAT end VA (exclusive) */
    uint32_t                 pe_timestamp;
    uint32_t                 entry_rva;
    uint32_t                 size_of_image;
    int                      is_laa;
    int                      is_packed_shell;
    const sm5_exe_profile_t *profile;
} sm5_exe_info_t;

/* Reads PE header of host executable and selects matching sm5_exe_profile_t.
 * Loader-lock safe (reads in-memory PE headers only, zero I/O or LoadLibrary). */
int sm5_exe_inspect_header(sm5_exe_info_t *out_info);

/* Returns 1 if all masked anchors of `info->profile` currently match in .text/.data
 * (used to detect SafeDisc unpack completion or already-unpacked EXE). */
int sm5_exe_anchors_ready(const sm5_exe_info_t *info);

/* Copies profile->va into global `g_va`, rebasing every non-zero VA if
 * image_base != profile->expected_base. */
int sm5_exe_commit_profile(const sm5_exe_info_t *info);

const sm5_exe_info_t *sm5_exe_get_info(void);

/* Returns 1 if the active EXE profile advertises all bits in `cap`, 0 otherwise. */
int sm5_exe_has_cap(uint32_t cap);

/* Remaps a TW-baseline LINKDATA entry ID (0..1570) to the active EXE's LINKDATA
 * entry ID via profile->pak_id_shifts (identity on TW, +1 for >= 8 on EN).
 * Virtual IDs (>= 2000) and out-of-range IDs are returned unchanged. */
uint32_t sm5_exe_remap_tw_entry_id(uint32_t tw_id);

#endif /* SM5_EXE_DETECT_H */
