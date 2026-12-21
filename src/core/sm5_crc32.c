/* ============================================================================
 * sm5_crc32.c - IEEE CRC32 + D3D9 shader bytecode length & CTAB query
 * ============================================================================ */
#include "sm5_crc32.h"
#include <string.h>

static uint32_t g_crc_tbl[256];
static volatile LONG g_crc_ready = 0;

static void crc_init_once(void)
{
    uint32_t i, j;
    if (SM5_LIKELY(g_crc_ready == 2))
        return;
    if (InterlockedCompareExchange(&g_crc_ready, 1, 0) == 0) {
        for (i = 0; i < 256u; i++) {
            uint32_t c = i;
            for (j = 0; j < 8u; j++)
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            g_crc_tbl[i] = c;
        }
        InterlockedExchange(&g_crc_ready, 2);
    } else {
        while (g_crc_ready != 2)
            Sleep(0);
    }
}

uint32_t sm5_crc32_update(uint32_t crc, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    size_t i;
    crc_init_once();
    crc = ~crc;
    for (i = 0; i < len; i++)
        crc = g_crc_tbl[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

uint32_t sm5_crc32(const void *data, size_t len)
{
    return sm5_crc32_update(0u, data, len);
}

/* Verifies [addr, addr + len) is committed and readable, caching the current
 * VirtualQuery region bounds to avoid per-token kernel transitions. */
static int ensure_range_readable(uintptr_t addr, size_t len,
                                 uintptr_t *io_reg_base, uintptr_t *io_reg_end)
{
    uintptr_t cur, end;

    if (!sm5_is_user_ptr(addr) || len == 0u)
        return 0;
    end = addr + len;
    if (end < addr || end > 0xFFFE0000u)
        return 0;

    if (addr >= *io_reg_base && end <= *io_reg_end)
        return 1;

    cur = addr;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi;
        uintptr_t r_base, r_end;
        if (!VirtualQuery((LPCVOID)cur, &mbi, sizeof(mbi)))
            return 0;
        if (mbi.State != MEM_COMMIT)
            return 0;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))
            return 0;
        r_base = (uintptr_t)mbi.BaseAddress;
        r_end  = r_base + (uintptr_t)mbi.RegionSize;
        if (r_end <= cur)
            return 0;
        *io_reg_base = r_base;
        *io_reg_end  = r_end;
        cur = r_end;
    }
    return 1;
}

uint32_t sm5_shader_bytecode_len_typed(const uint32_t *tokens, uint32_t want_hi, uint32_t max_dwords)
{
    uintptr_t base = (uintptr_t)tokens;
    uintptr_t reg_base = 0u, reg_end = 0u;
    uint32_t ver, hi, is_sm2_plus, i;

    if (!tokens || max_dwords < 2u)
        return 0u;
    if (max_dwords > 0x3FFFFFFFu)
        max_dwords = 0x3FFFFFFFu;
    if (!ensure_range_readable(base, 8u, &reg_base, &reg_end))
        return 0u;

    ver = tokens[0];
    hi  = ver & 0xFFFF0000u;
    if (want_hi != 0u) {
        if (hi != want_hi)
            return 0u;
    } else if (hi != 0xFFFE0000u && hi != 0xFFFF0000u) {
        return 0u;
    }

    is_sm2_plus = ((ver & 0xFFFFu) >= 0x0200u) ? 1u : 0u;
    i = 1u;
    while (i < max_dwords) {
        uint32_t tok, op, step;
        if (!ensure_range_readable(base + (size_t)i * 4u, 4u, &reg_base, &reg_end))
            return 0u;
        tok = tokens[i];
        if (tok == 0x0000FFFFu)
            return (i + 1u) * 4u;
        if ((tok & 0x8000FFFFu) == 0x0000FFFEu) {
            /* Comment block: bits [30:16] = comment length in dwords */
            step = 1u + ((tok >> 16) & 0x7FFFu);
        } else if (is_sm2_plus) {
            /* SM2/3 instruction size token in bits [27:24] */
            step = 1u + ((tok >> 24) & 0xFu);
        } else {
            /* SM1.x: parameter tokens have bit 31 set; skip DEF/DEFI/DEFB literal payloads */
            if ((tok & 0x80000000u) != 0u) {
                step = 1u;
            } else {
                op = tok & 0x0000FFFFu;
                if (op == 0x0051u || op == 0x0078u)      /* D3DSIO_DEF / D3DSIO_DEFI */
                    step = 6u;
                else if (op == 0x0079u)                  /* D3DSIO_DEFB */
                    step = 3u;
                else
                    step = 1u;
            }
        }
        if (step > max_dwords - i)
            return 0u;
        /* Verify entire skipped payload is readable (no unmapped page holes) */
        if (step > 1u &&
            !ensure_range_readable(base + (size_t)i * 4u, (size_t)step * 4u,
                                   &reg_base, &reg_end))
            return 0u;
        i += step;
    }
    return 0u;
}

