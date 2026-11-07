// SPDX-License-Identifier: MIT OR Apache-2.0
// Gesture classifier (docs/UI.md §4, §15.1) and framebuffer primitives.
#include <stdio.h>
#include <string.h>

#include "ui_button.h"
#include "ui_fb.h"

static int failures;
#define CHECK(c)                                                           \
    do {                                                                   \
        if (!(c)) {                                                        \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++failures;                                                    \
        }                                                                  \
    } while (0)

typedef struct {
    ui_btn_t b;
    uint32_t t;
    ui_btn_event_t ev[64];
    int n;
} drv_t;

// Drives a level for ms at 10 ms samples and collects every event.
static void level(drv_t *d, bool pressed, uint32_t ms)
{
    for (const uint32_t end = d->t + ms; d->t < end; d->t += UI_BTN_SAMPLE_MS) {
        const ui_btn_event_t e = ui_btn_feed(&d->b, pressed, d->t);
        if (e != UI_BTN_NONE && d->n < 64) {
            d->ev[d->n++] = e;
        }
    }
}

static void start(drv_t *d, bool pressed)
{
    memset(d, 0, sizeof(*d));
    d->t = 1000;
    ui_btn_init(&d->b, pressed, d->t);
}

// A clean press of held ms; returns the release event (NONE if none).
static ui_btn_event_t press(drv_t *d, uint32_t held)
{
    d->n = 0;
    level(d, true, held);
    level(d, false, 600);
    if (held >= UI_BTN_STUCK_MS) {
        // DOWN, then nothing: the classifier disarmed itself.
        return d->n == 1 && d->ev[0] == UI_BTN_DOWN ? UI_BTN_NONE : (ui_btn_event_t)99;
    }
    if (d->n != 2 || d->ev[0] != UI_BTN_DOWN) {
        return (ui_btn_event_t)99;
    }
    return d->ev[1];
}

static void test_boundaries(void)
{
    static const struct {
        uint32_t held;
        ui_btn_event_t ev;
    } T[] = {
        {30, UI_BTN_SHORT},      {40, UI_BTN_SHORT},      {490, UI_BTN_SHORT},     {500, UI_BTN_TOO_SHORT},
        {790, UI_BTN_TOO_SHORT},
        {800, UI_BTN_LONG},      {3990, UI_BTN_LONG},     {4000, UI_BTN_CANCEL},   {9990, UI_BTN_CANCEL},
        {10000, UI_BTN_VLONG},   {19990, UI_BTN_VLONG},   {20000, UI_BTN_NONE},    {25000, UI_BTN_NONE},
    };
    for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); ++i) {
        drv_t d;
        start(&d, false);
        level(&d, false, 100);
        const ui_btn_event_t e = press(&d, T[i].held);
        if (e != T[i].ev) {
            fprintf(stderr, "  FAIL held %u: event %d, want %d\n", (unsigned)T[i].held, e, T[i].ev);
            ++failures;
        }
        // And the next press is classified normally.
        CHECK(press(&d, 200) == UI_BTN_SHORT);
    }
    printf("ok   button_boundaries\n");
}

static void test_bounce(void)
{
    // Bounces of 5-20 ms on both edges; the edges count from the first
    // sample of the level that stays.
    for (uint32_t bounce = 5; bounce <= 20; bounce += 5) {
        drv_t d;
        start(&d, false);
        level(&d, false, 100);
        d.n = 0;
        // Press edge: on, off for `bounce`, then on for good.
        const uint32_t on = bounce < 10 ? 10 : bounce;
        level(&d, true, on);
        level(&d, false, on);
        const uint32_t t_press = d.t;
        level(&d, true, 780);
        // Release edge: off, on for `bounce`, then off for good.
        level(&d, false, on);
        level(&d, true, on);
        const uint32_t t_release = d.t;
        level(&d, false, 600);
        CHECK(d.n == 2 && d.ev[0] == UI_BTN_DOWN);
        // held = t_release - t_press = 780 + 2 * on: TOO_SHORT up to 799, LONG from 800.
        const uint32_t held = t_release - t_press;
        CHECK(d.n == 2 && d.ev[1] == (held < 800 ? UI_BTN_TOO_SHORT : UI_BTN_LONG));
    }
    // Glitches shorter than the debounce never register, either way.
    drv_t d;
    start(&d, false);
    level(&d, false, 100);
    d.n = 0;
    for (int i = 0; i < 20; ++i) {
        level(&d, true, 20);
        level(&d, false, 40);
    }
    CHECK(d.n == 0);
    level(&d, true, 1000);
    for (int i = 0; i < 10; ++i) {
        level(&d, false, 20); // dropouts while held
        level(&d, true, 100);
    }
    level(&d, false, 100);
    CHECK(d.n == 2 && d.ev[0] == UI_BTN_DOWN && d.ev[1] == UI_BTN_LONG);
    printf("ok   button_bounce\n");
}

