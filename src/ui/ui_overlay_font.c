/* ============================================================================
 * ui_overlay_font.c - GDI32 On-Demand Dynamic CJK/Unicode Glyph Atlas
 * ============================================================================ */
#include "ui/ui_overlay_font.h"
#include "ui/ui_overlay_gfx.h"
#include "core/sm5_log.h"

#include <d3d9.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define UI_FONT_FALLBACK_N   3
#define UI_FONT_HASH_CAP     8192u
#define UI_FONT_HASH_MASK    (UI_FONT_HASH_CAP - 1u)
#define UI_FONT_HASH_MAXLOAD 6000u
#define UI_FONT_KEY_EMPTY    0xFFFFFFFFu
#define UI_FONT_ATLAS_PAD    1u

#ifndef GGI_MARK_NONEXISTING_GLYPHS
#define GGI_MARK_NONEXISTING_GLYPHS 0x0001
#endif

typedef struct ui_glyph_entry_s {
    uint32_t key;       /* (slot << 24) | (cp & 0xFFFFFF), UI_FONT_KEY_EMPTY = empty */
    float    u0, v0;
    float    u1, v1;
    int16_t  off_x;     /* gmptGlyphOrigin.x */
    int16_t  off_y;     /* ascent - gmptGlyphOrigin.y */
    uint16_t w;         /* gmBlackBoxX (0 for whitespace) */
    uint16_t h;         /* gmBlackBoxY (0 for whitespace) */
    int16_t  advance;   /* gmCellIncX */
    int16_t  _pad;
} ui_glyph_entry_t;

typedef struct ui_font_slot_data_s {
    HFONT hfont[UI_FONT_FALLBACK_N];
    int   px_height;
    int   ascent;
    int   line_height;
} ui_font_slot_data_t;

static const float k_slot_base_px[UI_FONT_COUNT] = {
    13.0f, /* UI_FONT_SMALL */
    16.0f, /* UI_FONT_BODY */
    18.0f, /* UI_FONT_SUBTITLE */
    22.0f  /* UI_FONT_TITLE */
};

static const int k_slot_weight[UI_FONT_COUNT] = {
    FW_NORMAL,   /* UI_FONT_SMALL */
    FW_NORMAL,   /* UI_FONT_BODY */
    FW_SEMIBOLD, /* UI_FONT_SUBTITLE */
    FW_BOLD      /* UI_FONT_TITLE */
};

static struct {
    int                 inited;
    HDC                 hdc;
    HBITMAP             dummy_bmp;
    HGDIOBJ             old_bmp;

    wchar_t             families[UI_FONT_FALLBACK_N][64];
    ui_font_slot_data_t slots[UI_FONT_COUNT];
    float               cur_scale;
    int                 rebuild_pending;

    void               *owner_dev;
    IDirect3DTexture9  *tex_sys;
    IDirect3DTexture9  *tex_gpu;
    uint32_t            atlas_size;
    float               inv_atlas;
    int                 tex_failed;

    /* Shelf row packer */
    uint32_t            shelf_x;
    uint32_t            shelf_y;
    uint32_t            shelf_h;
    int                 atlas_reset_pending;

    /* Dirty row range for incremental AddDirtyRect + UpdateTexture */
    int                 has_dirty;
    uint32_t            dirty_y0;
    uint32_t            dirty_y1;
    int                 gpu_needs_full_sync;

    /* Open-addressing glyph cache */
    ui_glyph_entry_t   *hash_tbl;
    uint32_t            glyph_count;

    /* Reusable scratch buffer for GetGlyphOutlineW */
    uint8_t            *scratch;
    uint32_t            scratch_cap;

    /* Telemetry */
    uint32_t            atlas_resets;
    uint32_t            uploads_total;
} g_font;

