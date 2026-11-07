// SPDX-License-Identifier: MIT OR Apache-2.0
#include "ui_fb.h"

#include <stdio.h>
#include <string.h>

void ui_fb_clear(ui_fb_t *fb)
{
    memset(fb->px, 0, sizeof(fb->px));
}

void ui_fb_pixel(ui_fb_t *fb, int x, int y, bool on)
{
    if ((unsigned)x >= UI_FB_W || (unsigned)y >= UI_FB_H) {
        return;
    }
    uint8_t *b = &fb->px[(y >> 3) * UI_FB_W + x];
    const uint8_t m = (uint8_t)(1u << (y & 7));
    *b = on ? (uint8_t)(*b | m) : (uint8_t)(*b & ~m);
}

bool ui_fb_get(const ui_fb_t *fb, int x, int y)
{
    if ((unsigned)x >= UI_FB_W || (unsigned)y >= UI_FB_H) {
        return false;
    }
    return (fb->px[(y >> 3) * UI_FB_W + x] >> (y & 7)) & 1u;
}

void ui_fb_fill(ui_fb_t *fb, int x, int y, int w, int h, bool on)
{
    for (int yy = y; yy < y + h; ++yy) {
        for (int xx = x; xx < x + w; ++xx) {
            ui_fb_pixel(fb, xx, yy, on);
        }
    }
}

void ui_fb_invert(ui_fb_t *fb, int x, int y, int w, int h)
{
    for (int yy = y; yy < y + h; ++yy) {
        for (int xx = x; xx < x + w; ++xx) {
            ui_fb_pixel(fb, xx, yy, !ui_fb_get(fb, xx, yy));
        }
    }
}

void ui_fb_hline(ui_fb_t *fb, int x, int y, int w, bool on)
{
    ui_fb_fill(fb, x, y, w, 1, on);
}

void ui_fb_rect(ui_fb_t *fb, int x, int y, int w, int h, bool on)
{
    ui_fb_fill(fb, x, y, w, 1, on);
    ui_fb_fill(fb, x, y + h - 1, w, 1, on);
    ui_fb_fill(fb, x, y, 1, h, on);
    ui_fb_fill(fb, x + w - 1, y, 1, h, on);
}

static const uint8_t *glyph(const ui_font_t *f, char c)
{
    if (c < f->first || c > f->last) {
        c = (f->first <= '?' && '?' <= f->last) ? '?' : f->first;
    }
    return f->data + (size_t)(c - f->first) * f->w * f->bytes_per_col;
}

int ui_fb_text(ui_fb_t *fb, const ui_font_t *f, int x, int y, int scale, bool on, const char *s)
{
    if (scale < 1) {
        scale = 1;
    }
    for (; *s; ++s) {
        const uint8_t *g = glyph(f, *s);
        for (int col = 0; col < f->w; ++col) {
            uint32_t bits = 0;
            for (int k = 0; k < f->bytes_per_col; ++k) {
                bits |= (uint32_t)g[col * f->bytes_per_col + k] << (8 * k);
            }
            for (int row = 0; row < f->h; ++row) {
                if ((bits >> row) & 1u) {
                    ui_fb_fill(fb, x + col * scale, y + row * scale, scale, scale, on);
                }
            }
        }
        x += f->advance * scale;
    }
    return x;
}

int ui_fb_text_width(const ui_font_t *f, int scale, const char *s)
{
    const int n = (int)strlen(s);
    if (n == 0) {
        return 0;
    }
    // The last glyph needs only its own width, not the gap after it.
    return ((n - 1) * f->advance + f->w) * (scale < 1 ? 1 : scale);
}

size_t ui_fb_to_pbm(const ui_fb_t *fb, uint8_t *out, size_t cap, bool lit_white)
{
    char hdr[16];
    const int hl = snprintf(hdr, sizeof(hdr), "P4\n%d %d\n", UI_FB_W, UI_FB_H);
    const size_t need = (size_t)hl + UI_FB_BYTES;
    if (hl <= 0 || cap < need) {
        return 0;
    }
    memcpy(out, hdr, (size_t)hl);
    uint8_t *p = out + hl;
    for (int y = 0; y < UI_FB_H; ++y) {
        for (int xb = 0; xb < UI_FB_W / 8; ++xb) {
            uint8_t v = 0;
            for (int i = 0; i < 8; ++i) {
                const bool lit = ui_fb_get(fb, xb * 8 + i, y);
                v = (uint8_t)((v << 1) | ((lit != lit_white) ? 1u : 0u));
            }
            *p++ = v;
        }
    }
    return need;
}