// UI_BTN_DEBOUNCE_MS is 3 equal samples at UI_BTN_SAMPLE_MS: the level is
// accepted on its third sample, and the edge keeps the first sample's time.
static void test_debounce_samples(void)
{
    drv_t d;
    // 2 pressed samples (20 ms): nothing at all.
    start(&d, false);
    level(&d, false, 100);
    d.n = 0;
    level(&d, true, 20);
    level(&d, false, 600);
    CHECK(d.n == 0);
    // 3 pressed samples (30 ms): DOWN on the third, then SHORT.
    d.n = 0;
    const uint32_t t_press = d.t;
    ui_btn_event_t e = UI_BTN_NONE;
    for (int i = 0; i < 3; ++i, d.t += UI_BTN_SAMPLE_MS) {
        e = ui_btn_feed(&d.b, true, d.t);
        CHECK(e == (i == 2 ? UI_BTN_DOWN : UI_BTN_NONE));
    }
    CHECK(d.b.down && d.b.down_at == t_press);
    // The release: accepted on its third sample too, timed from the first.
    for (int i = 0; i < 3; ++i, d.t += UI_BTN_SAMPLE_MS) {
        e = ui_btn_feed(&d.b, false, d.t);
        CHECK(e == (i == 2 ? UI_BTN_SHORT : UI_BTN_NONE));
    }
    // A 2-sample dropout while held is not a release.
    level(&d, false, 600);
    d.n = 0;
    level(&d, true, 300);
    level(&d, false, 20);
    level(&d, true, 600);
    level(&d, false, 600);
    CHECK(d.n == 2 && d.ev[0] == UI_BTN_DOWN && d.ev[1] == UI_BTN_LONG); // 300 + 20 + 600 ms held
    // A 3-sample dropout is one: SHORT (300 ms), then a new press.
    d.n = 0;
    level(&d, true, 300);
    level(&d, false, 30);
    level(&d, true, 150);
    level(&d, false, 600);
    CHECK(d.n == 4 && d.ev[0] == UI_BTN_DOWN && d.ev[1] == UI_BTN_SHORT && d.ev[2] == UI_BTN_DOWN &&
          d.ev[3] == UI_BTN_SHORT);
    printf("ok   button_debounce_samples (accepted on the 3rd equal sample)\n");
}

static void test_phases(void)
{
    static const struct {
        uint32_t held;
        ui_hold_phase_t ph;
        uint16_t permille;
        uint8_t secs;
    } T[] = {
        {0, UI_HOLD_NONE, 0, 0},         {490, UI_HOLD_NONE, 0, 0},      {500, UI_HOLD_BAR, 0, 0},
        {650, UI_HOLD_BAR, 500, 0},      {690, UI_HOLD_BAR, 633, 0},     {790, UI_HOLD_BAR, 966, 0},
        {800, UI_HOLD_LONG, 0, 0},       {3990, UI_HOLD_LONG, 0, 0},     {4000, UI_HOLD_CANCEL, 0, 6},
        {4010, UI_HOLD_CANCEL, 0, 6},    {5000, UI_HOLD_CANCEL, 0, 5},   {5010, UI_HOLD_CANCEL, 0, 5},
        {8990, UI_HOLD_CANCEL, 0, 2},    {9000, UI_HOLD_CANCEL, 0, 1},   {9990, UI_HOLD_CANCEL, 0, 1},
        {10000, UI_HOLD_VLONG, 0, 0},    {19990, UI_HOLD_VLONG, 0, 0},   {20000, UI_HOLD_STUCK, 0, 0},
        {24000, UI_HOLD_STUCK, 0, 0},
    };
    for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); ++i) {
        drv_t d;
        start(&d, false);
        level(&d, false, 100);
        const uint32_t t0 = d.t;
        level(&d, true, T[i].held + 10); // the sample at t0 + held is fed
        const ui_hold_t h = ui_btn_hold(&d.b, t0 + T[i].held);
        if (h.phase != T[i].ph || h.permille != T[i].permille || h.secs_left != T[i].secs) {
            fprintf(stderr, "  FAIL hold at %u: phase %d permille %u secs %u\n", (unsigned)T[i].held, h.phase,
                    h.permille, h.secs_left);
            ++failures;
        }
        if (T[i].ph != UI_HOLD_NONE || T[i].held > 0) {
            CHECK(h.phase == UI_HOLD_NONE || h.held_ms == T[i].held);
        }
    }
    // Up: no hold.
    drv_t d;
    start(&d, false);
    level(&d, false, 100);
    CHECK(ui_btn_hold(&d.b, d.t).phase == UI_HOLD_NONE);
    // The bar's last cell: permille 1000 * 299 / 300.
    level(&d, true, 800);
    CHECK(ui_btn_hold(&d.b, d.t - 1).permille == 996);
    printf("ok   button_phases\n");
}