/* ---- UTF-8 Decoder ---- */
uint32_t ui_utf8_next(const char **pp)
{
    const uint8_t *s;
    uint8_t c0;

    if (!pp || !*pp) return 0u;
    s = (const uint8_t *)(*pp);
    c0 = s[0];
    if (c0 == 0u) return 0u;

    if (c0 < 0x80u) {
        *pp = (const char *)(s + 1);
        return (uint32_t)c0;
    }
    if ((c0 & 0xE0u) == 0xC0u) {
        uint8_t c1 = s[1];
        if ((c1 & 0xC0u) == 0x80u) {
            uint32_t cp = ((uint32_t)(c0 & 0x1Fu) << 6) | (uint32_t)(c1 & 0x3Fu);
            *pp = (const char *)(s + 2);
            return (cp >= 0x80u) ? cp : 0xFFFDu;
        }
        *pp = (const char *)(s + 1);
        return 0xFFFDu;
    }
    if ((c0 & 0xF0u) == 0xE0u) {
        uint8_t c1 = s[1];
        if ((c1 & 0xC0u) == 0x80u) {
            uint8_t c2 = s[2];
            if ((c2 & 0xC0u) == 0x80u) {
                uint32_t cp = ((uint32_t)(c0 & 0x0Fu) << 12) |
                              ((uint32_t)(c1 & 0x3Fu) << 6) |
                               (uint32_t)(c2 & 0x3Fu);
                *pp = (const char *)(s + 3);
                return (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu)) ? cp : 0xFFFDu;
            }
        }
        *pp = (const char *)(s + 1);
        return 0xFFFDu;
    }
    if ((c0 & 0xF8u) == 0xF0u) {
        uint8_t c1 = s[1];
        if ((c1 & 0xC0u) == 0x80u) {
            uint8_t c2 = s[2];
            if ((c2 & 0xC0u) == 0x80u) {
                uint8_t c3 = s[3];
                if ((c3 & 0xC0u) == 0x80u) {
                    uint32_t cp = ((uint32_t)(c0 & 0x07u) << 18) |
                                  ((uint32_t)(c1 & 0x3Fu) << 12) |
                                  ((uint32_t)(c2 & 0x3Fu) << 6) |
                                   (uint32_t)(c3 & 0x3Fu);
                    *pp = (const char *)(s + 4);
                    return (cp >= 0x10000u && cp <= 0x10FFFFu) ? cp : 0xFFFDu;
                }
            }
        }
        *pp = (const char *)(s + 1);
        return 0xFFFDu;
    }

    *pp = (const char *)(s + 1);
    return 0xFFFDu;
}

/* ---- Internal GDI / D3D Resource Helpers ---- */
static void destroy_hfonts(void)
{
    int s, f;
    for (s = 0; s < UI_FONT_COUNT; s++) {
        for (f = 0; f < UI_FONT_FALLBACK_N; f++) {
            if (g_font.slots[s].hfont[f]) {
                DeleteObject(g_font.slots[s].hfont[f]);
                g_font.slots[s].hfont[f] = NULL;
            }
        }
    }
}

static void create_hfonts(float eff_scale)
{
    int s, f;
    HGDIOBJ prev;

    destroy_hfonts();
    if (!g_font.hdc) return;

    for (s = 0; s < UI_FONT_COUNT; s++) {
        int px = (int)floorf(k_slot_base_px[s] * eff_scale + 0.5f);
        TEXTMETRICW tm;
        if (px < 10) px = 10;
        if (px > 120) px = 120;
        g_font.slots[s].px_height = px;

        for (f = 0; f < UI_FONT_FALLBACK_N; f++) {
            g_font.slots[s].hfont[f] = CreateFontW(
                -px, 0, 0, 0,
                k_slot_weight[s],
                FALSE, FALSE, FALSE,
                DEFAULT_CHARSET,
                OUT_TT_PRECIS,
                CLIP_DEFAULT_PRECIS,
                ANTIALIASED_QUALITY,
                DEFAULT_PITCH | FF_DONTCARE,
                g_font.families[f]);
        }

        prev = SelectObject(g_font.hdc, g_font.slots[s].hfont[0]);
        memset(&tm, 0, sizeof(tm));
        if (GetTextMetricsW(g_font.hdc, &tm) && tm.tmHeight > 0) {
            g_font.slots[s].ascent      = tm.tmAscent;
            g_font.slots[s].line_height = tm.tmHeight + tm.tmExternalLeading;
        } else {
            g_font.slots[s].ascent      = (px * 4) / 5;
            g_font.slots[s].line_height = px + 4;
        }
        if (prev) SelectObject(g_font.hdc, prev);
    }
}

