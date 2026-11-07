// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Draws a ui_screen_t into the canonical (unshifted) frame (docs/UI.md §5):
// 6x8 text cells in misc-fixed 5x7, one centred misc-fixed 9x15 large line,
// inverted rows and cells, solid bar cells and the JOIN QR code.
#include "ui_raster.h"

#include <string.h>

#include "fonts/font5x7.h"
#include "fonts/font9x15.h"
#include "qrcodegen.h"

static const ui_font_t UI_FONT_SMALL = {5, 7, 6, 8, ' ', '~', 1, font5x7};
static const ui_font_t UI_FONT_LARGE = {9, 15, 9, 16, ' ', '~', 2, font9x15};

#define UI_TEXT_W 126  // 21 cells; x 126-127 are the pixel-shift margin
#define UI_QR_FIELD_W 65 // x 0-64 lit; x 65 is the dark gap before column 11
#define UI_GROUP_GAP 4

_Static_assert(sizeof(((ui_qr_cache_t *)0)->qr) == qrcodegen_BUFFER_LEN_FOR_VERSION(9), "QR buffer");

static void draw_big(const ui_screen_t *s, ui_fb_t *fb)
{
    const ui_font_t *f = &UI_FONT_LARGE;
    const int y = 8 * s->big_row;
    int n = 0;
    while (n < (int)sizeof(s->big) - 1 && s->big[n]) {
        ++n;
    }
    if (s->big_grouped && n == 12) {
        const int w = 12 * f->advance + 2 * UI_GROUP_GAP; // 116
        int x = (UI_TEXT_W - w) / 2;                       // 5
        for (int g = 0; g < 3; ++g) {
            char part[5];
            memcpy(part, s->big + 4 * g, 4);
            part[4] = '\0';
            x = ui_fb_text(fb, f, x, y, 1, true, part) + UI_GROUP_GAP;
        }
        return;
    }
    char text[15];
    memcpy(text, s->big, (size_t)n);
    text[n] = '\0';
    const int w = ui_fb_text_width(f, 1, text);
    ui_fb_text(fb, f, (UI_TEXT_W - w) / 2, y, 1, true, text);
}

static void encode_qr(const char *payload, ui_qr_cache_t *qc)
{
    memcpy(qc->payload, payload, sizeof(qc->payload));
    qc->payload[sizeof(qc->payload) - 1] = '\0';
    qc->ok = qc->payload[0] && qrcodegen_encodeText(qc->payload, qc->tmp, qc->qr, qrcodegen_Ecc_LOW, 1, 9,
                                                    qrcodegen_Mask_AUTO, true);
    qc->version = qc->scale = qc->x = qc->y = 0;
    if (!qc->ok) {
        return;
    }
    const int n = qrcodegen_getSize(qc->qr);
    qc->version = (n - 17) / 4;
    if (n <= 29) {
        // 2x; module edges on even rows, so the yellow/blue seam (15/16) falls between modules.
        qc->scale = 2;
        qc->x = (UI_QR_FIELD_W - 2 * n) / 2;
        qc->y = ((UI_FB_H - 2 * n) / 2) & ~1;
    } else {
        qc->scale = 1;
        qc->x = (UI_QR_FIELD_W - n) / 2;
        qc->y = (UI_FB_H - n) / 2;
    }
}

static void draw_qr(const ui_screen_t *s, ui_qr_cache_t *qc, ui_fb_t *fb)
{
    // Normal polarity: a lit field with unlit (dark) modules.
    ui_fb_fill(fb, 0, 0, UI_QR_FIELD_W, UI_FB_H, true);
    ui_fb_fill(fb, UI_QR_FIELD_W, 0, 1, UI_FB_H, false);
    if (strncmp(qc->payload, s->qr_payload, sizeof(qc->payload)) != 0) {
        encode_qr(s->qr_payload, qc);
    }
    if (!qc->ok) {
        ui_fb_fill(fb, 0, 0, UI_QR_FIELD_W, UI_FB_H, false); // never a lit blob without a code
        return;
    }
    const int n = qrcodegen_getSize(qc->qr);
    for (int j = 0; j < n; ++j) {
        for (int i = 0; i < n; ++i) {
            if (qrcodegen_getModule(qc->qr, i, j)) {
                ui_fb_fill(fb, qc->x + qc->scale * i, qc->y + qc->scale * j, qc->scale, qc->scale, false);
            }
        }
    }
}

void ui_raster(const ui_screen_t *s, ui_qr_cache_t *qc, ui_fb_t *fb)
{
    ui_fb_clear(fb);
    const ui_font_t *f = &UI_FONT_SMALL;
    for (int r = 0; r < 8; ++r) {
        if (s->big_row >= 0 && (r == s->big_row || r == s->big_row + 1)) {
            continue;
        }
        for (int c = 0; c < 21; ++c) {
            if (s->qr && c <= 10) {
                continue;
            }
            const char ch = s->row[r][c];
            if (ch == UI_SOLID_CELL) {
                ui_fb_fill(fb, 6 * c, 8 * r, f->w, f->h, true);
            } else if (ch != ' ' && ch != '\0') {
                const char one[2] = {ch, '\0'};
                ui_fb_text(fb, f, 6 * c, 8 * r, 1, true, one);
            }
        }
    }
    if (s->big_row >= 0 && s->big_row <= 6) {
        draw_big(s, fb);
    }
    for (int r = 0; r < 8; ++r) {
        if (s->inv_rows & (1u << r)) {
            ui_fb_invert(fb, 0, 8 * r, UI_TEXT_W, 8);
            continue;
        }
        for (int c = 0; c < 21; ++c) {
            if (s->inv_cells[r] & (1u << c)) {
                ui_fb_invert(fb, 6 * c, 8 * r, 6, 8);
            }
        }
    }
    if (s->qr) {
        draw_qr(s, qc, fb);
    }
}