static void test_arming(void)
{
    // Held at init: silent until released for 500 ms.
    drv_t d;
    start(&d, true);
    level(&d, true, 3000);
    CHECK(d.n == 0 && ui_btn_hold(&d.b, d.t).phase == UI_HOLD_NONE);
    level(&d, false, 400);
    level(&d, true, 200); // released only 400 ms: still disarmed
    level(&d, false, 100);
    CHECK(d.n == 0);
    level(&d, false, 500);
    CHECK(press(&d, 200) == UI_BTN_SHORT);
    // Re-arming takes 50 released samples (500 ms in a row), not 49.
    start(&d, true);
    level(&d, true, 1000);
    level(&d, false, 490);
    CHECK(!d.b.armed);
    level(&d, false, 10);
    CHECK(d.b.armed);
    CHECK(press(&d, 200) == UI_BTN_SHORT);

    // A stuck press for 25 s: nothing, then normal after 500 ms released.
    start(&d, false);
    level(&d, false, 100);
    level(&d, true, 25000);
    CHECK(d.n == 1 && d.ev[0] == UI_BTN_DOWN);
    CHECK(ui_btn_hold(&d.b, d.t).phase == UI_HOLD_STUCK);
    level(&d, false, 600);
    CHECK(d.n == 1);
    CHECK(ui_btn_hold(&d.b, d.t).phase == UI_HOLD_NONE);
    CHECK(press(&d, 1000) == UI_BTN_LONG);

    // disarm mid-press: no event for that press; the next one works.
    start(&d, false);
    level(&d, false, 100);
    d.n = 0;
    level(&d, true, 300);
    ui_btn_disarm(&d.b);
    CHECK(ui_btn_hold(&d.b, d.t).phase == UI_HOLD_NONE);
    level(&d, true, 2000);
    level(&d, false, 600);
    CHECK(d.n == 1 && d.ev[0] == UI_BTN_DOWN);
    CHECK(press(&d, 200) == UI_BTN_SHORT);
    printf("ok   button_arming\n");
}

static void test_gap(void)
{
    // A 120 ms gap in the sampling mid-press: classified by the edge times.
    drv_t d;
    start(&d, false);
    level(&d, false, 100);
    d.n = 0;
    const uint32_t t0 = d.t;
    level(&d, true, 400);
    d.t += 120; // the loop stalled
    level(&d, true, 380);
    const uint32_t t1 = d.t;
    level(&d, false, 100);
    CHECK(t1 - t0 == 900);
    CHECK(d.n == 2 && d.ev[1] == UI_BTN_LONG);
    // The gap covering the release: the edge is the first sample seen up.
    start(&d, false);
    level(&d, false, 100);
    d.n = 0;
    level(&d, true, 440);
    d.t += 120;
    level(&d, false, 100); // first up sample at 560 ms: TOO_SHORT
    CHECK(d.n == 2 && d.ev[1] == UI_BTN_TOO_SHORT);
    printf("ok   button_sampling_gap\n");
}

static void test_fb(void)
{
    static const uint8_t box[] = {0x7f, 0x41, 0x41, 0x41, 0x7f}; // 5x7 "box" glyph
    const ui_font_t f = {.w = 5, .h = 7, .advance = 6, .line = 8, .first = '?', .last = '?',
                         .bytes_per_col = 1, .data = box};
    ui_fb_t fb;
    ui_fb_clear(&fb);
    ui_fb_pixel(&fb, 0, 0, true);
    ui_fb_pixel(&fb, 127, 63, true);
    ui_fb_pixel(&fb, 128, 0, true); // clipped
    CHECK(fb.px[0] == 0x01 && fb.px[7 * 128 + 127] == 0x80);
    int x = ui_fb_text(&fb, &f, 10, 9, 1, true, "??");
    CHECK(x == 22);
    CHECK(ui_fb_get(&fb, 10, 9) && ui_fb_get(&fb, 10, 15) && !ui_fb_get(&fb, 11, 10));
    CHECK(ui_fb_text_width(&f, 2, "??") == 22);
    uint8_t pbm[UI_FB_PBM_MAX];
    size_t n = ui_fb_to_pbm(&fb, pbm, sizeof(pbm), false);
    CHECK(n == 10 + UI_FB_BYTES && !memcmp(pbm, "P4\n128 64\n", 10));
    CHECK(pbm[10] == 0x80); // pixel (0,0) is the MSB of the first byte, lit = black
    // lit_white: lit pixels are PBM white (bit 0), dark ones black.
    n = ui_fb_to_pbm(&fb, pbm, sizeof(pbm), true);
    CHECK(n == 10 + UI_FB_BYTES);
    CHECK(pbm[10] == 0x7f && pbm[11] == 0xff);
    CHECK(ui_fb_to_pbm(&fb, pbm, 100, true) == 0); // too small
    ui_fb_invert(&fb, 0, 0, 128, 64);
    CHECK(!ui_fb_get(&fb, 0, 0) && ui_fb_get(&fb, 1, 0));
    printf("ok   fb_primitives\n");
}

int main(void)
{
    test_boundaries();
    test_bounce();
    test_debounce_samples();
    test_phases();
    test_arming();
    test_gap();
    test_fb();
    if (failures) {
        printf("FAILED (%d)\n", failures);
        return 1;
    }
    printf("PASSED (0 failures)\n");
    return 0;
}