static void clear_hash_and_packer(void)
{
    uint32_t i;
    if (g_font.hash_tbl) {
        for (i = 0u; i < UI_FONT_HASH_CAP; i++)
            g_font.hash_tbl[i].key = UI_FONT_KEY_EMPTY;
    }
    g_font.glyph_count         = 0u;
    g_font.shelf_x             = UI_FONT_ATLAS_PAD;
    g_font.shelf_y             = UI_FONT_ATLAS_PAD;
    g_font.shelf_h             = 0u;
    g_font.atlas_reset_pending = 0;
    g_font.has_dirty           = 0;
    g_font.dirty_y0            = 0u;
    g_font.dirty_y1            = 0u;
}

static void clear_sys_texture(void)
{
    D3DLOCKED_RECT lr;
    if (!g_font.tex_sys || g_font.atlas_size == 0u) return;
    if (SUCCEEDED(IDirect3DTexture9_LockRect(g_font.tex_sys, 0u, &lr, NULL,
                                             D3DLOCK_NO_DIRTY_UPDATE))) {
        uint32_t y;
        uint8_t *dst = (uint8_t *)lr.pBits;
        for (y = 0u; y < g_font.atlas_size; y++) {
            memset(dst + (size_t)y * (size_t)lr.Pitch, 0, g_font.atlas_size);
        }
        IDirect3DTexture9_UnlockRect(g_font.tex_sys, 0u);
        g_font.gpu_needs_full_sync = 1;
    }
}

static void release_gpu_tex(int proc_term)
{
    if (!proc_term && g_font.tex_gpu)
        IDirect3DTexture9_Release(g_font.tex_gpu);
    g_font.tex_gpu = NULL;
}

static void release_all_textures(int proc_term)
{
    release_gpu_tex(proc_term);
    if (!proc_term && g_font.tex_sys)
        IDirect3DTexture9_Release(g_font.tex_sys);
    g_font.tex_sys             = NULL;
    g_font.atlas_size          = 0u;
    g_font.inv_atlas           = 0.0f;
    g_font.tex_failed          = 0;
    g_font.gpu_needs_full_sync = 0;
    clear_hash_and_packer();
}

static int ensure_textures(void *rawdev, float eff_scale)
{
    IDirect3DDevice9 *dev = (IDirect3DDevice9 *)rawdev;
    uint32_t want_sz = (eff_scale > 1.25f) ? 2048u : 1024u;
    HRESULT hr;

    if (g_font.owner_dev && g_font.owner_dev != rawdev) {
        release_all_textures(0);
        g_font.owner_dev = NULL;
    }
    if (g_font.tex_failed)
        return 0;

    g_font.owner_dev = rawdev;

    /* Recreate SYSTEMMEM + DEFAULT if atlas dimensions changed */
    if (g_font.tex_sys && g_font.atlas_size != want_sz) {
        release_all_textures(0);
    }

    if (!g_font.tex_sys) {
        hr = IDirect3DDevice9_CreateTexture(
            dev, want_sz, want_sz, 1u,
            0u, D3DFMT_A8, D3DPOOL_SYSTEMMEM,
            &g_font.tex_sys, NULL);
        if (FAILED(hr) || !g_font.tex_sys) {
            SM5_LOGE("ui_font", "CreateTexture(%u A8 SYSTEMMEM) failed hr=0x%08lX",
                     want_sz, (unsigned long)hr);
            g_font.tex_failed = 1;
            return 0;
        }
        g_font.atlas_size = want_sz;
        g_font.inv_atlas  = 1.0f / (float)want_sz;
        clear_hash_and_packer();
        clear_sys_texture();
    }

    if (!g_font.tex_gpu) {
        /* UpdateTexture strictly requires Usage = 0 on D3DPOOL_DEFAULT destination */
        hr = IDirect3DDevice9_CreateTexture(
            dev, g_font.atlas_size, g_font.atlas_size, 1u,
            0u, D3DFMT_A8, D3DPOOL_DEFAULT,
            &g_font.tex_gpu, NULL);
        if (FAILED(hr) || !g_font.tex_gpu) {
            SM5_LOGW("ui_font", "CreateTexture(%u A8 DEFAULT) failed hr=0x%08lX",
                     g_font.atlas_size, (unsigned long)hr);
            return 0;
        }
        g_font.gpu_needs_full_sync = 1;
    }

    return 1;
}

