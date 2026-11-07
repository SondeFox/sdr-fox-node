// SPDX-License-Identifier: MIT OR Apache-2.0
//
// 1-bit framebuffer for 128x64 monochrome OLEDs, stored in SSD1306 page
// order: 8 pages of 128 bytes, each byte a column of 8 pixels, bit 0 on top.
// That is the layout the controller takes, so a frame goes out as-is. Plain C
// with no ESP-IDF dependency: the host tests draw into it too.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UI_FB_W 128
#define UI_FB_H 64
#define UI_FB_BYTES (UI_FB_W * UI_FB_H / 8)

typedef struct {
    uint8_t px[UI_FB_BYTES];
} ui_fb_t;

// Bitmap font: glyphs for first..last, each stored column by column with
// bytes_per_col bytes per column (bit 0 = top row), w columns per glyph.
typedef struct {
    uint8_t w, h;           // glyph cell in pixels (h <= 16)
    uint8_t advance;        // x step per character (usually w + 1)
    uint8_t line;           // y step per line
    char first, last;
    uint8_t bytes_per_col;  // 1 for h <= 8, 2 for h <= 16
    const uint8_t *data;
} ui_font_t;

void ui_fb_clear(ui_fb_t *fb);
void ui_fb_pixel(ui_fb_t *fb, int x, int y, bool on);
bool ui_fb_get(const ui_fb_t *fb, int x, int y);
void ui_fb_fill(ui_fb_t *fb, int x, int y, int w, int h, bool on);
void ui_fb_invert(ui_fb_t *fb, int x, int y, int w, int h);
void ui_fb_hline(ui_fb_t *fb, int x, int y, int w, bool on);
void ui_fb_rect(ui_fb_t *fb, int x, int y, int w, int h, bool on);
// Draws text at (x, y) = top-left, integer scale >= 1, clipped to the frame.
// Characters outside the font draw as '?'. Returns the x just past the text.
int ui_fb_text(ui_fb_t *fb, const ui_font_t *f, int x, int y, int scale, bool on, const char *s);
int ui_fb_text_width(const ui_font_t *f, int scale, const char *s);

// Binary PBM (P4) image of the frame; returns bytes written (0 if cap is too
// small). lit_white = true: lit pixels are white, so the image looks like the
// panel and a QR code on it has normal polarity; false: lit pixels are PBM
// "1" (black).
size_t ui_fb_to_pbm(const ui_fb_t *fb, uint8_t *out, size_t cap, bool lit_white);
#define UI_FB_PBM_MAX (16 + UI_FB_BYTES)
