/* ============================================================================
 * sm5_exe_detect.c - PE Header Fingerprinting, Profile Matching & Rebasing
 * ============================================================================ */
#include "sm5_exe_detect.h"
#include "sm5_hook.h"
#include "sm5_log.h"
#include <string.h>

sm5_va_t g_va;

static sm5_exe_info_t g_exe_info;

static const sm5_exe_profile_t *const k_profiles[] = {
    &g_sm5_profile_tw,
    &g_sm5_profile_en
};

static uintptr_t rebase_va(uintptr_t va, intptr_t delta)
{
    return (va != 0u) ? (uintptr_t)((intptr_t)va + delta) : 0u;
}

int sm5_exe_inspect_header(sm5_exe_info_t *out_info)
{
    HMODULE hmod = GetModuleHandleA(NULL);
    const IMAGE_DOS_HEADER *dos;
    const IMAGE_NT_HEADERS32 *nt;
    size_t i;

    if (!out_info || !hmod)
        return 0;
    memset(out_info, 0, sizeof(*out_info));

    dos = (const IMAGE_DOS_HEADER *)hmod;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return 0;
    nt = (const IMAGE_NT_HEADERS32 *)((const uint8_t *)hmod + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return 0;

    out_info->image_base    = (uintptr_t)hmod;
    out_info->pe_timestamp  = nt->FileHeader.TimeDateStamp;
    out_info->entry_rva     = nt->OptionalHeader.AddressOfEntryPoint;
    out_info->size_of_image = nt->OptionalHeader.SizeOfImage;
    out_info->is_laa        = (nt->FileHeader.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE) ? 1 : 0;

    for (i = 0; i < SM5_ARRAY_LEN(k_profiles); i++) {
        if (k_profiles[i]->pe_timestamp == out_info->pe_timestamp) {
            intptr_t delta = (intptr_t)out_info->image_base - (intptr_t)k_profiles[i]->expected_base;
            out_info->profile = k_profiles[i];
            out_info->is_packed_shell =
                (k_profiles[i]->packed_ep_rva != 0u &&
                 out_info->entry_rva == k_profiles[i]->packed_ep_rva) ? 1 : 0;
            out_info->iat_range_start = rebase_va(k_profiles[i]->iat_range_start, delta);
            out_info->iat_range_end   = rebase_va(k_profiles[i]->iat_range_end, delta);
            break;
        }
    }

    g_exe_info = *out_info;
    return out_info->profile != NULL;
}

int sm5_exe_anchors_ready(const sm5_exe_info_t *info)
{
    const sm5_exe_profile_t *prof;
    intptr_t delta;
    uint32_t i;

    if (!info || !info->profile)
        return 0;
    prof  = info->profile;
    delta = (intptr_t)info->image_base - (intptr_t)prof->expected_base;

    for (i = 0; i < prof->anchor_count; i++) {
        uintptr_t va = rebase_va(prof->anchors[i].va, delta);
        if (!sm5_hook_verify_masked(va, prof->anchors[i].expect,
                                    prof->anchors[i].mask, prof->anchors[i].len))
            return 0;
    }
    return 1;
}

static int sm5_exe_commit_profile_quiet(const sm5_exe_info_t *info)
{
    const sm5_exe_profile_t *prof;
    intptr_t delta;
    uintptr_t *slots;
    size_t n_slots, i;

    if (!info || !info->profile)
        return 0;
    prof  = info->profile;
    delta = (intptr_t)info->image_base - (intptr_t)prof->expected_base;

    /* Copy and automatically rebase every uintptr_t VA slot before uc_sites. */
    g_va    = prof->va;
    slots   = (uintptr_t *)&g_va;
    n_slots = offsetof(sm5_va_t, uc_sites) / sizeof(uintptr_t);
    if (delta != 0) {
        for (i = 0; i < n_slots; i++)
            slots[i] = rebase_va(slots[i], delta);
    }
    g_exe_info = *info;
    return 1;
}

int sm5_exe_commit_profile(const sm5_exe_info_t *info)
{
    const sm5_exe_profile_t *prof;
    intptr_t delta;
    uint32_t i, ok = 0u;

    if (!sm5_exe_commit_profile_quiet(info))
        return 0;
    prof  = info->profile;
    delta = (intptr_t)info->image_base - (intptr_t)prof->expected_base;

    SM5_LOGI("addr", "Detected EXE: %s [%s] base=0x%08X (delta=%+ld) ts=0x%08X ep=0x%06X size=0x%08X LAA=%d packed=%d CP=%u",
             prof->display_name, prof->lang_tag,
             (unsigned)info->image_base, (long)delta,
             info->pe_timestamp, info->entry_rva, info->size_of_image,
             info->is_laa, info->is_packed_shell, prof->ansi_codepage);
    SM5_LOGI("addr", "Language attrs: idx=%s bin=%s entries=%u voice_id=%u lzp2_off=0x%X savedata=%s",
             prof->linkdata_idx_name, prof->linkdata_bin_name,
             prof->linkdata_entry_count, prof->linkdata_voice_id,
             prof->linkdata_lzp2_tbl_off, prof->savedata_rel_dir);

    for (i = 0; i < prof->anchor_count; i++) {
        uintptr_t va = rebase_va(prof->anchors[i].va, delta);
        int m = sm5_hook_verify_masked(va, prof->anchors[i].expect,
                                       prof->anchors[i].mask, prof->anchors[i].len);
        if (m) {
            ok++;
            SM5_LOGD("addr", "Anchor OK   0x%08X  %s", (unsigned)va, prof->anchors[i].name);
        } else {
            const uint8_t *p = (const uint8_t *)va;
            SM5_LOGW("addr", "Anchor MISS 0x%08X  %s (got %02X %02X %02X %02X ...)",
                     (unsigned)va, prof->anchors[i].name, p[0], p[1], p[2], p[3]);
        }
    }
    SM5_LOGI("addr", "Anchor self-check: %u / %u matched", ok, prof->anchor_count);
    return (ok == prof->anchor_count);
}

const sm5_exe_info_t *sm5_exe_get_info(void)
{
    return &g_exe_info;
}

int sm5_exe_has_cap(uint32_t cap)
{
    return (g_exe_info.profile && (g_exe_info.profile->caps & cap) == cap) ? 1 : 0;
}

uint32_t sm5_exe_remap_tw_entry_id(uint32_t tw_id)
{
    const sm5_exe_profile_t *prof = g_exe_info.profile;
    uint32_t i;
    if (!prof || !prof->pak_id_shifts || prof->pak_id_shift_count == 0u || tw_id >= 2000u)
        return tw_id;
    for (i = 0u; i < prof->pak_id_shift_count; i++) {
        const sm5_pak_id_shift_t *r = &prof->pak_id_shifts[i];
        if ((int32_t)tw_id >= r->tw_min && (int32_t)tw_id <= r->tw_max) {
            int32_t mapped = (int32_t)tw_id + r->delta;
            return (mapped >= 0) ? (uint32_t)mapped : tw_id;
        }
    }
    return tw_id;
}