/* ---- Hash & Glyph Rasterization ---- */
static uint32_t hash_key(uint32_t key)
{
    key ^= key >> 16;
    key *= 0x7FEB352Du;
    key ^= key >> 15;
    key *= 0x846CA68Bu;
    key ^= key >> 16;
    return key & UI_FONT_HASH_MASK;
}

static void mark_dirty_rows(uint32_t y0, uint32_t y1)
{
    if (y1 <= y0) return;
    if (y1 > g_font.atlas_size) y1 = g_font.atlas_size;
    if (!g_font.has_dirty) {
        g_font.dirty_y0  = y0;
        g_font.dirty_y1  = y1;
        g_font.has_dirty = 1;
    } else {
        if (y0 < g_font.dirty_y0) g_font.dirty_y0 = y0;
        if (y1 > g_font.dirty_y1) g_font.dirty_y1 = y1;
    }
}

static HFONT select_fallback_hfont(ui_font_slot_t slot, wchar_t wch)
{
    int f;
    for (f = 0; f < UI_FONT_FALLBACK_N; f++) {
        HFONT hf = g_font.slots[slot].hfont[f];
        WORD gi = 0xFFFFu;
        DWORD r;
        if (!hf) continue;
        SelectObject(g_font.hdc, hf);
        r = GetGlyphIndicesW(g_font.hdc, &wch, 1, &gi, GGI_MARK_NONEXISTING_GLYPHS);
        if (r != GDI_ERROR && gi != 0xFFFFu)
            return hf;
    }
    if (g_font.slots[slot].hfont[0])
        SelectObject(g_font.hdc, g_font.slots[slot].hfont[0]);
    return g_font.slots[slot].hfont[0];
}