uint32_t sm5_shader_bytecode_len(const uint32_t *tokens, uint32_t max_dwords)
{
    return sm5_shader_bytecode_len_typed(tokens, 0u, max_dwords);
}

uint32_t sm5_shader_crc32(const uint32_t *tokens, uint32_t *out_len_bytes)
{
    uint32_t len = sm5_shader_bytecode_len(tokens, 8192u);
    if (out_len_bytes)
        *out_len_bytes = len;
    if (len == 0u)
        return 0u;
    return sm5_crc32(tokens, len);
}

int sm5_shader_ctab_find(const uint32_t *tokens, uint32_t byte_len,
                         const char *const_name, uint16_t *out_reg_idx,
                         uint16_t *out_reg_cnt)
{
    uint32_t n_dw, i, is_sm2_plus;
    size_t nlen;

    if (!tokens || !const_name || byte_len < 32u)
        return 0;
    n_dw = byte_len >> 2;
    nlen = strlen(const_name);
    is_sm2_plus = ((tokens[0] & 0xFFFFu) >= 0x0200u) ? 1u : 0u;

    i = 1u;
    while (i < n_dw) {
        uint32_t tok = tokens[i];
        if (tok == 0x0000FFFFu)
            break;
        if ((tok & 0x8000FFFFu) == 0x0000FFFEu) {
            uint32_t clen = (tok >> 16) & 0x7FFFu;
            if (clen >= 8u && clen <= n_dw - i - 1u && tokens[i + 1u] == 0x42415443u /* 'CTAB' */) {
                const uint8_t *ctab = (const uint8_t *)&tokens[i + 2u];
                uint32_t ctab_bytes = (clen - 1u) * 4u;
                uint32_t n_consts, info_off, k;
                if (ctab_bytes < 28u)
                    return 0;
                memcpy(&n_consts, ctab + 12, 4);
                memcpy(&info_off, ctab + 16, 4);
                if (info_off > ctab_bytes || n_consts > 4096u ||
                    info_off + n_consts * 20u > ctab_bytes)
                    return 0;
                for (k = 0; k < n_consts; k++) {
                    uint32_t entry_off = info_off + k * 20u;
                    uint32_t name_off;
                    uint16_t reg_idx, reg_cnt;
                    memcpy(&name_off, ctab + entry_off + 0, 4);
                    memcpy(&reg_idx,  ctab + entry_off + 6, 2);
                    memcpy(&reg_cnt,  ctab + entry_off + 8, 2);
                    if (name_off < ctab_bytes) {
                        const char *nm = (const char *)(ctab + name_off);
                        uint32_t rem = ctab_bytes - name_off;
                        if (nlen < (size_t)rem && memcmp(nm, const_name, nlen + 1u) == 0) {
                            if (out_reg_idx) *out_reg_idx = reg_idx;
                            if (out_reg_cnt) *out_reg_cnt = reg_cnt;
                            return 1;
                        }
                    }
                }
                return 0;
            }
            if (clen >= n_dw - i)
                break;
            i += 1u + clen;
        } else if (is_sm2_plus) {
            uint32_t step = 1u + ((tok >> 24) & 0xFu);
            if (step > n_dw - i)
                break;
            i += step;
        } else {
            uint32_t step = 1u;
            if ((tok & 0x80000000u) == 0u) {
                uint32_t op = tok & 0x0000FFFFu;
                if (op == 0x0051u || op == 0x0078u) step = 6u;
                else if (op == 0x0079u)             step = 3u;
            }
            if (step > n_dw - i)
                break;
            i += step;
        }
    }
    return 0;
}