static const ui_glyph_entry_t *get_or_rasterize_glyph(ui_font_slot_t slot, uint32_t cp)
{
    uint32_t key, idx;
    wchar_t wch;
    GLYPHMETRICS gm;
    MAT2 mat2;
    DWORD needed;
    HGDIOBJ old_font;
    ui_glyph_entry_t *e;

    if (!g_font.inited || !g_font.hash_tbl || !g_font.tex_sys || !g_font.hdc)
        return NULL;
    if (slot < 0 || slot >= UI_FONT_COUNT)
        slot = UI_FONT_BODY;

    /* Clamp supplementary-plane codepoints to replacement char for Win32 BMP GDI */
    if (cp > 0xFFFFu) cp = 0xFFFDu;
    wch = (wchar_t)cp;

    key = (((uint32_t)slot) << 24) | (cp & 0x00FFFFFFu);
    idx = hash_key(key);

    for (;;) {
        e = &g_font.hash_tbl[idx];
        if (e->key == key)
            return e;
        if (e->key == UI_FONT_KEY_EMPTY)
            break;
        idx = (idx + 1u) & UI_FONT_HASH_MASK;
    }

    if (g_font.atlas_reset_pending || g_font.glyph_count >= UI_FONT_HASH_MAXLOAD) {
        g_font.atlas_reset_pending = 1;
        return NULL;
    }

    memset(&mat2, 0, sizeof(mat2));
    mat2.eM11.value = 1;
    mat2.eM22.value = 1;
    memset(&gm, 0, sizeof(gm));

    old_font = SelectObject(g_font.hdc, g_font.slots[slot].hfont[0]);
    select_fallback_hfont(slot, wch);

    /* Fast path for whitespace (U+0020 / U+3000) or empty outlines */
    needed = GetGlyphOutlineW(g_font.hdc, (UINT)wch, GGO_GRAY8_BITMAP,
                              &gm, 0u, NULL, &mat2);
    if (needed == GDI_ERROR) {
        if (old_font) SelectObject(g_font.hdc, old_font);
        return NULL;
    }

    if (wch == 0x0020u || wch == 0x3000u || needed == 0u ||
        gm.gmBlackBoxX == 0u || gm.gmBlackBoxY == 0u) {
        e->key     = key;
        e->u0 = e->v0 = e->u1 = e->v1 = 0.0f;
        e->off_x   = 0;
        e->off_y   = 0;
        e->w       = 0u;
        e->h       = 0u;
        e->advance = (int16_t)gm.gmCellIncX;
        g_font.glyph_count++;
        if (old_font) SelectObject(g_font.hdc, old_font);
        return e;
    }

    /* Ensure scratch buffer */
    if (needed > g_font.scratch_cap) {
        uint32_t ncap = (needed + 4095u) & ~4095u;
        uint8_t *nb = (uint8_t *)realloc(g_font.scratch, ncap);
        if (!nb) {
            if (old_font) SelectObject(g_font.hdc, old_font);
            return NULL;
        }
        g_font.scratch     = nb;
        g_font.scratch_cap = ncap;
    }

    if (GetGlyphOutlineW(g_font.hdc, (UINT)wch, GGO_GRAY8_BITMAP,
                         &gm, needed, g_font.scratch, &mat2) == GDI_ERROR) {
        if (old_font) SelectObject(g_font.hdc, old_font);
        return NULL;
    }
    if (old_font) SelectObject(g_font.hdc, old_font);

    /* Shelf row packing with 1px transparent border */
    {
        uint32_t bw = gm.gmBlackBoxX;
        uint32_t bh = gm.gmBlackBoxY;
        uint32_t px, py;

        if (g_font.shelf_x + bw + UI_FONT_ATLAS_PAD > g_font.atlas_size) {
            g_font.shelf_x = UI_FONT_ATLAS_PAD;
            g_font.shelf_y += g_font.shelf_h + UI_FONT_ATLAS_PAD;
            g_font.shelf_h = 0u;
        }
        if (g_font.shelf_y + bh + UI_FONT_ATLAS_PAD > g_font.atlas_size) {
            /* Atlas full: defer clean reset to next frame start */
            g_font.atlas_reset_pending = 1;
            return NULL;
        }

        px = g_font.shelf_x;
        py = g_font.shelf_y;
        g_font.shelf_x += bw + UI_FONT_ATLAS_PAD;
        if (bh > g_font.shelf_h) g_font.shelf_h = bh;

        /* Copy 65-level (0..64) gray bitmap into SYSTEMMEM A8 texture */
        {
            RECT lock_rc;
            D3DLOCKED_RECT lr;
            uint32_t src_stride = (bw + 3u) & ~3u;

            lock_rc.left   = (LONG)px;
            lock_rc.top    = (LONG)py;
            lock_rc.right  = (LONG)(px + bw);
            lock_rc.bottom = (LONG)(py + bh);

            if (FAILED(IDirect3DTexture9_LockRect(g_font.tex_sys, 0u, &lr, &lock_rc,
                                                  D3DLOCK_NO_DIRTY_UPDATE))) {
                return NULL;
            }
            {
                uint32_t y, x;
                for (y = 0u; y < bh; y++) {
                    const uint8_t *src = g_font.scratch + (size_t)y * (size_t)src_stride;
                    uint8_t *dst = (uint8_t *)lr.pBits + (size_t)y * (size_t)lr.Pitch;
                    for (x = 0u; x < bw; x++) {
                        uint32_t v = src[x];
                        if (v > 64u) v = 64u;
                        dst[x] = (uint8_t)((v * 255u + 32u) >> 6);
                    }
                }
            }
            IDirect3DTexture9_UnlockRect(g_font.tex_sys, 0u);
            mark_dirty_rows(py, py + bh);
        }

        e->key     = key;
        e->u0      = (float)px * g_font.inv_atlas;
        e->v0      = (float)py * g_font.inv_atlas;
        e->u1      = (float)(px + bw) * g_font.inv_atlas;
        e->v1      = (float)(py + bh) * g_font.inv_atlas;
        e->off_x   = (int16_t)gm.gmptGlyphOrigin.x;
        e->off_y   = (int16_t)(g_font.slots[slot].ascent - gm.gmptGlyphOrigin.y);
        e->w       = (uint16_t)bw;
        e->h       = (uint16_t)bh;
        e->advance = (int16_t)gm.gmCellIncX;
        g_font.glyph_count++;
    }

    return e;
}

/* ---- Public API ---- */
int ui_font_init(void)
{
    if (g_font.inited) return 1;
    memset(&g_font, 0, sizeof(g_font));

    wcscpy(g_font.families[0], L"Microsoft YaHei UI");
    wcscpy(g_font.families[1], L"Yu Gothic UI");
    wcscpy(g_font.families[2], L"Segoe UI Symbol");

    g_font.hdc = CreateCompatibleDC(NULL);
    if (!g_font.hdc) {
        SM5_LOGE("ui_font", "CreateCompatibleDC failed");
        return 0;
    }
    g_font.dummy_bmp = CreateBitmap(1, 1, 1, 1, NULL);
    if (g_font.dummy_bmp)
        g_font.old_bmp = SelectObject(g_font.hdc, g_font.dummy_bmp);

    g_font.hash_tbl = (ui_glyph_entry_t *)malloc(sizeof(ui_glyph_entry_t) * UI_FONT_HASH_CAP);
    if (!g_font.hash_tbl) {
        SM5_LOGE("ui_font", "Out of memory allocating glyph hash table");
        ui_font_shutdown(0);
        return 0;
    }
    clear_hash_and_packer();

    g_font.cur_scale       = 1.0f;
    g_font.rebuild_pending = 1;
    g_font.inited          = 1;
    return 1;
}

void ui_font_shutdown(int proc_term)
{
    if (!g_font.inited && !g_font.hdc && !g_font.hash_tbl)
        return;

    release_all_textures(proc_term);
    if (!proc_term) {
        destroy_hfonts();
        if (g_font.hdc) {
            if (g_font.old_bmp) SelectObject(g_font.hdc, g_font.old_bmp);
            DeleteDC(g_font.hdc);
        }
        if (g_font.dummy_bmp)
            DeleteObject(g_font.dummy_bmp);
        free(g_font.hash_tbl);
        free(g_font.scratch);
    }
    memset(&g_font, 0, sizeof(g_font));
}

void ui_font_set_families(const wchar_t *primary,
                          const wchar_t *fallback1,
                          const wchar_t *fallback2)
{
    if (primary && primary[0]) {
        wcsncpy(g_font.families[0], primary, 63);
        g_font.families[0][63] = L'\0';
    }
    if (fallback1 && fallback1[0]) {
        wcsncpy(g_font.families[1], fallback1, 63);
        g_font.families[1][63] = L'\0';
    }
    if (fallback2 && fallback2[0]) {
        wcsncpy(g_font.families[2], fallback2, 63);
        g_font.families[2][63] = L'\0';
    }
    g_font.rebuild_pending = 1;
}

void ui_font_on_scale_changed(float eff_scale)
{
    if (fabsf(eff_scale - g_font.cur_scale) > 0.005f) {
        g_font.cur_scale       = eff_scale;
        g_font.rebuild_pending = 1;
    }
}

void ui_font_on_pre_reset(void)
{
    release_gpu_tex(0);
}

void ui_font_on_device_shutdown(int proc_term)
{
    release_all_textures(proc_term);
    g_font.owner_dev = NULL;
}

int ui_font_begin_frame(void *rawdev, float eff_scale)
{
    if (!g_font.inited || !sm5_is_valid_ptr(rawdev))
        return 0;

    if (fabsf(eff_scale - g_font.cur_scale) > 0.005f) {
        g_font.cur_scale       = eff_scale;
        g_font.rebuild_pending = 1;
    }

    if (!ensure_textures(rawdev, g_font.cur_scale))
        return 0;

    if (g_font.rebuild_pending) {
        create_hfonts(g_font.cur_scale);
        clear_hash_and_packer();
        clear_sys_texture();
        g_font.rebuild_pending = 0;
        g_font.atlas_resets++;
    } else if (g_font.atlas_reset_pending) {
        /* Clean frame-boundary reset when atlas filled on previous frame */
        clear_hash_and_packer();
        clear_sys_texture();
        g_font.atlas_resets++;
        SM5_LOGI("ui_font", "Atlas full -> reset cleanly at frame start (size=%u)",
                 g_font.atlas_size);
    }

    return 1;
}

void *ui_font_flush_atlas(void *rawdev)
{
    IDirect3DDevice9 *dev = (IDirect3DDevice9 *)rawdev;

    if (!g_font.tex_sys || !g_font.tex_gpu || !sm5_is_valid_ptr(rawdev))
        return NULL;

    if (g_font.gpu_needs_full_sync) {
        RECT full_rc;
        HRESULT hr;
        uint32_t used_h = g_font.shelf_y + g_font.shelf_h + UI_FONT_ATLAS_PAD;
        if (used_h < 1u) used_h = 1u;
        if (used_h > g_font.atlas_size) used_h = g_font.atlas_size;
        full_rc.left   = 0;
        full_rc.top    = 0;
        full_rc.right  = (LONG)g_font.atlas_size;
        full_rc.bottom = (LONG)used_h;
        IDirect3DTexture9_AddDirtyRect(g_font.tex_sys, &full_rc);
        hr = IDirect3DDevice9_UpdateTexture(dev,
                                            (IDirect3DBaseTexture9 *)g_font.tex_sys,
                                            (IDirect3DBaseTexture9 *)g_font.tex_gpu);
        if (SUCCEEDED(hr)) {
            g_font.gpu_needs_full_sync = 0;
            g_font.has_dirty           = 0;
            g_font.uploads_total++;
        }
    } else if (g_font.has_dirty && g_font.dirty_y1 > g_font.dirty_y0) {
        RECT dirty_rc;
        HRESULT hr;
        dirty_rc.left   = 0;
        dirty_rc.top    = (LONG)g_font.dirty_y0;
        dirty_rc.right  = (LONG)g_font.atlas_size;
        dirty_rc.bottom = (LONG)g_font.dirty_y1;
        IDirect3DTexture9_AddDirtyRect(g_font.tex_sys, &dirty_rc);
        hr = IDirect3DDevice9_UpdateTexture(dev,
                                            (IDirect3DBaseTexture9 *)g_font.tex_sys,
                                            (IDirect3DBaseTexture9 *)g_font.tex_gpu);
        if (SUCCEEDED(hr)) {
            g_font.has_dirty = 0;
            g_font.uploads_total++;
        }
    }

    return (void *)g_font.tex_gpu;
}

float ui_font_line_height(ui_font_slot_t slot)
{
    if (slot < 0 || slot >= UI_FONT_COUNT) slot = UI_FONT_BODY;
    return (g_font.slots[slot].line_height > 0)
        ? (float)g_font.slots[slot].line_height
        : floorf(k_slot_base_px[slot] * g_font.cur_scale + 4.5f);
}

float ui_font_measure_width(ui_font_slot_t slot, const char *utf8)
{
    const char *p = utf8;
    float w = 0.0f;
    uint32_t cp;

    if (!utf8 || !utf8[0]) return 0.0f;
    while ((cp = ui_utf8_next(&p)) != 0u) {
        const ui_glyph_entry_t *g;
        if (cp == '\n' || cp == '\r') break;
        g = get_or_rasterize_glyph(slot, cp);
        if (g) w += (float)g->advance;
    }
    return w;
}

void ui_font_measure(ui_font_slot_t slot, const char *utf8, float *out_w, float *out_h)
{
    if (out_w) *out_w = ui_font_measure_width(slot, utf8);
    if (out_h) *out_h = ui_font_line_height(slot);
}

void ui_font_draw(ui_font_slot_t slot, float x, float y, uint32_t col, const char *utf8)
{
    const char *p = utf8;
    float pen_x = floorf(x + 0.5f);
    float pen_y = floorf(y + 0.5f);
    uint32_t cp;

    if (!utf8 || !utf8[0]) return;
    while ((cp = ui_utf8_next(&p)) != 0u) {
        const ui_glyph_entry_t *g;
        if (cp == '\r') continue;
        if (cp == '\n') {
            pen_x  = floorf(x + 0.5f);
            pen_y += ui_font_line_height(slot);
            continue;
        }
        g = get_or_rasterize_glyph(slot, cp);
        if (!g) continue;
        if (g->w > 0u && g->h > 0u) {
            ui_gfx_glyph_quad(pen_x + (float)g->off_x,
                              pen_y + (float)g->off_y,
                              (float)g->w,
                              (float)g->h,
                              g->u0, g->v0, g->u1, g->v1,
                              col);
        }
        pen_x += (float)g->advance;
    }
}

void ui_font_draw_clipped(ui_font_slot_t slot, float x, float y, float max_w,
                          uint32_t col, const char *utf8)
{
    const char *p = utf8;
    float pen_x = floorf(x + 0.5f);
    float pen_y = floorf(y + 0.5f);
    float full_w;
    float ell_w;
    float limit_x;
    uint32_t cp;

    if (!utf8 || !utf8[0] || max_w <= 0.0f) return;

    full_w = ui_font_measure_width(slot, utf8);
    if (full_w <= max_w) {
        ui_font_draw(slot, x, y, col, utf8);
        return;
    }

    ell_w   = ui_font_measure_width(slot, "\xE2\x80\xA6"); /* U+2026 '...' */
    limit_x = pen_x + max_w - ell_w;

    while ((cp = ui_utf8_next(&p)) != 0u) {
        const ui_glyph_entry_t *g;
        if (cp == '\n' || cp == '\r') break;
        g = get_or_rasterize_glyph(slot, cp);
        if (!g) continue;
        if (pen_x + (float)g->advance > limit_x) {
            const ui_glyph_entry_t *eg = get_or_rasterize_glyph(slot, 0x2026u);
            if (eg && eg->w > 0u && eg->h > 0u) {
                ui_gfx_glyph_quad(pen_x + (float)eg->off_x,
                                  pen_y + (float)eg->off_y,
                                  (float)eg->w,
                                  (float)eg->h,
                                  eg->u0, eg->v0, eg->u1, eg->v1,
                                  col);
            }
            break;
        }
        if (g->w > 0u && g->h > 0u) {
            ui_gfx_glyph_quad(pen_x + (float)g->off_x,
                              pen_y + (float)g->off_y,
                              (float)g->w,
                              (float)g->h,
                              g->u0, g->v0, g->u1, g->v1,
                              col);
        }
        pen_x += (float)g->advance;
    }
}

void ui_font_get_stats(ui_font_stats_t *out)
{
    if (!out) return;
    out->atlas_size    = g_font.atlas_size;
    out->glyph_count   = g_font.glyph_count;
    out->atlas_resets  = g_font.atlas_resets;
    out->shelf_y_used  = g_font.shelf_y + g_font.shelf_h;
    out->uploads_total = g_font.uploads_total;
}
