// SPDX-License-Identifier: MIT OR Apache-2.0
//
// UI state machine: scripted scenarios (docs/UI.md §15.4), the password
// generator, and the properties of §15.5 (exhaustive gesture search to depth 8
// over 4 model variants, and the seeded monkey through the real classifier).
// The scenarios run three times (from 0 ms, then from 20 s and from 1.5 s
// below the uint32 millisecond wrap), the search twice (0 ms and 20 s below).
//   test_ui              scenarios, search, 5000 monkey timelines
//   test_ui --soak       100000 monkey timelines
//   test_ui --monkey N   N monkey timelines only
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "settings_rules.h"
#include "ui.h"
#include "ui_button.h"
#include "ui_view.h"
#include "ui_wifi.h"

#include "ui_fixtures.h"

static int failures;
#define CHECK(c)                                                           \
    do {                                                                   \
        if (!(c)) {                                                        \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++failures;                                                    \
        }                                                                  \
    } while (0)

static ui_t U;
static long AFTER_WRAP; // state checks made once the clock had wrapped (passes near it)

static bool is(const ui_t *u, const char *name)
{
    AFTER_WRAP += fx_now < fx_t0; // fx_t0 is just below the wrap in those passes
    if (strcmp(ui_state_name(u), name) != 0) {
        fprintf(stderr, "    state %s, want %s\n", ui_state_name(u), name);
        return false;
    }
    return true;
}

static void view(const ui_t *u, ui_screen_t *s)
{
    ui_view(u, fx_no_hold(), fx_now, s);
}

static bool row_is(const ui_t *u, int r, const char *text)
{
    ui_screen_t s;
    view(u, &s);
    char want[22];
    snprintf(want, sizeof(want), "%-21s", text);
    if (strcmp(s.row[r], want) != 0) {
        fprintf(stderr, "    row %d '%s', want '%s'\n", r, s.row[r], want);
        return false;
    }
    return true;
}

// Plays gestures: s tap, l hold, t too short, c cancel, v recovery hold,
// w 31 s of ticks. Effects run at once with success; returns their count.
static int play(ui_t *u, const char *g, ui_fx_t *fxs, int cap)
{
    int n = 0;
    for (; *g; ++g) {
        switch (*g) {
        case 's':
            fx_ev(u, UI_BTN_SHORT);
            break;
        case 'l':
            fx_ev(u, UI_BTN_LONG);
            break;
        case 't':
            fx_ev(u, UI_BTN_TOO_SHORT);
            break;
        case 'c':
            fx_ev(u, UI_BTN_CANCEL);
            break;
        case 'v':
            fx_ev(u, UI_BTN_VLONG);
            break;
        case 'w':
            for (int i = 0; i < 31; ++i) {
                fx_now += 1000;
                ui_tick(u, fx_now);
            }
            break;
        default:
            continue;
        }
        ui_fx_t fx;
        if (ui_take_fx(u, &fx)) {
            if (n < cap) {
                fxs[n] = fx;
            }
            ++n;
            fx_now += 50;
            ui_fx_done(u, true, NULL, fx_now);
        }
    }
    return n;
}

static void wait_ms(ui_t *u, uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += 100) {
        fx_now += 100;
        ui_tick(u, fx_now);
    }
}

// ---------------------------------------------------------------- held presses

// I7 (docs/UI.md §8.8): a release is consumed by the state its DOWN arrived
// in. If that state is gone by the release (a note or toast timed out, BOOT
// ended, an effect finished, a model change closed a prompt or hid a page),
// the release changes nothing and emits nothing, unless it opens RECOVERY.
// Checked by the scenario presses below, the search's gestures and the monkey.

typedef struct {
    uint8_t st, page, menu, confirm_kind, edit_kind, msg_id;
    uint32_t t_enter; // a state entered again since counts as gone too
} mark_t;

static mark_t press_mark(const ui_t *u)
{
    const mark_t k = {u->st, u->page, u->menu, u->confirm_kind, u->edit_kind, u->msg_id, u->t_enter};
    return k;
}

static bool press_gone(const mark_t *k, const ui_t *u)
{
    const mark_t n = press_mark(u);
    return k->st != n.st || k->page != n.page || k->menu != n.menu || k->confirm_kind != n.confirm_kind ||
           k->edit_kind != n.edit_kind || k->msg_id != n.msg_id || k->t_enter != n.t_enter;
}

// Everything a release could change.
static bool same_after(const ui_t *a, const ui_t *b)
{
    return a->st == b->st && a->page == b->page && a->origin == b->origin && a->menu == b->menu &&
           a->cursor == b->cursor && a->taps == b->taps && a->edit_kind == b->edit_kind &&
           a->edit_val == b->edit_val && a->confirm_kind == b->confirm_kind && a->ccur == b->ccur &&
           a->msg_id == b->msg_id && a->msg_until == b->msg_until && a->msg_next_st == b->msg_next_st &&
           a->screen_on == b->screen_on && a->fx_pending == b->fx_pending && a->fx_taken == b->fx_taken &&
           a->event_until == b->event_until && !strcmp(a->event_text, b->event_text) &&
           !memcmp(a->cand, b->cand, sizeof(a->cand));
}

static long I7_N; // releases that came after the state their press began in

static void i7_check(bool gone, const ui_t *pre, const ui_t *post, ui_btn_event_t ev, const char *who)
{
    if (!gone || post->st == UI_ST_RECOVERY) {
        return;
    }
    ++I7_N;
    if (post->fx_pending || !same_after(pre, post)) {
        fprintf(stderr, "  FAIL I7 (%s): release %d after its state was gone acted: %s -> %s%s\n", who, ev,
                ui_state_name(pre), ui_state_name(post), post->fx_pending ? ", with an effect" : "");
        ++failures;
    }
}

static mark_t PM; // the press under way in the scenarios
static uint32_t P_DOWN;

static void press_down(ui_t *u)
{
    ui_event(u, UI_BTN_DOWN, fx_now);
    PM = press_mark(u);
    P_DOWN = fx_now;
}

// Holds until held_ms after the DOWN, ticking every 10 ms as the firmware does.
static void press_hold_to(ui_t *u, uint32_t held_ms)
{
    while (fx_now - P_DOWN < held_ms) {
        fx_now += UI_BTN_SAMPLE_MS;
        ui_tick(u, fx_now);
    }
}

// The release: checks I7, runs an effect with success (like play()), then a
// 20 ms tick. Returns the number of effects.
static int press_up(ui_t *u, ui_btn_event_t ev, ui_fx_t *fx)
{
    static ui_t pre;
    pre = *u;
    const bool gone = press_gone(&PM, u);
    ui_event(u, ev, fx_now);
    i7_check(gone, &pre, u, ev, "scenario");
    int n = 0;
    ui_fx_t f;
    if (ui_take_fx(u, &f)) {
        if (fx) {
            *fx = f;
        }
        n = 1;
        fx_now += 50;
        ui_fx_done(u, true, NULL, fx_now);
    }
    fx_now += 20;
    ui_tick(u, fx_now);
    return n;
}

// A whole gesture held for its fx_hold_ms() length, ticking every 10 ms.
static int hold_ev(ui_t *u, ui_btn_event_t ev, ui_fx_t *fx)
{
    press_down(u);
    press_hold_to(u, fx_hold_ms(ev));
    return press_up(u, ev, fx);
}

static bool row1_is(const ui_t *u, uint32_t held_ms, const char *text, bool inv)
{
    ui_screen_t s;
    ui_view(u, fx_hold_at(held_ms), fx_now, &s);
    char want[22];
    snprintf(want, sizeof(want), "%-21s", text);
    if (strcmp(s.row[1], want) != 0 || !!(s.inv_rows & 2u) != inv) {
        fprintf(stderr, "    row 1 at %u ms '%s'%s, want '%s'%s\n", (unsigned)held_ms, s.row[1],
                (s.inv_rows & 2u) ? " inv" : "", want, inv ? " inv" : "");
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- scenarios

static void test_carousel(void)
{
    ui_model_t m = fx_base();
    fx_start(&U, &m);
    CHECK(is(&U, "page:home"));
    static const char *const ORDER[] = {"page:wifi", "page:qr", "page:usb", "page:radio", "page:node", "page:home"};
    for (int i = 0; i < 6; ++i) {
        fx_ev(&U, UI_BTN_SHORT);
        CHECK(is(&U, ORDER[i]));
    }
    // AP down: no QR page.
    m = fx_base();
    fx_ap_off(&m);
    fx_start(&U, &m);
    static const char *const NOQR[] = {"page:wifi", "page:usb", "page:radio", "page:node", "page:home"};
    for (int i = 0; i < 5; ++i) {
        fx_ev(&U, UI_BTN_SHORT);
        CHECK(is(&U, NOQR[i]));
    }
    // No OTG: no USB page and no Wi-Fi AP item.
    m = fx_base();
    m.has_usb_otg = false;
    m.usb_net_running = m.usb_host = false;
    m.ap_forced = true;
    fx_start(&U, &m);
    static const char *const NOUSB[] = {"page:wifi", "page:qr", "page:radio", "page:node", "page:home"};
    for (int i = 0; i < 5; ++i) {
        fx_ev(&U, UI_BTN_SHORT);
        CHECK(is(&U, NOUSB[i]));
    }
    fx_ev(&U, UI_BTN_SHORT);
    fx_ev(&U, UI_BTN_LONG);
    CHECK(is(&U, "menu:wifi"));
    ui_info_t info;
    ui_get_info(&U, &info);
    CHECK(info.n_items == 3 && !strcmp(info.items[0], "New password") && !strcmp(info.items[1], "Channel") &&
          !strcmp(info.items[2], "Back"));
    // QR disappearing while shown: back to WI-FI.
    m = fx_base();
    fx_start(&U, &m);
    fx_taps(&U, 2);
    CHECK(is(&U, "page:qr"));
    m.ap_up = false;
    ui_set_model(&U, &m, fx_now);
    CHECK(is(&U, "page:wifi"));
    // The one-boot serial boot starts on USB; BOOT lasts 1-5 s.
    m = fx_base();
    m.usb_serial_once = true;
    m.usb_net_running = false;
    fx_start(&U, &m);
    CHECK(is(&U, "page:usb"));
    const uint32_t t0 = fx_t0;
    ui_init(&U, fx_rand32, t0);
    ui_tick(&U, t0 + 4990);
    CHECK(is(&U, "boot"));
    ui_tick(&U, t0 + 5000);
    CHECK(is(&U, "page:home"));
    ui_init(&U, fx_rand32, t0);
    ui_set_model(&U, &m, t0 + 100);
    ui_tick(&U, t0 + 990);
    ui_event(&U, UI_BTN_DOWN, t0 + 995);
    ui_event(&U, UI_BTN_LONG, t0 + 999); // input during BOOT is dropped
    CHECK(is(&U, "boot"));
    ui_tick(&U, t0 + 1000);
    CHECK(is(&U, "page:usb"));
    printf("ok   carousel\n");
}

static void test_screen_off_wake(void)
{
    ui_model_t m = fx_base();
    fx_start(&U, &m);
    fx_ev(&U, UI_BTN_LONG);
    CHECK(is(&U, "off") && !ui_screen_on(&U));
    // The next press wakes and is swallowed: a tap does not move on.
    fx_ev(&U, UI_BTN_SHORT);
    CHECK(is(&U, "page:home") && ui_screen_on(&U));
    fx_ev(&U, UI_BTN_SHORT);
    CHECK(is(&U, "page:wifi"));
    // A swallowed hold does not turn it off again, and shows nothing until 4 s.
    fx_ev(&U, UI_BTN_SHORT);
    fx_ev(&U, UI_BTN_SHORT);
    fx_ev(&U, UI_BTN_SHORT);
    fx_ev(&U, UI_BTN_SHORT);
    fx_ev(&U, UI_BTN_SHORT);
    CHECK(is(&U, "page:home"));
    fx_ev(&U, UI_BTN_LONG);
    CHECK(is(&U, "off"));
    ui_event(&U, UI_BTN_DOWN, fx_now);
    CHECK(is(&U, "page:home") && U.swallow);
    ui_screen_t s;
    ui_view(&U, fx_hold_at(1200), fx_now, &s);
    CHECK(!strcmp(s.row[1], "tap:next hold:scr off") && !(s.inv_rows & 2));
    ui_view(&U, fx_hold_at(5000), fx_now, &s);
    CHECK(!strcmp(s.row[1], "let go: cancel  rec 5"));
    fx_now += 1200;
    ui_event(&U, UI_BTN_LONG, fx_now);
    CHECK(is(&U, "page:home") && ui_screen_on(&U) && !U.swallow);
    // A waking press that never releases (stuck: no event) leaves nothing
    // behind: the next press is not swallowed.
    fx_ev(&U, UI_BTN_LONG);
    CHECK(is(&U, "off"));
    ui_event(&U, UI_BTN_DOWN, fx_now);
    CHECK(U.swallow);
    fx_now += 25000;
    ui_tick(&U, fx_now);
    ui_event(&U, UI_BTN_DOWN, fx_now);
    fx_now += 150;
    ui_event(&U, UI_BTN_SHORT, fx_now);
    CHECK(is(&U, "page:wifi"));
    fx_taps(&U, 5);
    CHECK(is(&U, "page:home"));
    // VLONG still opens Recovery from OFF (blind recovery).
    fx_ev(&U, UI_BTN_LONG);
    CHECK(is(&U, "off"));
    ui_fx_t fx[4];
    CHECK(play(&U, "v", fx, 4) == 0);
    CHECK(is(&U, "recovery") && ui_screen_on(&U));
    CHECK(play(&U, "l", fx, 4) == 1 && fx[0].kind == UI_FX_RECOVER_LINKS);
    CHECK(is(&U, "note:links_on"));
    // Dimmed is not off: a press undims and is not swallowed.
    m = fx_base();
    m.screen_off = 0;
    fx_start(&U, &m);
    wait_ms(&U, 30000);
    CHECK(ui_dimmed(&U) && ui_screen_on(&U));
    fx_ev(&U, UI_BTN_SHORT);
    CHECK(is(&U, "page:wifi") && !ui_dimmed(&U));
    printf("ok   screen_off_wake\n");
}

static void test_wifi_off(void)
{
    ui_fx_t fx[4];
    // Allowed while the USB network device runs.
    ui_model_t m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "slsl", fx, 4) == 0);
    CHECK(is(&U, "confirm:wifi_off"));
    CHECK(play(&U, "l", fx, 4) == 0); // a hold with no tap: Cancel
    CHECK(is(&U, "menu:wifi") && U.cursor == 1);
    CHECK(play(&U, "lsl", fx, 4) == 1 && fx[0].kind == UI_FX_SET_AP && fx[0].arg == 0);
    CHECK(is(&U, "toast:wifi_off"));
    CHECK(row_is(&U, 3, "Wi-Fi is off.") && row_is(&U, 0, "WI-FI SETUP"));
    wait_ms(&U, 1600);
    CHECK(is(&U, "menu:wifi"));
    // Press counts (§7.10): tap, hold, tap, hold, tap, hold.
    fx_start(&U, &m);
    CHECK(play(&U, "slslsl", fx, 4) == 1 && fx[0].kind == UI_FX_SET_AP && fx[0].arg == 0);

    // Refused: saved mode serial.
    m = fx_base();
    fx_usb_serial(&m);
    fx_start(&U, &m);
    CHECK(play(&U, "slsl", fx, 4) == 0);
    CHECK(is(&U, "note:cant_wifi_off") && U.msg_id == UI_MSG_CANT_WIFI_OFF_SERIAL);
    CHECK(row_is(&U, 4, "port is set to serial"));
    CHECK(play(&U, "s", fx, 4) == 0 && is(&U, "menu:wifi"));
    // Saved serial while the network device still runs (pending): refused too.
    m = fx_base();
    m.usb_mode = USB_MODE_SERIAL;
    fx_start(&U, &m);
    CHECK(play(&U, "slsl", fx, 4) == 0 && U.msg_id == UI_MSG_CANT_WIFI_OFF_SERIAL);
    // Serial-once boot and failed start: the network device does not run.
    for (int k = 0; k < 2; ++k) {
        m = fx_base();
        fx_no_client(&m);
        m.usb_net_running = m.usb_host = false;
        m.ap_forced = true;
        if (k) {
            m.usb_failed = true;
        } else {
            m.usb_serial_once = true;
        }
        fx_start(&U, &m);
        if (k) {
            fx_ev(&U, UI_BTN_SHORT);
        } else {
            CHECK(is(&U, "page:usb"));
            fx_taps(&U, 4); // USB -> RADIO -> NODE -> HOME -> WI-FI
        }
        CHECK(is(&U, "page:wifi"));
        CHECK(play(&U, "lsl", fx, 4) == 0);
        CHECK(is(&U, "note:cant_wifi_off") && U.msg_id == UI_MSG_CANT_WIFI_OFF_NOUSB);
        CHECK(row_is(&U, 3, "network link: USB is"));
        wait_ms(&U, 4100);
        CHECK(is(&U, "menu:wifi"));
    }
    // The rule is checked again on the confirmation: the web switched USB to
    // serial while it was open.
    m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "slsls", fx, 4) == 0 && is(&U, "confirm:wifi_off"));
    m.usb_mode = USB_MODE_SERIAL;
    ui_set_model(&U, &m, fx_now);
    CHECK(play(&U, "l", fx, 4) == 0 && is(&U, "note:cant_wifi_off"));
    // Without OTG there is no Wi-Fi AP item at all (covered in carousel).
    printf("ok   wifi_off\n");
}

static void test_wifi_on(void)
{
    ui_fx_t fx[4];
    ui_model_t m = fx_base();
    fx_ap_off(&m);
    fx_start(&U, &m);
    CHECK(play(&U, "sl", fx, 4) == 0 && is(&U, "menu:wifi") && U.cursor == 1);
    CHECK(row_is(&U, 7, "on: applies now"));
    CHECK(play(&U, "l", fx, 4) == 1 && fx[0].kind == UI_FX_SET_AP && fx[0].arg == 1);
    CHECK(is(&U, "toast:wifi_on") && row_is(&U, 4, FX_SSID));
    // Forced: a hold keeps it on.
    m = fx_base();
    fx_usb_serial(&m);
    m.ap_enabled = 0;
    fx_start(&U, &m);
    CHECK(play(&U, "sl", fx, 4) == 0 && U.cursor == 0); // the AP is up (forced)
    CHECK(play(&U, "s", fx, 4) == 0 && row_is(&U, 3, ">Wi-Fi AP      forced"));
    CHECK(row_is(&U, 7, "forced on: hold=keep"));
    CHECK(play(&U, "l", fx, 4) == 1 && fx[0].kind == UI_FX_SET_AP && fx[0].arg == 1);
    printf("ok   wifi_on\n");
}

static void test_channel(void)
{
    ui_fx_t fx[4];
    ui_model_t m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "slssl", fx, 4) == 0 && is(&U, "edit:channel") && U.edit_val == 6);
    CHECK(row_is(&U, 5, "now 6 - hold: keep"));
    CHECK(play(&U, "l", fx, 4) == 0 && is(&U, "menu:wifi") && U.cursor == 2); // no tap: nothing
    CHECK(play(&U, "ls", fx, 4) == 0 && U.edit_val == 11);
    ui_screen_t s;
    ui_view(&U, fx_hold_at(1200), fx_now, &s);
    CHECK(!strcmp(s.row[1], "let go: set ch 11    "));
    CHECK(play(&U, "l", fx, 4) == 1 && fx[0].kind == UI_FX_SET_CHANNEL && fx[0].arg == 11);
    CHECK(is(&U, "toast:channel") && row_is(&U, 3, "channel 11") && row_is(&U, 4, "phones rejoin"));
    wait_ms(&U, 1600);
    CHECK(is(&U, "menu:wifi") && row_is(&U, 4, ">Channel           11"));
    // Press counts: tap, hold, tap, tap, hold, tap, hold.
    m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "slsslsl", fx, 4) == 1 && fx[0].kind == UI_FX_SET_CHANNEL && fx[0].arg == 11);
    // From 3 (set from the web): ascending, 3 -> 6 -> 11 -> 1 -> 3.
    m = fx_base();
    m.ap_channel = 3;
    fx_start(&U, &m);
    CHECK(play(&U, "slssl", fx, 4) == 0 && U.edit_val == 3 && row_is(&U, 5, "now 3 - hold: keep"));
    static const uint8_t ORDER[] = {6, 11, 1, 3, 6};
    for (int i = 0; i < 5; ++i) {
        play(&U, "s", fx, 4);
        CHECK(U.edit_val == ORDER[i]);
    }
    CHECK(play(&U, "l", fx, 4) == 1 && fx[0].kind == UI_FX_SET_CHANNEL && fx[0].arg == 6);
    // 12 and 13 are never offered (the IDF's default country refuses them).
    // A model still saying 13 (settings_migrate() moves it to the default
    // channel) opens on it, keeps it on a hold, and leaves it for good.
    for (int ch = 12; ch <= 13; ++ch) {
        m = fx_base();
        m.ap_channel = (uint8_t)ch;
        fx_start(&U, &m);
        CHECK(play(&U, "slssl", fx, 4) == 0 && U.edit_val == ch);
        CHECK(play(&U, "l", fx, 4) == 0 && is(&U, "menu:wifi"));
        CHECK(play(&U, "l", fx, 4) == 0 && is(&U, "edit:channel"));
        static const uint8_t FROM13[] = {1, 6, 11, 1, 6, 11, 1};
        for (int i = 0; i < 7; ++i) {
            play(&U, "s", fx, 4);
            CHECK(U.edit_val == FROM13[i]);
        }
        CHECK(play(&U, "l", fx, 4) == 1 && fx[0].kind == UI_FX_SET_CHANNEL && fx[0].arg == 1);
    }
    // Every saved channel 0-255: taps visit only 1-11, and the saved one again
    // only if it is one of them.
    for (int cur = 0; cur <= 255; ++cur) {
        m = fx_base();
        m.ap_channel = (uint8_t)cur;
        fx_start(&U, &m);
        play(&U, "slssl", fx, 4);
        CHECK(is(&U, "edit:channel"));
        bool cur_seen = false;
        for (int i = 0; i < 8; ++i) {
            play(&U, "s", fx, 4);
            CHECK(U.edit_val >= 1 && U.edit_val <= 11);
            cur_seen |= U.edit_val == cur;
        }
        CHECK(cur_seen == (cur >= 1 && cur <= 11));
    }
    // Screen timeout order 60 s -> 5 min -> never -> 30 s -> 60 s.
    m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "ssssslsl", fx, 4) == 0 && is(&U, "edit:screen") && U.edit_val == 6);
    static const uint8_t SCR[] = {30, 0, 3, 6};
    for (int i = 0; i < 4; ++i) {
        play(&U, "s", fx, 4);
        CHECK(U.edit_val == SCR[i]);
    }
    CHECK(play(&U, "sl", fx, 4) == 1 && fx[0].kind == UI_FX_SET_SCREEN && fx[0].arg == 30);
    CHECK(is(&U, "toast:screen") && row_is(&U, 4, "5 min"));
    printf("ok   channel_and_screen\n");
}

static void test_newpass(void)
{
    ui_fx_t fx[4];
    ui_model_t m = fx_base();
    m.screen_off = 0; // keep the screen on for the 60 s QR timeout
    fx_start(&U, &m);
    CHECK(play(&U, "sll", fx, 4) == 0 && is(&U, "newpass"));
    CHECK(!strcmp(U.cand, FX_GEN_PASS) && U.ccur == 0);
    ui_screen_t s;
    view(&U, &s);
    CHECK(s.big_grouped && !strcmp(s.big, FX_GEN_PASS) && !strcmp(s.row[3], "k7mq x3vd 9tfa       "));
    CHECK(play(&U, "l", fx, 4) == 0 && is(&U, "menu:wifi")); // Cancel is the default
    CHECK(U.cand[0] == '\0');                                // the candidate is dropped
    // Each entry gives a fresh candidate.
    CHECK(play(&U, "l", fx, 4) == 0 && is(&U, "newpass"));
    char second[13];
    memcpy(second, U.cand, sizeof(second));
    CHECK(strcmp(second, FX_GEN_PASS) != 0 && ui_wifi_pass_generated(second));
    CHECK(play(&U, "s", fx, 4) == 0 && U.ccur == 1);
    ui_view(&U, fx_hold_at(1200), fx_now, &s);
    CHECK(!strcmp(s.row[1], "let go: use password "));
    CHECK(play(&U, "l", fx, 4) == 1 && fx[0].kind == UI_FX_SET_PASS && !strcmp(fx[0].pass, second));
    CHECK(is(&U, "page:qr") && !strcmp(U.m.pass, second));
    // QR returns to WI-FI after 60 s from there.
    wait_ms(&U, 59800);
    CHECK(is(&U, "page:qr"));
    wait_ms(&U, 300);
    CHECK(is(&U, "page:wifi"));
    // Press counts: tap, hold, hold, tap, hold.
    m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "sllsl", fx, 4) == 1 && fx[0].kind == UI_FX_SET_PASS && !strcmp(fx[0].pass, FX_GEN_PASS));
    // Refused while the AP is down.
    m = fx_base();
    fx_ap_off(&m);
    fx_start(&U, &m);
    CHECK(play(&U, "slsssl", fx, 4) == 0); // cursor 1 -> 2 -> 3 -> 0: New password
    CHECK(is(&U, "note:wifi_is_off") && row_is(&U, 2, "Turn the Wi-Fi AP on"));
    printf("ok   new_password\n");
}

static uint64_t sm_state;
static uint32_t sm32(void)
{
    uint64_t z = (sm_state += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return (uint32_t)((z ^ (z >> 31)) >> 32);
}

static const uint32_t HIGH_DRAWS[] = {UINT32_MAX, 4294967292u, 4294967294u, 5u, 4294967291u};
static unsigned high_i;
static uint32_t high32(void)
{
    return HIGH_DRAWS[high_i++ % 5];
}

#define GEN_SYMBOLS 10000000u

// 10^7 symbols from seed; returns the worst relative frequency error and the
// chi-square over the 31 symbols; counts symbols outside the alphabet.
static double gen_stats(uint64_t seed, double *chi2_out, unsigned *outside_out)
{
    static const char A[] = UI_WIFI_PASS_ALPHABET;
    sm_state = seed;
    static unsigned count[256];
    memset(count, 0, sizeof(count));
    char buf[1001];
    for (unsigned i = 0; i < GEN_SYMBOLS / 1000u; ++i) {
        ui_wifi_gen_pass(buf, 1000, sm32);
        CHECK(buf[1000] == '\0');
        for (int k = 0; k < 1000; ++k) {
            ++count[(unsigned char)buf[k]];
        }
    }
    unsigned outside = 0, total = 0;
    double worst = 0, chi2 = 0;
    const double e = (double)GEN_SYMBOLS / 31.0;
    for (int c = 0; c < 256; ++c) {
        if (c == 0 || !strchr(A, c)) {
            outside += count[c];
            continue;
        }
        total += count[c];
        const double rel = fabs(count[c] / e - 1.0), d = count[c] - e;
        worst = rel > worst ? rel : worst;
        chi2 += d * d / e;
    }
    CHECK(total + outside == GEN_SYMBOLS);
    *chi2_out = chi2;
    *outside_out = outside;
    return worst;
}

static void test_generator(void)
{
    static const char A[] = UI_WIFI_PASS_ALPHABET;
    CHECK(strlen(A) == 31);
    char buf[16];
    // Every frequency within 1 % of 1/31 (§15.4). At 10^7 symbols that is
    // 5.8 standard deviations per symbol, so it holds for any seed of a fair
    // generator (at 10^6 it would be 1.8, and most seeds would fail); the
    // chi-square (30 degrees of freedom, p = 0.001 at 59.7) checks the rest.
    double chi2, worst = 0, worst_chi2 = 0;
    for (uint64_t seed = 0x5eed; seed < 0x5eed + 3; ++seed) {
        unsigned outside;
        const double w = gen_stats(seed, &chi2, &outside);
        CHECK(outside == 0);
        CHECK(w < 0.01);
        CHECK(chi2 < 59.7);
        worst = w > worst ? w : worst;
        worst_chi2 = chi2 > worst_chi2 ? chi2 : worst_chi2;
    }
    chi2 = worst_chi2;
    // Values at or above UINT32_MAX - UINT32_MAX % 31 are redrawn.
    high_i = 0;
    ui_wifi_gen_pass(buf, 2, high32);
    CHECK(buf[0] == A[5] && buf[1] == A[4294967291u % 31] && high_i == 5);
    CHECK(ui_wifi_pass_generated(FX_GEN_PASS) && !ui_wifi_pass_generated("sondefox") &&
          !ui_wifi_pass_generated("k7mqx3vd9tf0") && !ui_wifi_pass_generated("k7mqx3vd9tfaa"));
    printf("ok   generator (3 seeds x 10^7 symbols: worst frequency off by %.3f%%, bound 1%%; worst chi2 %.1f, "
           "bound 59.7)\n",
           worst * 100, chi2);
}

static void test_usb_serial(void)
{
    ui_fx_t fx[4];
    ui_model_t m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "sssll", fx, 4) == 0 && is(&U, "edit:usb_mode"));
    CHECK(row_is(&U, 5, "now network - keep"));
    CHECK(play(&U, "sl", fx, 4) == 1 && fx[0].kind == UI_FX_SET_USB_MODE && fx[0].arg == USB_MODE_SERIAL);
    CHECK(is(&U, "restart_prompt") && U.ccur == 0); // on Later
    CHECK(play(&U, "l", fx, 4) == 0 && is(&U, "menu:usb"));
    m.usb_mode = USB_MODE_SERIAL; // the firmware's next model
    ui_set_model(&U, &m, fx_now);
    CHECK(row_is(&U, 2, ">Port mode    serial*") && row_is(&U, 6, "* = after restart"));
    ui_screen_t s;
    play(&U, "ssl", fx, 4); // Back -> page
    CHECK(is(&U, "page:usb"));
    view(&U, &s);
    CHECK(s.row[0][14] == 'R' && (s.inv_cells[0] & (1u << 14)));
    CHECK(row_is(&U, 7, "serial after restart") && (s.inv_rows & (1u << 7)));
    // Set it back: "change cancelled", nothing pending.
    CHECK(play(&U, "lls", fx, 4) == 0 && U.edit_val == USB_MODE_NETWORK);
    CHECK(play(&U, "l", fx, 4) == 1 && fx[0].arg == USB_MODE_NETWORK);
    CHECK(is(&U, "toast:change_cancelled") && row_is(&U, 3, "change cancelled"));
    CHECK(U.m.usb_mode == USB_MODE_NETWORK);
    ui_info_t info;
    ui_get_info(&U, &info);
    CHECK(info.pending_restart == 0);
    // Setting USB back while a front-end change also waits: that setting is
    // no longer pending, so "change cancelled" (§8.4), and the front end
    // still waits (header R).
    m = fx_base();
    m.usb_mode = USB_MODE_SERIAL;        // both saved from the web
    m.frontend = FRONTEND_TESTGEN_IQ;
    fx_start(&U, &m);
    ui_get_info(&U, &info);
    CHECK(info.pending_restart == (SETTINGS_PENDING_USB_MODE | SETTINGS_PENDING_FRONTEND));
    CHECK(play(&U, "sssll", fx, 4) == 0 && is(&U, "edit:usb_mode") && U.edit_val == USB_MODE_SERIAL);
    CHECK(play(&U, "sl", fx, 4) == 1 && fx[0].kind == UI_FX_SET_USB_MODE && fx[0].arg == USB_MODE_NETWORK);
    CHECK(is(&U, "toast:change_cancelled") && row_is(&U, 3, "change cancelled"));
    ui_get_info(&U, &info);
    CHECK(info.pending_restart == SETTINGS_PENDING_FRONTEND);
    wait_ms(&U, 1600);
    CHECK(is(&U, "menu:usb") && row_is(&U, 2, ">Port mode    network"));
    play(&U, "ssl", fx, 4);
    view(&U, &s);
    CHECK(is(&U, "page:usb") && s.row[0][14] == 'R');
    // The other way round: the front end set back while USB waits.
    m = fx_base();
    m.usb_mode = USB_MODE_SERIAL;
    m.frontend = FRONTEND_TESTGEN_IQ;
    fx_start(&U, &m);
    CHECK(play(&U, "ssssllssl", fx, 4) == 1 && fx[0].kind == UI_FX_SET_FRONTEND && fx[0].arg == FRONTEND_LR2021);
    CHECK(is(&U, "toast:change_cancelled"));
    ui_get_info(&U, &info);
    CHECK(info.pending_restart == SETTINGS_PENDING_USB_MODE);
    // A second restart-class change while one waits: the prompt is for it.
    m = fx_base();
    m.usb_mode = USB_MODE_SERIAL;
    fx_start(&U, &m);
    CHECK(play(&U, "ssssllsl", fx, 4) == 1 && fx[0].kind == UI_FX_SET_FRONTEND);
    CHECK(is(&U, "restart_prompt") && row_is(&U, 2, "Saved: front end ="));
    // USB serial + restart: tap x3, hold, hold, tap, hold, tap, hold.
    m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "sssllslsl", fx, 4) == 2 && fx[0].kind == UI_FX_SET_USB_MODE && fx[1].kind == UI_FX_RESTART);
    CHECK(is(&U, "restarting"));
    // Refused while ap_enabled == 0.
    m = fx_base();
    fx_ap_off(&m);
    fx_start(&U, &m);
    CHECK(play(&U, "sslls", fx, 4) == 0 && is(&U, "edit:usb_mode") && U.edit_val == USB_MODE_SERIAL);
    CHECK(play(&U, "l", fx, 4) == 0 && is(&U, "note:cant_use_serial"));
    // Front end, restart prompt text.
    m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "ssssllsl", fx, 4) == 1 && fx[0].kind == UI_FX_SET_FRONTEND &&
          fx[0].arg == FRONTEND_TESTGEN_IQ);
    CHECK(is(&U, "restart_prompt") && row_is(&U, 2, "Saved: front end =") && row_is(&U, 5, "still LR2021."));
    printf("ok   usb_mode_serial\n");
}

static void test_serial_once(void)
{
    ui_fx_t fx[4];
    ui_model_t m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "ssslsl", fx, 4) == 0 && is(&U, "confirm:serial_once"));
    CHECK(play(&U, "l", fx, 4) == 0 && is(&U, "menu:usb")); // no tap: Cancel
    CHECK(play(&U, "lsl", fx, 4) == 1 && fx[0].kind == UI_FX_SERIAL_ONCE);
    CHECK(is(&U, "restarting") && row_is(&U, 0, "RESTARTING TO SERIAL"));
    // A failed request: FAILED note, back to the menu.
    m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "ssslsls", fx, 4) == 0);
    fx_ev(&U, UI_BTN_LONG);
    CHECK(fx_run(&U, false, fx) && fx[0].kind == UI_FX_SERIAL_ONCE);
    CHECK(is(&U, "note:failed") && row_is(&U, 2, "ESP_FAIL"));
    // Hidden when the network device does not run.
    m = fx_base();
    fx_usb_serial(&m);
    fx_start(&U, &m);
    play(&U, "sssl", fx, 4);
    ui_info_t info;
    ui_get_info(&U, &info);
    CHECK(is(&U, "menu:usb") && info.n_items == 2);
    printf("ok   serial_for_flashing\n");
}

static void test_timeouts(void)
{
    ui_fx_t fx[4];
    // Menu idle 30 s: back to the page, no effect.
    ui_model_t m = fx_base();
    m.screen_off = 0;
    fx_start(&U, &m);
    CHECK(play(&U, "sssl", fx, 4) == 0 && is(&U, "menu:usb"));
    const uint32_t t_in = fx_now - 20; // the release
    wait_ms(&U, 29800);
    CHECK(is(&U, "menu:usb"));
    while (fx_now - t_in < 30000) {
        fx_now += 10;
        ui_tick(&U, fx_now);
    }
    CHECK(is(&U, "page:usb") && !ui_take_fx(&U, &fx[0]));
    // An edit, a confirmation and recovery time out the same way.
    CHECK(play(&U, "lslw", fx, 4) == 0 && is(&U, "page:usb"));
    CHECK(play(&U, "vw", fx, 4) == 0 && is(&U, "page:usb"));
    // Dim at 30 s; never off with screen_off 0; the shift steps every 60 s.
    fx_start(&U, &m);
    const uint32_t t0 = fx_now;
    wait_ms(&U, 29900);
    CHECK(!ui_dimmed(&U));
    wait_ms(&U, 200);
    CHECK(ui_dimmed(&U) && ui_screen_on(&U));
    static const uint8_t SHIFT[] = {1, 2, 1, 0, 1};
    for (int i = 0; i < 5; ++i) {
        while (fx_now - t0 < 60000u * (uint32_t)(i + 1) + 100u) {
            fx_now += 100;
            ui_tick(&U, fx_now);
        }
        CHECK(ui_shift(&U) == SHIFT[i]);
    }
    CHECK(is(&U, "page:home") && ui_screen_on(&U));
    // Off at screen_off x 10 s, and the page becomes HOME.
    m = fx_base();
    fx_no_client(&m);
    m.screen_off = 3;
    fx_start(&U, &m);
    fx_taps(&U, 5);
    CHECK(is(&U, "page:node"));
    wait_ms(&U, 29000);
    CHECK(ui_screen_on(&U));
    wait_ms(&U, 1100);
    CHECK(is(&U, "off") && !ui_screen_on(&U) && U.page == UI_PG_HOME);
    // A link event wakes it for 15 s, on HOME, with the event line.
    m.client = true;
    m.client_link = UI_LINK_USB;
    snprintf(m.peer, sizeof(m.peer), "%s", "192.168.7.2");
    fx_now += 500;
    ui_set_model(&U, &m, fx_now);
    CHECK(is(&U, "page:home") && ui_screen_on(&U) && row_is(&U, 1, "+ client 192.168.7.2"));
    wait_ms(&U, 5100);
    CHECK(row_is(&U, 1, "tap:next hold:scr off"));
    wait_ms(&U, 9800);
    CHECK(ui_screen_on(&U));
    wait_ms(&U, 300);
    CHECK(is(&U, "off"));
    // QR at 60 s -> WI-FI (with the screen kept on).
    m = fx_base();
    m.screen_off = 0;
    fx_start(&U, &m);
    fx_taps(&U, 2);
    wait_ms(&U, 59700);
    CHECK(is(&U, "page:qr"));
    wait_ms(&U, 400);
    CHECK(is(&U, "page:wifi"));
    // A note dismisses itself after 4 s; a toast after 1.5 s.
    m = fx_base();
    fx_ap_off(&m);
    fx_start(&U, &m);
    play(&U, "slsssl", fx, 4);
    CHECK(is(&U, "note:wifi_is_off"));
    wait_ms(&U, 3900);
    CHECK(is(&U, "note:wifi_is_off"));
    wait_ms(&U, 200);
    CHECK(is(&U, "menu:wifi"));
    printf("ok   timeouts\n");
}

static void test_failure(void)
{
    ui_fx_t fx[4];
    ui_model_t m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "slssls", fx, 4) == 0);
    fx_ev(&U, UI_BTN_LONG);
    CHECK(is(&U, "applying"));
    ui_screen_t s;
    view(&U, &s);
    CHECK(!strcmp(s.row[0], "WI-FI CHANNEL        ") && !strcmp(s.row[3], "applying...          "));
    // Input while applying is dropped and emits nothing.
    ui_fx_t taken;
    CHECK(ui_take_fx(&U, &taken) && taken.kind == UI_FX_SET_CHANNEL);
    CHECK(!ui_take_fx(&U, &fx[0]));
    ui_event(&U, UI_BTN_DOWN, fx_now);
    ui_event(&U, UI_BTN_LONG, fx_now + 1000);
    ui_event(&U, UI_BTN_VLONG, fx_now + 1000);
    CHECK(is(&U, "applying") && !ui_take_fx(&U, &fx[0]));
    fx_now += 1100;
    ui_fx_done(&U, false, "ESP_FAIL", fx_now);
    CHECK(is(&U, "note:failed") && row_is(&U, 0, "FAILED") && row_is(&U, 2, "ESP_FAIL") &&
          row_is(&U, 3, "Nothing was changed."));
    wait_ms(&U, 4100);
    CHECK(is(&U, "menu:wifi") && U.cursor == 2 && U.m.ap_channel == 6);
    CHECK(!ui_take_fx(&U, &fx[0]) && !U.fx_pending && !U.fx_taken);
    ui_fx_done(&U, true, NULL, fx_now); // a stray report changes nothing
    CHECK(is(&U, "menu:wifi"));
    // Recovery failure returns to the page it came from.
    fx_start(&U, &m);
    fx_taps(&U, 4);
    fx_ev(&U, UI_BTN_VLONG);
    fx_ev(&U, UI_BTN_LONG);
    CHECK(fx_run(&U, false, fx) && fx[0].kind == UI_FX_RECOVER_LINKS);
    CHECK(is(&U, "note:failed"));
    play(&U, "s", fx, 4);
    CHECK(is(&U, "page:radio"));
    // Test API home drops an effect not yet taken.
    fx_start(&U, &m);
    play(&U, "sssll", fx, 4);
    fx_ev(&U, UI_BTN_SHORT);
    fx_ev(&U, UI_BTN_LONG);
    CHECK(is(&U, "applying"));
    ui_test_home(&U, fx_now);
    CHECK(is(&U, "page:home") && !ui_take_fx(&U, &fx[0]));
    printf("ok   failure\n");
}

static void test_web_change(void)
{
    ui_fx_t fx[4];
    ui_model_t m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "slssl", fx, 4) == 0 && is(&U, "edit:channel") && U.edit_val == 6);
    m.ap_channel = 11; // from the web
    ui_set_model(&U, &m, fx_now);
    CHECK(U.edit_val == 11 && row_is(&U, 5, "now 11 - hold: keep"));
    CHECK(play(&U, "l", fx, 4) == 0 && is(&U, "menu:wifi"));
    // After a tap: the value stays, "now" updates; equal -> no effect.
    CHECK(play(&U, "ls", fx, 4) == 0 && U.edit_val == 1); // 11 -> 1
    m.ap_channel = 1;
    ui_set_model(&U, &m, fx_now);
    CHECK(U.edit_val == 1 && row_is(&U, 5, "now 1 - hold: keep"));
    CHECK(play(&U, "l", fx, 4) == 0 && is(&U, "menu:wifi"));
    // A menu item that disappears keeps the cursor on its item.
    m = fx_base();
    m.listen_mode = LISTEN_SCAN;
    fx_start(&U, &m);
    CHECK(play(&U, "sssslss", fx, 4) == 0 && is(&U, "menu:radio") && U.cursor == 2);
    m.listen_mode = LISTEN_FOLLOW;
    ui_set_model(&U, &m, fx_now);
    CHECK(U.cursor == 1 && row_is(&U, 3, ">Back"));
    printf("ok   web_change\n");
}

static void test_press_counts(void)
{
    // §7.10 from HOME, Wi-Fi up, OTG board.
    ui_fx_t fx[4];
    ui_model_t m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "s", fx, 4) == 0 && is(&U, "page:wifi") && row_is(&U, 3, "sondefox"));
    CHECK(play(&U, "s", fx, 4) == 0 && is(&U, "page:qr"));
    fx_start(&U, &m);
    CHECK(play(&U, "l", fx, 4) == 0 && is(&U, "off"));
    fx_start(&U, &m);
    CHECK(play(&U, "vl", fx, 4) == 1 && fx[0].kind == UI_FX_RECOVER_LINKS);
    CHECK(is(&U, "note:links_on") && row_is(&U, 2, "Wi-Fi AP is on."));
    play(&U, "s", fx, 4);
    CHECK(is(&U, "page:wifi"));
    // Recovery from serial: links on also sets USB back to network.
    m = fx_base();
    fx_usb_serial(&m);
    fx_start(&U, &m);
    CHECK(play(&U, "vl", fx, 4) == 1 && row_is(&U, 3, "USB port: network"));
    CHECK(U.m.usb_mode == USB_MODE_NETWORK && U.m.ap_enabled == 1);
    // Recovery exit returns to the page.
    fx_start(&U, &m);
    fx_taps(&U, 4);
    CHECK(play(&U, "vsl", fx, 4) == 0 && is(&U, "page:radio"));
    // Restart: tap x5, hold, hold, tap, hold.
    m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "sssssllsl", fx, 4) == 1 && fx[0].kind == UI_FX_RESTART && is(&U, "restarting"));
    // RESTARTING is terminal: nothing more, even recovery.
    CHECK(play(&U, "vlslw", fx, 4) == 0 && is(&U, "restarting"));
    printf("ok   press_counts\n");
}

static void test_hold_feedback(void)
{
    ui_model_t m = fx_base();
    fx_start(&U, &m);
    ui_screen_t s;
    // JOIN QR: from BAR on, the WI-FI page is drawn so row 1 can carry it.
    fx_taps(&U, 2);
    ui_view(&U, fx_no_hold(), fx_now, &s);
    CHECK(s.qr);
    ui_view(&U, fx_hold_at(300), fx_now, &s);
    CHECK(s.qr);
    ui_view(&U, fx_hold_at(600), fx_now, &s);
    CHECK(!s.qr && !strncmp(s.row[1], "hold [", 6) && !strncmp(s.row[0], "WI-FI", 5));
    ui_view(&U, fx_hold_at(1500), fx_now, &s);
    CHECK(!strcmp(s.row[1], "let go: Wi-Fi setup  ") && (s.inv_rows & 2));
    // Event lines: "hold until bar fills" and "cancelled" last 1.5 s. On JOIN
    // QR the WI-FI page carries them (row 1 is the QR field), then the QR
    // comes back.
    fx_ev(&U, UI_BTN_TOO_SHORT);
    CHECK(is(&U, "page:qr"));
    view(&U, &s);
    CHECK(!s.qr && !strncmp(s.row[0], "WI-FI", 5) && !strcmp(s.row[1], "hold until bar fills "));
    wait_ms(&U, 1400);
    view(&U, &s);
    CHECK(!s.qr && !strcmp(s.row[1], "hold until bar fills "));
    wait_ms(&U, 200);
    view(&U, &s);
    CHECK(is(&U, "page:qr") && s.qr);
    fx_ev(&U, UI_BTN_CANCEL);
    view(&U, &s);
    CHECK(is(&U, "page:qr") && !s.qr && !strcmp(s.row[1], "cancelled            "));
    wait_ms(&U, 1600);
    view(&U, &s);
    CHECK(s.qr);
    // A link event (5 s) too: the phone that just joined from the QR shows.
    ui_model_t m2 = m;
    m2.stations = 2;
    fx_now += 100;
    ui_set_model(&U, &m2, fx_now);
    view(&U, &s);
    CHECK(is(&U, "page:qr") && !s.qr && !strcmp(s.row[1], "+ phone joined Wi-Fi "));
    wait_ms(&U, 4800);
    view(&U, &s);
    CHECK(!s.qr);
    wait_ms(&U, 300);
    view(&U, &s);
    CHECK(is(&U, "page:qr") && s.qr);
    fx_taps(&U, 5);
    fx_ev(&U, UI_BTN_TOO_SHORT);
    CHECK(row_is(&U, 1, "hold until bar fills"));
    wait_ms(&U, 1500);
    CHECK(row_is(&U, 1, "tap:next hold:Wi-Fi"));
    // Menus name the item under the cursor.
    play(&U, "l", NULL, 0);
    ui_view(&U, fx_hold_at(1500), fx_now, &s);
    CHECK(!strcmp(s.row[1], "let go: new password "));
    play(&U, "s", NULL, 0);
    ui_view(&U, fx_hold_at(1500), fx_now, &s);
    CHECK(!strcmp(s.row[1], "let go: Wi-Fi off... "));
    printf("ok   hold_feedback\n");
}

static void test_boot_splash(void)
{
    // From ui_start(): no model yet, the firmware's identity on rows 1 and 7.
    ui_screen_t s;
    const uint32_t t0 = fx_t0;
    fx_now = t0;
    ui_init(&U, fx_rand32, t0);
    view(&U, &s);
    CHECK(is(&U, "boot") && !strcmp(s.row[0], "SDR-FOX node         ") &&
          !strcmp(s.row[1], "                     ") && !strcmp(s.row[7], "                     "));
    ui_set_identity(&U, "Meshnology W12", "0.1.0");
    fx_now = t0 + 300;
    ui_tick(&U, fx_now);
    view(&U, &s);
    CHECK(is(&U, "boot") && !strcmp(s.row[1], "Meshnology W12       ") && !strcmp(s.row[7], "fw 0.1.0             ") &&
          !strcmp(s.row[3], "starting...          ") && !strcmp(s.row[6], "hold 1 s: open/select"));
    // Input is ignored; the model's strings take over once it arrives.
    ui_event(&U, UI_BTN_DOWN, t0 + 310);
    ui_event(&U, UI_BTN_LONG, t0 + 900);
    ui_model_t m = fx_base();
    m.board = "Other board";
    m.fw = NULL; // a model without a version keeps the identity's
    ui_set_model(&U, &m, t0 + 950);
    view(&U, &s);
    CHECK(is(&U, "boot") && !strcmp(s.row[1], "Other board          ") && !strcmp(s.row[7], "fw 0.1.0             "));
    ui_tick(&U, t0 + 1000);
    CHECK(is(&U, "page:home"));
    printf("ok   boot_splash\n");
}

static void test_home_row4(void)
{
    // "to <peer> (USB|WiFi)"; the parentheses are dropped past 21 characters.
    static const struct {
        ui_link_t link;
        const char *peer, *row;
    } T[] = {
        {UI_LINK_USB, "192.168.7.2", "to 192.168.7.2 (USB)"},
        {UI_LINK_USB, "192.168.7.254", "to 192.168.7.254 USB"},
        {UI_LINK_WIFI, "192.168.4.2", "to 192.168.4.2 (WiFi)"},
        {UI_LINK_WIFI, "192.168.4.100", "to 192.168.4.100 WiFi"},
        {UI_LINK_WIFI, "255.255.255.255", "to 255.255.255.255 W~"}, // then §5.5's cut
        {UI_LINK_NONE, "192.168.7.2", "to 192.168.7.2"},
    };
    for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); ++i) {
        ui_model_t m = fx_base();
        m.client_link = T[i].link;
        snprintf(m.peer, sizeof(m.peer), "%s", T[i].peer);
        fx_start(&U, &m);
        CHECK(row_is(&U, 4, T[i].row));
        m.testgen = true; // TEST SIGNAL uses the same row
        ui_set_model(&U, &m, fx_now);
        CHECK(row_is(&U, 4, T[i].row));
    }
    printf("ok   home_row4\n");
}

static void test_rescan(void)
{
    // §7.3/§8.5: Rescan (LISTEN_SCAN only) emits RESCAN, then the
    // "rescanning" toast, then PAGE(RADIO).
    ui_fx_t fx[4];
    ui_model_t m = fx_base();
    m.listen_mode = LISTEN_SCAN;
    m.mode = "scan";
    fx_start(&U, &m);
    fx_taps(&U, 4);
    CHECK(is(&U, "page:radio"));
    CHECK(play(&U, "ls", fx, 4) == 0 && is(&U, "menu:radio") && U.cursor == 1);
    CHECK(row_is(&U, 3, ">Rescan") && row_is(&U, 7, "sweep the span again"));
    ui_screen_t s;
    ui_view(&U, fx_hold_at(1200), fx_now, &s);
    CHECK(!strcmp(s.row[1], "let go: rescan       "));
    fx_ev(&U, UI_BTN_LONG);
    CHECK(is(&U, "applying") && row_is(&U, 0, "RADIO SETUP") && row_is(&U, 3, "applying..."));
    CHECK(fx_run(&U, true, fx) && fx[0].kind == UI_FX_RESCAN && fx[0].arg == 0);
    CHECK(!ui_take_fx(&U, &fx[1]));
    CHECK(is(&U, "toast:rescanning") && row_is(&U, 0, "RADIO SETUP") && row_is(&U, 1, "") &&
          row_is(&U, 3, "rescanning"));
    wait_ms(&U, 1400);
    CHECK(is(&U, "toast:rescanning"));
    wait_ms(&U, 200);
    CHECK(is(&U, "page:radio"));
    // A tap dismisses the toast early and is used up: still RADIO.
    CHECK(play(&U, "lsl", fx, 4) == 1 && fx[0].kind == UI_FX_RESCAN && is(&U, "toast:rescanning"));
    CHECK(play(&U, "s", fx, 4) == 0 && is(&U, "page:radio"));
    // A hold with no tap on the menu's first item is not Rescan.
    CHECK(play(&U, "l", fx, 4) == 0 && is(&U, "menu:radio") && U.cursor == 0);
    // A failed rescan: FAILED, then back to the menu on Rescan.
    CHECK(play(&U, "s", fx, 4) == 0 && U.cursor == 1);
    fx_ev(&U, UI_BTN_LONG);
    CHECK(fx_run(&U, false, fx) && fx[0].kind == UI_FX_RESCAN);
    CHECK(is(&U, "note:failed"));
    wait_ms(&U, 4100);
    CHECK(is(&U, "menu:radio") && U.cursor == 1);
    // Without LISTEN_SCAN there is no Rescan item.
    m.listen_mode = LISTEN_FOLLOW;
    fx_start(&U, &m);
    fx_taps(&U, 4);
    play(&U, "l", fx, 4);
    ui_info_t info;
    ui_get_info(&U, &info);
    CHECK(is(&U, "menu:radio") && info.n_items == 2 && !strcmp(info.items[1], "Back"));
    printf("ok   rescan\n");
}

// TRACKER (§6.8): the seventh page, there only while the firmware decodes on
// this board; read-only, and a hold turns the screen off as on HOME.
static void test_tracker(void)
{
    ui_fx_t fx[4];
    ui_screen_t s;
    ui_info_t info;
    ui_model_t m = fx_base();
    fx_tracker(&m);
    fx_start(&U, &m);
    CHECK(is(&U, "page:home"));
    static const char *const ORDER[] = {"page:wifi", "page:qr",   "page:usb", "page:radio",
                                        "page:node", "page:tracker", "page:home"};
    for (int lap = 0; lap < 2; ++lap) {
        for (int i = 0; i < 7; ++i) {
            CHECK(play(&U, "s", fx, 4) == 0 && is(&U, ORDER[i])); // I2: a tap never emits
        }
    }
    // With the other hidden pages gone too: no OTG (no USB), AP down (no QR).
    m.has_usb_otg = false;
    m.usb_net_running = m.usb_host = false;
    fx_ap_off(&m);
    fx_start(&U, &m);
    static const char *const SHORT[] = {"page:wifi", "page:radio", "page:node", "page:tracker", "page:home"};
    for (int i = 0; i < 5; ++i) {
        fx_ev(&U, UI_BTN_SHORT);
        CHECK(is(&U, SHORT[i]));
    }
    // Without has_tracker the page is skipped: NODE wraps to HOME, and no
    // number of taps reaches it.
    m = fx_base();
    fx_start(&U, &m);
    fx_taps(&U, 5);
    CHECK(is(&U, "page:node"));
    fx_ev(&U, UI_BTN_SHORT);
    CHECK(is(&U, "page:home"));
    for (int i = 0; i < 14; ++i) {
        fx_ev(&U, UI_BTN_SHORT);
        CHECK(U.page != UI_PG_TRACKER);
    }

    // The page and its names.
    fx_tracker(&m);
    fx_start(&U, &m);
    fx_taps(&U, FX_TAPS_TRACKER);
    ui_get_info(&U, &info);
    CHECK(is(&U, "page:tracker") && !strcmp(info.state, "page") && !strcmp(info.page, "tracker") &&
          !strcmp(info.origin, "tracker") && info.menu == NULL && info.n_items == 0 && info.cursor == -1);
    CHECK(row_is(&U, 0, "TRACKER    WU     79%") && row_is(&U, 1, "tap:next hold:scr off"));
    view(&U, &s);
    CHECK(s.big_row < 0 && s.inv_rows == 0 && !s.qr);
    // Hold feedback: the bar, then HOME's label.
    CHECK(row1_is(&U, 650, "hold [\x7f\x7f\x7f\x7f\x7f\x7f\x7f       ]", false));
    CHECK(row1_is(&U, 1200, "let go: screen off", true));
    CHECK(row1_is(&U, 12000, "let go: RECOVERY", true));
    // A hold turns the screen off (HOME's path) and emits nothing; the press
    // that wakes it is used up, and it wakes on HOME.
    CHECK(play(&U, "l", fx, 4) == 0);
    CHECK(is(&U, "off") && !ui_screen_on(&U) && U.page == UI_PG_HOME && U.menu == UI_MENU_NONE);
    CHECK(!ui_take_fx(&U, &fx[0]));
    CHECK(play(&U, "s", fx, 4) == 0 && is(&U, "page:home") && ui_screen_on(&U));
    // Hold after hold (a pocket): off, wake, off... never a menu, never an effect.
    fx_taps(&U, FX_TAPS_TRACKER);
    CHECK(is(&U, "page:tracker"));
    for (int i = 0; i < 6; ++i) {
        CHECK(play(&U, "l", fx, 4) == 0 && U.st != UI_ST_MENU && U.menu == UI_MENU_NONE);
    }
    CHECK(is(&U, "page:home")); // off, woken, off, woken, off, woken
    // The other gestures: dead zone and cancel only say so; Recovery opens
    // and its exit comes back here.
    fx_start(&U, &m);
    fx_taps(&U, FX_TAPS_TRACKER);
    CHECK(play(&U, "t", fx, 4) == 0 && is(&U, "page:tracker") && row_is(&U, 1, "hold until bar fills"));
    wait_ms(&U, 1600);
    CHECK(play(&U, "c", fx, 4) == 0 && is(&U, "page:tracker") && row_is(&U, 1, "cancelled"));
    CHECK(play(&U, "v", fx, 4) == 0 && is(&U, "recovery"));
    CHECK(play(&U, "sl", fx, 4) == 0 && is(&U, "page:tracker"));
    CHECK(play(&U, "vl", fx, 4) == 1 && fx[0].kind == UI_FX_RECOVER_LINKS);

    // Losing has_tracker while the page shows: HOME (G7).
    fx_start(&U, &m);
    fx_taps(&U, FX_TAPS_TRACKER);
    CHECK(is(&U, "page:tracker"));
    ui_model_t gone = m;
    gone.has_tracker = false;
    fx_now += 500;
    ui_set_model(&U, &gone, fx_now);
    CHECK(is(&U, "page:home") && row_is(&U, 0, "HOME       WU     79%"));
    CHECK(!ui_take_fx(&U, &fx[0]));
    // ... and under a held press that release does nothing (I7): HOME's
    // "screen off" is not what was held for.
    fx_start(&U, &m);
    fx_taps(&U, FX_TAPS_TRACKER);
    press_down(&U);
    press_hold_to(&U, 600);
    ui_set_model(&U, &gone, fx_now);
    CHECK(is(&U, "page:home") && U.swallow);
    press_hold_to(&U, 1200);
    CHECK(row1_is(&U, 1200, "tap:next hold:scr off", false));
    CHECK(press_up(&U, UI_BTN_LONG, fx) == 0 && is(&U, "page:home") && ui_screen_on(&U));
    // It coming back does not move the page.
    fx_now += 500;
    ui_set_model(&U, &m, fx_now);
    CHECK(is(&U, "page:home"));

    // Screen-off timeout from TRACKER: off, and the page becomes HOME.
    m.screen_off = 3;
    fx_start(&U, &m);
    fx_taps(&U, FX_TAPS_TRACKER);
    wait_ms(&U, 29000);
    CHECK(is(&U, "page:tracker") && ui_screen_on(&U));
    wait_ms(&U, 1100);
    CHECK(is(&U, "off") && U.page == UI_PG_HOME);
    // Nothing on the page wakes the screen: only link events do (§5.9).
    ui_model_t heard = m;
    heard.trk_frames += 50;
    heard.trk_age_s = 0;
    heard.trk_overload = true;
    fx_now += 500;
    ui_set_model(&U, &heard, fx_now);
    CHECK(is(&U, "off") && !ui_screen_on(&U));
    printf("ok   tracker_page\n");
}

static bool tracker_row(const ui_model_t *m, int r, const char *text, bool inv)
{
    fx_start(&U, m);
    fx_taps(&U, m->ap_up ? FX_TAPS_TRACKER : FX_TAPS_TRACKER - 1);
    ui_screen_t s;
    view(&U, &s);
    if (strcmp(ui_state_name(&U), "page:tracker") != 0 || !!(s.inv_rows & (1u << r)) != inv) {
        fprintf(stderr, "    %s, row %d inv %d, want page:tracker and inv %d\n", ui_state_name(&U), r,
                !!(s.inv_rows & (1u << r)), inv);
        return false;
    }
    return row_is(&U, r, text);
}

// Every text of the TRACKER page (§6.8), value by value.
static void test_tracker_rows(void)
{
    ui_model_t b = fx_base();
    fx_tracker(&b);
    ui_model_t m;
    // Row 2: the decoder's state.
    static const struct {
        uint8_t st, n;
        uint32_t hz;
        const char *row;
    } R2[] = {
        {UI_TRK_OFF, 1, 404000000u, "off (set on web page)"},
        {UI_TRK_IDLE, 0, 0, "on: nothing to decode"},
        {UI_TRK_CLIENT, 3, 404000000u, "paused: SDR client"},
        {UI_TRK_REPLAY, 3, 404000000u, "decoding a recording"},
        {UI_TRK_DECODING, 1, 404000000u, "decoding 404.0000 MHz"},
        {UI_TRK_DECODING, 0, 405312500u, "decoding 405.3125 MHz"},
        {UI_TRK_DECODING, 1, 868000000u, "decoding 868.0000 MHz"},
        {UI_TRK_DECODING, 1, 2400000000u, "decodi~ 2400.0000 MHz"}, // §5.5's cut: no sonde band is there
        {UI_TRK_DECODING, 2, 404000000u, "decoding      2 freqs"},
        {UI_TRK_DECODING, 8, 404000000u, "decoding      8 freqs"},
        {UI_TRK_DECODING, 255, 404000000u, "decoding    255 freqs"},
        {200, 1, 404000000u, "off (set on web page)"}, // not a state: as off
    };
    for (size_t i = 0; i < sizeof(R2) / sizeof(R2[0]); ++i) {
        m = b;
        m.trk_state = R2[i].st;
        m.trk_n_freqs = R2[i].n;
        m.trk_freq_hz = R2[i].hz;
        CHECK(tracker_row(&m, 2, R2[i].row, false));
        // Off: nothing is being decoded, rows 3-5 are blank; else they show.
        const bool off = R2[i].st == UI_TRK_OFF || R2[i].st > UI_TRK_REPLAY;
        CHECK(row_is(&U, 3, off ? "" : "1234 frames  load 35%"));
        CHECK(row_is(&U, 4, off ? "" : "X1234567         RS41"));
        CHECK(row_is(&U, 5, off ? "" : "12345 m       3 s ago"));
        CHECK(row_is(&U, 6, "uploaded 120   wait 2") && row_is(&U, 7, "GPS fix        7 sats"));
        m.trk_overload = true; // off wins over the warning
        CHECK(tracker_row(&m, 3, off ? "" : "OVERLOAD: input lost", !off));
    }
    // Row 3: frames and the decoder's load.
    static const struct {
        uint32_t frames;
        uint8_t load;
        const char *row;
    } R3[] = {
        {0, 0, "0 frames      load 0%"},
        {1, 9, "1 frame       load 9%"},
        {2, 10, "2 frames     load 10%"},
        {99999, 99, "99999 frames load 99%"},
        {99999, 100, "99999 frames load100%"},
        {100000, 100, "100k frames  load100%"},
        {9999999, 35, "9999k frames load 35%"},
        {10000000, 35, "10M frames   load 35%"},
        {UINT32_MAX, 255, "4294M frames load255%"},
    };
    for (size_t i = 0; i < sizeof(R3) / sizeof(R3[0]); ++i) {
        m = b;
        m.trk_frames = R3[i].frames;
        m.trk_load_pct = R3[i].load;
        CHECK(tracker_row(&m, 3, R3[i].row, false));
    }
    // Row 4: the sonde heard last.
    static const struct {
        const char *serial, *type, *row;
    } R4[] = {
        {"X1234567", "RS41", "X1234567         RS41"},
        {"", "DFM", "no serial yet     DFM"},
        {"", NULL, "no serial yet"},
        {"23-2-12345", "DFM17", "23-2-12345      DFM17"},
        {"ME0123456789", "iMet-54", "ME0123456789  iMet-54"},
        {"ABCDEFGHIJKLMNO", "RS41", "ABCDEFGHIJKLMNO  RS41"}, // 15: all a serial can be
        {"ABCDEFGHIJKLMNO", "M10", "ABCDEFGHIJKLMNO   M10"},
        {"ABCDEFGHIJKLMNO", "Horus v2", "ABCDEFGHIJKLMNO Horu~"}, // the type gives way, not the name
        {"ABCDEFGHIJKLMNO", NULL, "ABCDEFGHIJKLMNO"},
        {"S\x01\xff", "a type name too long", "S??        a type nam"}, // not text: '?'; the type: 10 at most
    };
    for (size_t i = 0; i < sizeof(R4) / sizeof(R4[0]); ++i) {
        m = b;
        snprintf(m.trk_serial, sizeof(m.trk_serial), "%s", R4[i].serial);
        m.trk_type = R4[i].type;
        CHECK(tracker_row(&m, 4, R4[i].row, false));
    }
    m = b;
    memset(m.trk_serial, 'Z', sizeof(m.trk_serial)); // no terminator: 15 are read
    CHECK(tracker_row(&m, 4, "ZZZZZZZZZZZZZZZ  RS41", false));
    // Row 5: altitude and age.
    static const struct {
        int32_t alt;
        uint32_t age;
        const char *row;
    } R5[] = {
        {12345, 3, "12345 m       3 s ago"},
        {0, 0, "0 m           0 s ago"},
        {-123, 99, "-123 m       99 s ago"},
        {35000, 100, "35000 m     1 min ago"},
        {99999, 5999, "99999 m    99 min ago"},
        {100000, 6000, ">99999 m      1 h ago"},
        {-9999, 7199, "-9999 m       1 h ago"},
        {-10000, 7200, "<-9999 m      2 h ago"},
        {INT32_MIN, 36000, "             10 h ago"},
        {INT32_MIN + 1, 3599999, "<-9999 m    999 h ago"},
        {INT32_MAX, 3600000, ">99999 m   >999 h ago"},
        {2000000000, UINT32_MAX, ">99999 m   >999 h ago"},
        {-2000000000, UINT32_MAX, "<-9999 m   >999 h ago"},
    };
    for (size_t i = 0; i < sizeof(R5) / sizeof(R5[0]); ++i) {
        m = b;
        m.trk_alt_m = R5[i].alt;
        m.trk_age_s = R5[i].age;
        CHECK(tracker_row(&m, 5, R5[i].row, false));
    }
    m = b; // nothing heard: no row 5, whatever the fields hold
    m.trk_sonde = false;
    CHECK(tracker_row(&m, 4, "no sonde heard yet", false) && row_is(&U, 5, ""));
    CHECK(row_is(&U, 3, "1234 frames  load 35%"));
    // Row 6: the upload.
    static const struct {
        uint8_t st;
        uint32_t sent;
        uint16_t wait;
        const char *row;
    } R6[] = {
        {UI_UP_NONE, 120, 2, ""},
        {UI_UP_OFF, 120, 2, "upload off"},
        {UI_UP_NO_CALLSIGN, 120, 2, "upload: no callsign"},
        {UI_UP_NO_CLOCK, 120, 2, "upload: no clock"},
        {UI_UP_NO_UPLINK, 120, 2, "upload: no uplink"},
        {UI_UP_WAITING, 120, 2, "upload: error, retry"},
        {UI_UP_BLOCKED, 120, 2, "upload: not in build"},
        {UI_UP_READY, 0, 0, "uploaded 0     wait 0"},
        {UI_UP_READY, 9999, 99, "uploaded 9999 wait 99"},
        {UI_UP_READY, 10000, 99, "uploaded 10k  wait 99"},
        {UI_UP_READY, 999999, 7, "uploaded 999k  wait 7"},
        {UI_UP_READY, 1000000, 7, "uploaded 1M    wait 7"},
        {UI_UP_READY, UINT32_MAX, 99, "uploaded 4G   wait 99"},
        {UI_UP_READY, 120, 100, "sent 120     wait 100"},
        {UI_UP_READY, 123456, 256, "sent 123k    wait 256"}, // the queue's size
        {UI_UP_READY, UINT32_MAX, 65535, "sent 4G    wait 65535"},
        {UI_UP_READY, 999999999, 65535, "sent 999M  wait 65535"},
        {200, 120, 2, ""}, // not a state: as none
    };
    for (size_t i = 0; i < sizeof(R6) / sizeof(R6[0]); ++i) {
        m = b;
        m.up_state = R6[i].st;
        m.up_sent = R6[i].sent;
        m.up_wait = R6[i].wait;
        CHECK(tracker_row(&m, 6, R6[i].row, false));
    }
    // Row 7: the GPS, or on a board without one the clock.
    static const struct {
        uint8_t gps, sats, clk;
        const char *row;
    } R7[] = {
        {UI_GPS_OFF, 7, UI_CLK_SERVER, "GPS off"},
        {UI_GPS_NO_MODULE, 0, UI_CLK_NONE, "GPS: no module"},
        {UI_GPS_SEARCH, 3, UI_CLK_HAND, "GPS searching"},
        {UI_GPS_FIX, 7, UI_CLK_GPS, "GPS fix        7 sats"},
        {UI_GPS_FIX, 1, UI_CLK_GPS, "GPS fix         1 sat"},
        {UI_GPS_FIX, 0, UI_CLK_GPS, "GPS fix        0 sats"},
        {UI_GPS_FIX, 255, UI_CLK_GPS, "GPS fix      255 sats"},
        {UI_GPS_NONE, 7, UI_CLK_NONE, "clock not set"},
        {UI_GPS_NONE, 7, UI_CLK_SERVER, "clock: time server"},
        {UI_GPS_NONE, 7, UI_CLK_GPS, "clock: GPS"},
        {UI_GPS_NONE, 7, UI_CLK_HAND, "clock: set by hand"},
        {UI_GPS_NONE, 7, 200, "clock not set"},
        {200, 7, UI_CLK_SERVER, "clock: time server"}, // not a state: as no GPS
    };
    for (size_t i = 0; i < sizeof(R7) / sizeof(R7[0]); ++i) {
        m = b;
        m.gps_state = R7[i].gps;
        m.gps_sats = R7[i].sats;
        m.clock_src = R7[i].clk;
        CHECK(tracker_row(&m, 7, R7[i].row, false));
    }
    // The header is the common one: a client streaming, a restart pending.
    m = b;
    m.client = true;
    m.client_link = UI_LINK_USB;
    m.usb_mode = USB_MODE_SERIAL;
    CHECK(tracker_row(&m, 0, "TRACKER    WU>R   79%", false));
    printf("ok   tracker_rows\n");
}

static void test_recovery_everywhere(void)
{
    // I3 as a scenario: from every kind of state that takes input, VLONG then
    // LONG emits exactly RECOVER_LINKS.
    static const struct {
        int model; // 0 default, 1 saved USB serial, 2 AP down, 3 decoding on the node
        const char *path, *state;
    } T[] = {
        {0, "", "page:home"},           {0, "s", "page:wifi"},
        {0, "ss", "page:qr"},           {0, "sss", "page:usb"},
        {0, "ssss", "page:radio"},      {0, "sssss", "page:node"},
        {0, "l", "off"},                {0, "sl", "menu:wifi"},
        {0, "sls", "menu:wifi"},        {0, "sssl", "menu:usb"},
        {0, "ssssl", "menu:radio"},     {0, "sssssl", "menu:node"},
        {0, "slssl", "edit:channel"},   {0, "slssls", "edit:channel"},
        {0, "sssll", "edit:usb_mode"},  {0, "ssssll", "edit:frontend"},
        {0, "ssssslsl", "edit:screen"}, {0, "slsl", "confirm:wifi_off"},
        {0, "slsls", "confirm:wifi_off"}, {0, "ssslsl", "confirm:serial_once"},
        {0, "sssssll", "confirm:restart"}, {0, "sll", "newpass"},
        {0, "slls", "newpass"},         {0, "sssllsl", "restart_prompt"},
        {0, "sssllsls", "restart_prompt"}, {0, "v", "recovery"},
        {0, "vs", "recovery"},          {0, "slsslsl", "toast:channel"},
        {1, "slsl", "note:cant_wifi_off"}, {2, "slsssl", "note:wifi_is_off"},
        {2, "ssllsl", "note:cant_use_serial"},
        {3, "ssssss", "page:tracker"},  {3, "sssssss", "page:home"},
        {3, "ssssssl", "off"},          {3, "sssssl", "menu:node"},
    };
    for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); ++i) {
        ui_model_t m = fx_base();
        if (T[i].model == 1) {
            fx_usb_serial(&m);
        } else if (T[i].model == 2) {
            fx_ap_off(&m);
        } else if (T[i].model == 3) {
            fx_tracker(&m);
        }
        fx_start(&U, &m);
        ui_fx_t fx[4];
        play(&U, T[i].path, fx, 4);
        if (!is(&U, T[i].state)) {
            fprintf(stderr, "  FAIL path '%s' did not reach %s\n", T[i].path, T[i].state);
            ++failures;
            continue;
        }
        const int n = play(&U, "vl", fx, 4);
        if (n != 1 || fx[0].kind != UI_FX_RECOVER_LINKS) {
            fprintf(stderr, "  FAIL I3 from %s (path '%s'): %d effects, first %d\n", T[i].state, T[i].path, n,
                    n ? fx[0].kind : 0);
            ++failures;
        }
    }
    // A swallowed press (the screen was off) still delivers VLONG.
    ui_model_t m = fx_base();
    fx_start(&U, &m);
    play(&U, "l", NULL, 0);
    ui_event(&U, UI_BTN_DOWN, fx_now);
    CHECK(U.swallow);
    fx_now += 12000;
    ui_event(&U, UI_BTN_VLONG, fx_now);
    ui_fx_t fx[4];
    CHECK(is(&U, "recovery") && play(&U, "l", fx, 4) == 1 && fx[0].kind == UI_FX_RECOVER_LINKS);
    printf("ok   recovery_everywhere (%zu states)\n", sizeof(T) / sizeof(T[0]) + 1);
}

static void test_press_outlives_note(void)
{
    // §7.9: the press that dismisses a note or toast is used up, even when the
    // note times out while it is still held. The reproduction: "Turn Wi-Fi
    // off", its 1.5 s toast, a press 1.0 s in, held 1 s. The toast ends under
    // the press and the menu is back on "Wi-Fi AP off": the release (a LONG)
    // must not turn Wi-Fi on again, and row 1 says so all along.
    ui_fx_t fx[4];
    ui_model_t m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "slslsl", fx, 4) == 1 && fx[0].kind == UI_FX_SET_AP && fx[0].arg == 0);
    CHECK(is(&U, "toast:wifi_off"));
    const uint32_t shown = U.msg_until - UI_TOAST_MS;
    while (fx_now - shown < 1000) {
        fx_now += 10;
        ui_tick(&U, fx_now);
    }
    press_down(&U);
    CHECK(is(&U, "toast:wifi_off") && U.press_note && !U.swallow);
    press_hold_to(&U, 490);
    CHECK(is(&U, "toast:wifi_off"));
    press_hold_to(&U, 510);
    CHECK(is(&U, "menu:wifi") && U.cursor == 1 && row_is(&U, 3, ">Wi-Fi AP         off"));
    press_hold_to(&U, 1000);
    CHECK(row1_is(&U, 1000, "let go: ok", true));
    CHECK(press_up(&U, UI_BTN_LONG, fx) == 0);
    CHECK(is(&U, "menu:wifi") && U.cursor == 1 && U.m.ap_enabled == 0 && !U.swallow);
    // The next press is a fresh one: a hold there turns Wi-Fi on.
    CHECK(row1_is(&U, 1200, "let go: Wi-Fi on", true));
    CHECK(hold_ev(&U, UI_BTN_LONG, fx) == 1 && fx[0].kind == UI_FX_SET_AP && fx[0].arg == 1);

    // A tap that crosses the end of a 4 s note does not move the cursor.
    m = fx_base();
    fx_ap_off(&m);
    fx_start(&U, &m);
    CHECK(play(&U, "slsssl", fx, 4) == 0 && is(&U, "note:wifi_is_off"));
    while ((int32_t)(fx_now - (U.msg_until - 50)) < 0) {
        fx_now += 10;
        ui_tick(&U, fx_now);
    }
    press_down(&U);
    press_hold_to(&U, 150);
    CHECK(is(&U, "menu:wifi") && U.cursor == 0);
    CHECK(press_up(&U, UI_BTN_SHORT, fx) == 0 && is(&U, "menu:wifi") && U.cursor == 0 && U.taps == 0);
    // A hold across it does not open "New password" (its note again) either.
    CHECK(play(&U, "l", fx, 4) == 0 && is(&U, "note:wifi_is_off"));
    while ((int32_t)(fx_now - (U.msg_until - 600)) < 0) {
        fx_now += 10;
        ui_tick(&U, fx_now);
    }
    CHECK(hold_ev(&U, UI_BTN_LONG, fx) == 0 && is(&U, "menu:wifi") && U.cursor == 0);
    // Let go in time, the press dismisses the note as usual (G2).
    CHECK(play(&U, "l", fx, 4) == 0 && is(&U, "note:wifi_is_off"));
    press_down(&U);
    press_hold_to(&U, 1200);
    CHECK(row1_is(&U, 1200, "let go: ok", true) && is(&U, "note:wifi_is_off"));
    CHECK(press_up(&U, UI_BTN_LONG, fx) == 0 && is(&U, "menu:wifi"));

    // 10-20 s from a note still opens Recovery once the note has gone (G1).
    m = fx_base();
    fx_usb_serial(&m);
    fx_start(&U, &m);
    CHECK(play(&U, "slsl", fx, 4) == 0 && is(&U, "note:cant_wifi_off"));
    press_down(&U);
    press_hold_to(&U, 5000);
    CHECK(is(&U, "menu:wifi") && row1_is(&U, 5000, "let go: cancel  rec 5", false));
    press_hold_to(&U, 12000);
    CHECK(row1_is(&U, 12000, "let go: RECOVERY", true));
    CHECK(press_up(&U, UI_BTN_VLONG, fx) == 0 && is(&U, "recovery"));
    CHECK(hold_ev(&U, UI_BTN_LONG, fx) == 1 && fx[0].kind == UI_FX_RECOVER_LINKS);
    printf("ok   press_outlives_note\n");
}

// Boot at fx_t0 without a model (BOOT then lasts 5 s), or with one (1 s).
static void boot_only(const ui_model_t *m)
{
    fx_rand_reset();
    fx_now = fx_t0;
    ui_init(&U, fx_rand32, fx_now);
    if (m) {
        ui_set_model(&U, m, fx_now);
    }
}

static void test_press_from_locked(void)
{
    ui_fx_t fx[4];
    ui_model_t m = fx_base();
    // BOOT (G2): a hold that starts on the splash does not turn the screen
    // off once HOME shows; it is swallowed, so row 1 stays normal.
    boot_only(&m);
    fx_now += 600;
    ui_tick(&U, fx_now);
    press_down(&U);
    CHECK(is(&U, "boot") && U.swallow);
    press_hold_to(&U, 1200);
    CHECK(is(&U, "page:home") && row1_is(&U, 1200, "tap:next hold:scr off", false));
    CHECK(press_up(&U, UI_BTN_LONG, fx) == 0 && is(&U, "page:home") && ui_screen_on(&U));
    // A tap from the splash does not move the carousel.
    boot_only(&m);
    fx_now += 950;
    ui_tick(&U, fx_now);
    press_down(&U);
    press_hold_to(&U, 150);
    CHECK(press_up(&U, UI_BTN_SHORT, fx) == 0 && is(&U, "page:home"));
    CHECK(play(&U, "s", fx, 4) == 0 && is(&U, "page:wifi")); // the next one does
    // No model yet: BOOT ends at 5 s, same.
    boot_only(NULL);
    fx_now += 4500;
    ui_tick(&U, fx_now);
    press_down(&U);
    press_hold_to(&U, 1200);
    CHECK(is(&U, "page:home") && press_up(&U, UI_BTN_LONG, fx) == 0 && is(&U, "page:home") && ui_screen_on(&U));
    // 10-20 s from the splash still opens Recovery after it.
    boot_only(&m);
    fx_now += 200;
    press_down(&U);
    press_hold_to(&U, 12000);
    CHECK(row1_is(&U, 12000, "let go: RECOVERY", true));
    CHECK(press_up(&U, UI_BTN_VLONG, fx) == 0 && is(&U, "recovery"));
    CHECK(hold_ev(&U, UI_BTN_LONG, fx) == 1 && fx[0].kind == UI_FX_RECOVER_LINKS);

    // APPLYING: a press while "Wi-Fi off" runs, let go once its toast has
    // ended. The menu is on "Wi-Fi AP off" again, and a LONG there would turn
    // it back on: nothing happens.
    for (int late = 0; late < 2; ++late) {
        fx_start(&U, &m);
        CHECK(play(&U, "slsls", fx, 4) == 0 && is(&U, "confirm:wifi_off") && U.ccur == 1);
        fx_ev(&U, UI_BTN_LONG);
        ui_fx_t taken;
        CHECK(is(&U, "applying") && ui_take_fx(&U, &taken) && taken.kind == UI_FX_SET_AP && taken.arg == 0);
        press_down(&U);
        CHECK(U.swallow);
        press_hold_to(&U, 300);
        ui_fx_done(&U, true, NULL, fx_now);
        CHECK(is(&U, "toast:wifi_off"));
        if (late) {
            press_hold_to(&U, 2000); // the toast ended at 1800
            CHECK(is(&U, "menu:wifi") && U.cursor == 1 && row1_is(&U, 2000, "tap:move hold:select", false));
            CHECK(press_up(&U, UI_BTN_LONG, fx) == 0 && is(&U, "menu:wifi") && U.m.ap_enabled == 0);
        } else {
            // Let go while the toast shows: it stays its 1.5 s (used up).
            press_hold_to(&U, 1200);
            CHECK(press_up(&U, UI_BTN_LONG, fx) == 0 && is(&U, "toast:wifi_off"));
            wait_ms(&U, 1600);
            CHECK(is(&U, "menu:wifi"));
        }
    }
    // RESTARTING: a failed restart shows FAILED; a press from the RESTARTING
    // screen does not dismiss it.
    fx_start(&U, &m);
    CHECK(play(&U, "sssssll", fx, 4) == 0 && is(&U, "confirm:restart"));
    CHECK(play(&U, "s", fx, 4) == 0 && U.ccur == 1);
    fx_ev(&U, UI_BTN_LONG);
    ui_fx_t taken;
    CHECK(is(&U, "restarting") && ui_take_fx(&U, &taken) && taken.kind == UI_FX_RESTART);
    press_down(&U);
    press_hold_to(&U, 300);
    ui_fx_done(&U, false, "ESP_FAIL", fx_now);
    CHECK(is(&U, "note:failed"));
    press_hold_to(&U, 1200);
    CHECK(press_up(&U, UI_BTN_LONG, fx) == 0 && is(&U, "note:failed"));
    wait_ms(&U, 4000);
    CHECK(is(&U, "menu:node"));
    printf("ok   press_from_locked (BOOT, APPLYING, RESTARTING)\n");
}

static void test_prompt_set_back(void)
{
    // §7.7: RESTART TO APPLY closes when the setting it is about is set back
    // from the web, so "Restart now" cannot restart for nothing.
    ui_fx_t fx[4];
    ui_info_t info;
    for (int how = 0; how < 4; ++how) {
        ui_model_t m = fx_base();
        fx_start(&U, &m);
        CHECK(play(&U, "sssllsl", fx, 4) == 1 && fx[0].kind == UI_FX_SET_USB_MODE && fx[0].arg == USB_MODE_SERIAL);
        CHECK(is(&U, "restart_prompt") && play(&U, "s", fx, 4) == 0 && U.ccur == 1);
        m.usb_mode = USB_MODE_SERIAL; // the firmware's next model: still pending
        ui_set_model(&U, &m, fx_now);
        CHECK(is(&U, "restart_prompt") && U.ccur == 1 && row_is(&U, 3, "= serial. It runs"));
        m.usb_mode = USB_MODE_NETWORK; // set back from the web
        if (how >= 2) {
            // "Restart now" is held as it happens: the release is used up,
            // whether it comes during the toast or after it.
            press_down(&U);
            press_hold_to(&U, 400);
        } else {
            fx_now += 400;
        }
        ui_set_model(&U, &m, fx_now);
        CHECK(is(&U, "toast:change_cancelled") && row_is(&U, 0, "USB SETUP") && row_is(&U, 3, "change cancelled"));
        ui_get_info(&U, &info);
        CHECK(info.pending_restart == 0 && !ui_take_fx(&U, &fx[0]));
        switch (how) {
        case 0: // a hold dismisses the toast; nothing restarts
            CHECK(play(&U, "l", fx, 4) == 0 && is(&U, "menu:usb") && U.cursor == 0);
            break;
        case 1: // left alone, it times out into the menu
            wait_ms(&U, 1600);
            CHECK(is(&U, "menu:usb") && U.cursor == 0);
            break;
        case 2:
            CHECK(row1_is(&U, 1200, "", false)); // the toast's own row 1
            press_hold_to(&U, 1200);
            CHECK(press_up(&U, UI_BTN_LONG, fx) == 0 && is(&U, "toast:change_cancelled"));
            break;
        default:
            press_hold_to(&U, 3000); // the toast ended at 1900
            CHECK(is(&U, "menu:usb") && U.cursor == 0);
            CHECK(press_up(&U, UI_BTN_LONG, fx) == 0 && is(&U, "menu:usb"));
            break;
        }
    }
    // Only that setting counts: the front end set back leaves a USB prompt
    // open, and USB set back closes it while a front-end change waits (R).
    ui_model_t m = fx_base();
    m.frontend = FRONTEND_TESTGEN_IQ; // saved from the web
    fx_start(&U, &m);
    CHECK(play(&U, "sssllsl", fx, 4) == 1 && is(&U, "restart_prompt"));
    m.usb_mode = USB_MODE_SERIAL;
    m.frontend = FRONTEND_LR2021;
    ui_set_model(&U, &m, fx_now);
    CHECK(is(&U, "restart_prompt"));
    m.frontend = FRONTEND_TESTGEN_IQ;
    m.usb_mode = USB_MODE_NETWORK;
    ui_set_model(&U, &m, fx_now);
    ui_get_info(&U, &info);
    CHECK(is(&U, "toast:change_cancelled") && info.pending_restart == SETTINGS_PENDING_FRONTEND);
    // A front-end prompt follows a web change to another pending value, stays
    // for a change elsewhere, and closes when the front end is set back.
    m = fx_base();
    fx_start(&U, &m);
    CHECK(play(&U, "ssssllsl", fx, 4) == 1 && fx[0].kind == UI_FX_SET_FRONTEND && is(&U, "restart_prompt"));
    CHECK(row_is(&U, 3, "TEST IQ. It runs"));
    m.frontend = FRONTEND_TESTGEN_EDGES;
    ui_set_model(&U, &m, fx_now);
    CHECK(is(&U, "restart_prompt") && row_is(&U, 3, "TEST FSK. It runs"));
    m.usb_mode = USB_MODE_SERIAL;
    ui_set_model(&U, &m, fx_now);
    CHECK(is(&U, "restart_prompt"));
    m.frontend = FRONTEND_LR2021;
    ui_set_model(&U, &m, fx_now);
    ui_get_info(&U, &info);
    CHECK(is(&U, "toast:change_cancelled") && row_is(&U, 0, "RADIO SETUP") &&
          info.pending_restart == SETTINGS_PENDING_USB_MODE);
    wait_ms(&U, 1600);
    CHECK(is(&U, "menu:radio") && U.cursor == 0);
    // CONFIRM(RESTART) keeps its choice when its reason goes: a restart is
    // still a restart (rows 4-5 just drop the "Applies:" line).
    m = fx_base();
    m.usb_mode = USB_MODE_SERIAL;
    fx_start(&U, &m);
    CHECK(play(&U, "sssssll", fx, 4) == 0 && is(&U, "confirm:restart") && row_is(&U, 4, "Applies: USB port ="));
    m.usb_mode = USB_MODE_NETWORK;
    ui_set_model(&U, &m, fx_now);
    CHECK(is(&U, "confirm:restart") && row_is(&U, 4, "") && row_is(&U, 5, ""));
    printf("ok   prompt_set_back\n");
}

// A state that ends by itself: 0 the "Wi-Fi off" toast (then the menu on
// "Wi-Fi AP off"), 1 the WI-FI IS OFF note (then the menu on New password),
// 2 BOOT without a model (5 s, then HOME), 3 APPLYING (the effect finishes,
// then its toast). Returns when it ends (for 3: when the effect reports).
static uint32_t self_ending(int kind)
{
    ui_fx_t fx[4];
    ui_model_t m = fx_base();
    switch (kind) {
    case 0:
        fx_start(&U, &m);
        play(&U, "slslsl", fx, 4);
        CHECK(is(&U, "toast:wifi_off"));
        return U.msg_until;
    case 1:
        fx_ap_off(&m);
        fx_start(&U, &m);
        play(&U, "slsssl", fx, 4);
        CHECK(is(&U, "note:wifi_is_off"));
        return U.msg_until;
    case 2:
        boot_only(NULL);
        return fx_t0 + UI_BOOT_MAX_MS;
    default:
        fx_start(&U, &m);
        play(&U, "slsls", fx, 4);
        fx_ev(&U, UI_BTN_LONG);
        CHECK(is(&U, "applying") && ui_take_fx(&U, fx));
        return fx_now + 20000;
    }
}

static void test_held_presses(void)
{
    // §15.4: every gesture, started at several points before such an end so
    // that it passes under the press, ticking every 10 ms. The release never
    // acts on what follows (I7, checked in press_up), it does what the screen
    // would have done without it, and row 1 never promises otherwise; 10-20 s
    // still opens Recovery.
    static const ui_btn_event_t EV[] = {UI_BTN_SHORT, UI_BTN_TOO_SHORT, UI_BTN_LONG, UI_BTN_CANCEL, UI_BTN_VLONG};
    static const uint32_t MAX_BEFORE[4] = {UI_TOAST_MS - 10, UI_NOTE_MS - 10, UI_BOOT_MAX_MS - 10, 20000};
    static ui_t ghost;
    const long i7 = I7_N;
    int presses = 0;
    for (int kind = 0; kind < 4; ++kind) {
        for (size_t e = 0; e < sizeof(EV) / sizeof(EV[0]); ++e) {
            const uint32_t held = fx_hold_ms(EV[e]);
            const uint32_t BEFORE[3] = {10, held / 2, held - 10};
            for (int b = 0; b < 3; ++b) {
                const uint32_t before = BEFORE[b] < MAX_BEFORE[kind] ? BEFORE[b] : MAX_BEFORE[kind];
                const uint32_t end = self_ending(kind);
                while ((int32_t)(fx_now - (end - before)) < 0) {
                    fx_now += 10;
                    ui_tick(&U, fx_now);
                }
                const char *from = ui_state_name(&U);
                press_down(&U);
                bool done = kind != 3;
                while (fx_now - P_DOWN < held) {
                    fx_now += UI_BTN_SAMPLE_MS;
                    if (!done && (int32_t)(fx_now - end) >= 0) {
                        ui_fx_done(&U, true, NULL, fx_now);
                        done = true;
                    }
                    ui_tick(&U, fx_now);
                    if (fx_now - P_DOWN == held - 10 && EV[e] == UI_BTN_LONG) {
                        ui_screen_t s;
                        ui_view(&U, fx_hold_at(held - 10), fx_now, &s);
                        const bool ok = kind <= 1 ? !strcmp(s.row[1], "let go: ok           ") && (s.inv_rows & 2u)
                                                  : strncmp(s.row[1], "let go:", 7) && !(s.inv_rows & 2u);
                        if (!ok) {
                            fprintf(stderr, "  FAIL held %s from %s: row 1 '%s' in %s\n", "LONG", from, s.row[1],
                                    ui_state_name(&U));
                            ++failures;
                        }
                    }
                }
                CHECK(done);
                ghost = U;
                ui_fx_t fx;
                const int n = press_up(&U, EV[e], &fx);
                ui_tick(&ghost, fx_now);
                ++presses;
                if (EV[e] == UI_BTN_VLONG) {
                    CHECK(n == 0 && is(&U, "recovery"));
                    CHECK(hold_ev(&U, UI_BTN_LONG, &fx) == 1 && fx.kind == UI_FX_RECOVER_LINKS);
                } else if (n != 0 || strcmp(ui_state_name(&U), ui_state_name(&ghost)) || U.cursor != ghost.cursor) {
                    fprintf(stderr, "  FAIL held %d ms from %s (%u ms before its end): %d effects, %s, want %s\n",
                            (int)held, from, (unsigned)before, n, ui_state_name(&U), ui_state_name(&ghost));
                    ++failures;
                }
            }
        }
    }
    printf("ok   held_presses (%d presses across toast, note, BOOT and effect ends; I7 x%ld)\n", presses, I7_N - i7);
}

// ---------------------------------------------------------------- properties

typedef struct {
    ui_t u;
    ui_model_t dev; // what the device really runs
    uint32_t now;
} node_t;

static bool default_forbidden(const ui_fx_t *fx)
{
    switch (fx->kind) {
    case UI_FX_SET_AP:
        return fx->arg == 0;
    case UI_FX_SET_CHANNEL:
    case UI_FX_SET_PASS:
    case UI_FX_SET_USB_MODE:
    case UI_FX_SET_FRONTEND:
    case UI_FX_SET_SCREEN:
    case UI_FX_RESTART:
    case UI_FX_SERIAL_ONCE:
        return true;
    default:
        return false;
    }
}

static bool links_ok_for(const ui_model_t *m, const ui_fx_t *fx)
{
    node_settings_t before, next;
    memset(&before, 0, sizeof(before));
    before.ap_enabled = m->ap_enabled;
    before.usb_mode = m->usb_mode;
    next = before;
    if (fx->kind == UI_FX_SET_AP) {
        next.ap_enabled = (uint8_t)fx->arg;
    } else if (fx->kind == UI_FX_SET_USB_MODE) {
        next.usb_mode = (uint8_t)fx->arg;
    }
    return settings_links_ok(&next, &before, m->has_usb_otg, m->usb_net_running);
}

// The firmware: settings_update (which applies the same link rule) and the
// live part of the effect, on the device model.
static bool dev_apply(ui_model_t *d, const ui_fx_t *fx)
{
    if ((fx->kind == UI_FX_SET_AP || fx->kind == UI_FX_SET_USB_MODE) && !links_ok_for(d, fx)) {
        return false;
    }
    switch (fx->kind) {
    case UI_FX_SET_AP:
        d->ap_enabled = (uint8_t)fx->arg;
        d->ap_up = d->ap_enabled || d->ap_forced;
        if (!d->ap_up) {
            d->stations = 0;
            if (d->client_link == UI_LINK_WIFI) {
                d->client = false;
            }
        }
        break;
    case UI_FX_SET_CHANNEL:
        d->ap_channel = (uint8_t)fx->arg;
        break;
    case UI_FX_SET_PASS:
        snprintf(d->pass, sizeof(d->pass), "%s", fx->pass);
        break;
    case UI_FX_SET_SCREEN:
        d->screen_off = (uint8_t)fx->arg;
        break;
    case UI_FX_SET_USB_MODE:
        d->usb_mode = (uint8_t)fx->arg;
        break;
    case UI_FX_SET_FRONTEND:
        d->frontend = (uint8_t)fx->arg;
        break;
    case UI_FX_RECOVER_LINKS:
        d->ap_enabled = 1;
        d->ap_up = true;
        if (d->has_usb_otg) {
            d->usb_mode = USB_MODE_NETWORK;
        }
        break;
    default:
        break;
    }
    return true;
}

typedef struct {
    long nodes, effects, i3, i4;
    int kinds[16];
} stats_t;

static stats_t ST;
static ui_fx_t LAST_FX; // the effect after_event() ran last

// After a button event: take at most one effect, check I1/I2/I5/I6, run it.
// Returns the effect kind (UI_FX_NONE if none).
static ui_fx_kind_t after_event(node_t *n, ui_btn_event_t ev, uint8_t pre_st, uint16_t pre_taps)
{
    ui_fx_t fx;
    if (!ui_take_fx(&n->u, &fx)) {
        return UI_FX_NONE;
    }
    ++ST.effects;
    ++ST.kinds[fx.kind & 15];
    LAST_FX = fx;
    // Effects come only from a LONG (I2: never from a SHORT).
    if (ev != UI_BTN_LONG) {
        fprintf(stderr, "  FAIL effect %d from event %d in %s\n", fx.kind, ev, ui_state_name(&n->u));
        ++failures;
    }
    // I1: the default is safe.
    if (ev == UI_BTN_LONG && pre_st != UI_ST_RECOVERY && pre_taps == 0 && default_forbidden(&fx)) {
        fprintf(stderr, "  FAIL I1: effect %d (arg %ld) from a LONG with no tap\n", fx.kind, (long)fx.arg);
        ++failures;
    }
    // I5: at most one outstanding; input meanwhile emits nothing.
    CHECK(!ui_take_fx(&n->u, &fx) || fx.kind == UI_FX_NONE);
    {
        static ui_t probe;
        probe = n->u;
        ui_event(&probe, UI_BTN_DOWN, n->now);
        ui_event(&probe, UI_BTN_LONG, n->now + 1000);
        ui_fx_t f2;
        CHECK(!ui_take_fx(&probe, &f2));
    }
    // I6: link-removing effects satisfy the rule for the model of the moment.
    if ((fx.kind == UI_FX_SET_AP && fx.arg == 0) || (fx.kind == UI_FX_SET_USB_MODE && fx.arg == USB_MODE_SERIAL)) {
        if (!links_ok_for(&n->u.m, &fx)) {
            fprintf(stderr, "  FAIL I6: effect %d arg %ld breaks the link rule\n", fx.kind, (long)fx.arg);
            ++failures;
        }
    }
    const bool ok = dev_apply(&n->dev, &fx);
    n->now += 30;
    ui_fx_done(&n->u, ok, ok ? NULL : "ESP_ERR_INVALID_STATE", n->now);
    ui_set_model(&n->u, &n->dev, n->now);
    return fx.kind;
}

enum { G_SHORT, G_TOO_SHORT, G_LONG, G_CANCEL, G_VLONG, G_WAIT, G_N };
static const ui_btn_event_t G_EV[G_N] = {UI_BTN_SHORT, UI_BTN_TOO_SHORT, UI_BTN_LONG,
                                         UI_BTN_CANCEL, UI_BTN_VLONG, UI_BTN_NONE};

// One gesture with the firmware's timing (ticks during the hold). Returns the
// effect it caused.
static ui_fx_kind_t gesture(node_t *n, int g)
{
    if (g == G_WAIT) {
        for (int i = 0; i < 31; ++i) {
            n->now += 1000;
            ui_tick(&n->u, n->now);
        }
        ui_fx_t fx;
        CHECK(!ui_take_fx(&n->u, &fx)); // time alone never emits
        return UI_FX_NONE;
    }
    const ui_btn_event_t ev = G_EV[g];
    ui_event(&n->u, UI_BTN_DOWN, n->now);
    const mark_t at_down = press_mark(&n->u);
    const uint32_t hold = fx_hold_ms(ev);
    for (uint32_t t = 1000; t < hold; t += 1000) {
        ui_tick(&n->u, n->now + t);
    }
    n->now += hold;
    const uint8_t pre_st = n->u.st;
    const uint16_t pre_taps = n->u.taps;
    // I7: notes and toasts can time out under a CANCEL or VLONG hold here.
    const bool gone = press_gone(&at_down, &n->u);
    static ui_t pre;
    if (gone) {
        pre = n->u;
    }
    ui_event(&n->u, ev, n->now);
    i7_check(gone, &pre, &n->u, ev, "search");
    const ui_fx_kind_t k = after_event(n, ev, pre_st, pre_taps);
    n->now += 20;
    ui_tick(&n->u, n->now);
    return k;
}

static bool locked(const ui_t *u)
{
    return u->st == UI_ST_BOOT || u->st == UI_ST_APPLYING || u->st == UI_ST_RESTARTING;
}

static void check_i3_i4(const node_t *n)
{
    static node_t c;
    if (!locked(&n->u)) {
        // I3: VLONG then LONG emits exactly RECOVER_LINKS.
        c = *n;
        const ui_fx_kind_t a = gesture(&c, G_VLONG);
        const ui_fx_kind_t b = gesture(&c, G_LONG);
        if (a != UI_FX_NONE || b != UI_FX_RECOVER_LINKS) {
            fprintf(stderr, "  FAIL I3 from %s: %d then %d\n", ui_state_name(&n->u), a, b);
            ++failures;
        }
        ++ST.i3;
    }
    if (n->u.st != UI_ST_RESTARTING) {
        // I4: 40 s of ticks with no input reach PAGE or OFF.
        c = *n;
        for (int i = 0; i < 40; ++i) {
            c.now += 1000;
            ui_tick(&c.u, c.now);
        }
        if (c.u.st != UI_ST_PAGE && c.u.st != UI_ST_OFF) {
            fprintf(stderr, "  FAIL I4 from %s: still %s after 40 s\n", ui_state_name(&n->u), ui_state_name(&c.u));
            ++failures;
        }
        ++ST.i4;
    }
}

static void search(const node_t *n, int depth)
{
    ++ST.nodes;
    check_i3_i4(n);
    if (depth == 0 || n->u.st == UI_ST_RESTARTING) {
        return;
    }
    node_t c;
    for (int g = 0; g < G_N; ++g) {
        c = *n;
        gesture(&c, g);
        search(&c, depth - 1);
    }
}

static ui_model_t bfs_variant(int k)
{
    ui_model_t m = fx_base();
    switch (k) {
    case 1: // AP down
        fx_ap_off(&m);
        break;
    case 2: // usb_mode serial (this boot and saved): AP forced on
        fx_usb_serial(&m);
        break;
    case 3: // no OTG
        m.has_usb_otg = false;
        m.usb_net_running = m.usb_host = false;
        m.ap_forced = true;
        m.client_link = UI_LINK_WIFI;
        break;
    case 4: // listen mode scan: RADIO SETUP has Rescan
        m.listen_mode = LISTEN_SCAN;
        m.mode = "scan";
        break;
    case 5: // decoding on the node: the carousel has TRACKER
        fx_tracker(&m);
        break;
    default:
        break;
    }
    return m;
}

#define N_BFS_VARIANTS 6

static void test_search(int depth, uint32_t t0)
{
    // §15.5's four variants, plus listen mode scan so Rescan is searched too,
    // and decoding on the node so TRACKER (7 gestures from boot) is.
    static const char *const NAMES[N_BFS_VARIANTS] = {"default", "AP down", "usb_mode serial", "no OTG",
                                                      "listen scan", "tracker"};
    static node_t root;
    for (int k = 0; k < N_BFS_VARIANTS; ++k) {
        memset(&ST, 0, sizeof(ST));
        const long i7 = I7_N;
        root.dev = bfs_variant(k);
        fx_rand_reset();
        ui_init(&root.u, fx_rand32, t0);
        root.now = t0;
        ui_set_model(&root.u, &root.dev, t0);
        // BOOT itself, then the first page.
        check_i3_i4(&root);
        root.now = t0 + 1000;
        ui_tick(&root.u, root.now);
        const int before = failures;
        search(&root, depth);
        printf("%s search depth %d, %-15s: %ld sequences, %ld effects (I3 x%ld, I4 x%ld, I7 x%ld, rescan x%d)\n",
               failures > before ? "FAIL" : "ok  ", depth, NAMES[k], ST.nodes, ST.effects, ST.i3, ST.i4, I7_N - i7,
               ST.kinds[UI_FX_RESCAN]);
    }
}

// ---------------------------------------------------------------- monkey

typedef struct {
    uint64_t s;
} rng_t;

static uint64_t rng64(rng_t *r)
{
    uint64_t z = (r->s += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

static double rngu(rng_t *r)
{
    return (double)(rng64(r) >> 11) * (1.0 / 9007199254740992.0);
}

static uint32_t log_uniform(rng_t *r, double lo, double hi)
{
    return (uint32_t)(lo * pow(hi / lo, rngu(r)));
}

static rng_t monkey_rng;
static uint32_t monkey_rand32(void)
{
    return (uint32_t)rng64(&monkey_rng);
}

typedef struct {
    long timelines, with_effect, pocket, pocket_effect, mixed_risky, pocket_risky, scan, tracker;
    long on_tracker; // timelines that showed the TRACKER page
    long kinds[16];
    long presses, events[8];
    long i7; // releases that came after the state their press began in
} monkey_t;

// What I3/I4 depend on: a new value means a state the checks have not seen
// on this timeline yet.
static uint64_t state_sig(const ui_t *u)
{
    return (uint64_t)u->st | (uint64_t)u->page << 4 | (uint64_t)u->menu << 8 | (uint64_t)u->cursor << 12 |
           (uint64_t)u->ccur << 16 | (uint64_t)u->edit_kind << 20 | (uint64_t)u->edit_val << 24 |
           (uint64_t)u->confirm_kind << 32 | (uint64_t)u->msg_id << 36 | (uint64_t)u->swallow << 44 |
           (uint64_t)(u->taps > 0) << 45 | (uint64_t)u->screen_on << 46;
}

// A press length: pocket squeezes are all >= 800 ms; otherwise a mix of taps,
// holds and everything else.
static uint32_t press_len(rng_t *r, bool pocket)
{
    if (pocket) {
        return log_uniform(r, 800, 25000);
    }
    const double p = rngu(r);
    if (p < 0.40) {
        return 40 + (uint32_t)(rngu(r) * 400);
    }
    if (p < 0.65) {
        return 850 + (uint32_t)(rngu(r) * 2500);
    }
    if (p < 0.72) {
        return 480 + (uint32_t)(rngu(r) * 360);
    }
    if (p < 0.80) {
        return 3900 + (uint32_t)(rngu(r) * 6300);
    }
    if (p < 0.85) {
        return 9900 + (uint32_t)(rngu(r) * 10300);
    }
    return log_uniform(r, 10, 25000);
}

static uint32_t gap_len(rng_t *r)
{
    const double p = rngu(r);
    if (p < 0.6) {
        return 10 + (uint32_t)(rngu(r) * 1500);
    }
    return log_uniform(r, 10, 90000);
}

// The firmware after a restart: the saved values become the boot values.
static void dev_reboot(ui_model_t *d, bool serial_once)
{
    d->boot_usb_mode = d->usb_mode;
    d->boot_frontend = d->frontend;
    d->usb_serial_once = serial_once;
    d->usb_failed = false;
    d->usb_net_running = d->has_usb_otg && !serial_once && d->usb_mode == USB_MODE_NETWORK;
    d->usb_host = d->usb_net_running;
    d->ap_forced = !d->usb_net_running;
    d->ap_up = d->ap_enabled || d->ap_forced;
    d->client = false;
    d->stations = d->ap_up ? 1 : 0;
}

static void monkey_one(uint64_t seed, monkey_t *mk)
{
    static node_t n;
    rng_t r = {seed * 0x2545f4914f6cdd1dull + 1};
    const bool pocket = (seed & 1) != 0;
    n.dev = bfs_variant((int)(rng64(&r) % 4));
    if ((seed >> 4) & 1) { // every variant also with Rescan in RADIO SETUP
        n.dev.listen_mode = LISTEN_SCAN;
        n.dev.mode = "scan";
        ++mk->scan;
    }
    if ((seed >> 5) & 1) { // ... and with the TRACKER page
        fx_tracker(&n.dev);
        ++mk->tracker;
    }
    monkey_rng.s = seed ^ 0xabcdef;
    ui_init(&n.u, monkey_rand32, 0);
    ui_btn_t b;
    ui_btn_init(&b, false, 0);
    n.now = 0;
    uint32_t press_at = 1500 + gap_len(&r), press_end = press_at + press_len(&r, pocket);
    uint32_t next_model = 0, next_link = 20000 + (uint32_t)(rngu(&r) * 120000);
    bool any_effect = false, bad_pocket = false, any_risky = false, saw_tracker = false;
    const uint32_t end = 600000, idle_end = end + 90000;
    uint64_t last_sig = ~0ull;
    mark_t at_down;
    bool down_live = false; // a DOWN reached the UI and its release has not
    static ui_t pre;
    ++mk->presses;
    while (n.now < idle_end) {
        const bool input = n.now < end;
        bool raw = input && n.now >= press_at && n.now < press_end;
        // Contact bounce right after the press edge.
        if (input && n.now >= press_at && n.now < press_at + 20 && ((seed >> 3) & 1)) {
            raw = (n.now - press_at) != 10;
        }
        const ui_btn_event_t ev = ui_btn_feed(&b, raw, n.now);
        if (ev != UI_BTN_NONE) {
            ++mk->events[ev & 7];
            const uint8_t pre_st = n.u.st;
            const uint16_t pre_taps = n.u.taps;
            // I7: the release acts only on the state its DOWN arrived in.
            const bool gone = ev != UI_BTN_DOWN && down_live && press_gone(&at_down, &n.u);
            if (gone) {
                pre = n.u;
            }
            ui_event(&n.u, ev, n.now);
            if (ev == UI_BTN_DOWN) {
                at_down = press_mark(&n.u);
                down_live = true;
            } else {
                down_live = false;
                const int before = failures;
                i7_check(gone, &pre, &n.u, ev, "monkey");
                mk->i7 += gone && n.u.st != UI_ST_RECOVERY;
                if (failures > before) {
                    fprintf(stderr, "  ... monkey seed %llu at %lu ms\n", (unsigned long long)seed,
                            (unsigned long)n.now);
                }
            }
            const ui_fx_kind_t k = after_event(&n, ev, pre_st, pre_taps);
            if (k != UI_FX_NONE) {
                ++mk->kinds[k & 15];
                if (k != UI_FX_SET_SCREEN) {
                    any_effect = true;
                }
                const bool risky = k == UI_FX_RESTART || k == UI_FX_SERIAL_ONCE || k == UI_FX_SET_PASS ||
                                   (k == UI_FX_SET_AP && LAST_FX.arg == 0);
                if (pocket && risky) {
                    bad_pocket = true;
                }
                any_risky |= risky;
                if (raw) {
                    ui_btn_disarm(&b);
                }
                if (k == UI_FX_RESTART || k == UI_FX_SERIAL_ONCE) {
                    dev_reboot(&n.dev, k == UI_FX_SERIAL_ONCE);
                    ui_init(&n.u, monkey_rand32, n.now);
                    ui_btn_init(&b, raw, n.now);
                    next_model = n.now;
                    down_live = false;
                }
            }
        }
        if (n.now >= press_end && input) {
            press_at = press_end + gap_len(&r);
            press_end = press_at + press_len(&r, pocket);
            ++mk->presses;
        }
        if (n.now >= next_link && input) {
            // A link event: a client or a phone comes or goes.
            if (rngu(&r) < 0.5) {
                n.dev.client = !n.dev.client;
                n.dev.client_link = n.dev.usb_net_running ? UI_LINK_USB : UI_LINK_WIFI;
            } else if (n.dev.ap_up) {
                n.dev.stations = n.dev.stations ? 0 : 1;
            }
            next_link = n.now + 10000 + (uint32_t)(rngu(&r) * 120000);
        }
        if (n.now >= next_model) {
            ui_set_model(&n.u, &n.dev, n.now);
            next_model = n.now + 500;
        }
        ui_tick(&n.u, n.now);
        ui_fx_t fx;
        CHECK(!ui_take_fx(&n.u, &fx));
        // I3 and I4 from every state this timeline reaches (after events,
        // timeouts and model changes alike), on a copy.
        const uint64_t sg = state_sig(&n.u);
        if (sg != last_sig) {
            last_sig = sg;
            saw_tracker |= n.u.st == UI_ST_PAGE && n.u.page == UI_PG_TRACKER;
            const int before = failures;
            check_i3_i4(&n);
            if (failures > before) {
                fprintf(stderr, "  ... monkey seed %llu at %lu ms\n", (unsigned long long)seed, (unsigned long)n.now);
            }
        }
        // Sample every 10 ms while anything can happen; 100 ms while idle.
        const bool quiet = !raw && b.armed && !b.down && (uint32_t)(n.now - b.raw_since) > 600 &&
                           (!input || n.now + 200 < press_at);
        n.now += quiet ? 100 : UI_BTN_SAMPLE_MS;
    }
    if (n.u.st != UI_ST_PAGE && n.u.st != UI_ST_OFF) {
        fprintf(stderr, "  FAIL monkey seed %llu: %s after 90 s idle\n", (unsigned long long)seed,
                ui_state_name(&n.u));
        ++failures;
    }
    // I3 at the end of every timeline: blind recovery still works.
    if (!locked(&n.u)) {
        static node_t c;
        c = n;
        const ui_fx_kind_t a = gesture(&c, G_VLONG);
        const ui_fx_kind_t k = gesture(&c, G_LONG);
        if (a != UI_FX_NONE || k != UI_FX_RECOVER_LINKS) {
            fprintf(stderr, "  FAIL monkey seed %llu: I3 gave %d then %d\n", (unsigned long long)seed, a, k);
            ++failures;
        }
    }
    if (bad_pocket) {
        fprintf(stderr, "  FAIL monkey seed %llu: a pocket timeline emitted a risky effect\n",
                (unsigned long long)seed);
        ++failures;
    }
    ++mk->timelines;
    mk->pocket += pocket;
    mk->with_effect += any_effect;
    mk->pocket_effect += pocket && any_effect;
    mk->mixed_risky += !pocket && any_risky;
    mk->pocket_risky += pocket && any_risky;
    mk->on_tracker += saw_tracker;
}

static void test_monkey(long count)
{
    monkey_t mk;
    memset(&mk, 0, sizeof(mk));
    memset(&ST, 0, sizeof(ST));
    const int before = failures;
    for (long i = 0; i < count; ++i) {
        monkey_one((uint64_t)i + 1, &mk);
    }
    const long mixed = mk.timelines - mk.pocket;
    printf("%s monkey: %ld timelines x 10 min (%ld pocket: every press >= 800 ms; %ld listen scan; %ld with "
           "TRACKER, shown on %ld), %ld presses\n",
           failures > before ? "FAIL" : "ok  ", mk.timelines, mk.pocket, mk.scan, mk.tracker, mk.on_tracker,
           mk.presses);
    CHECK(count < 100 || mk.on_tracker > 0);
    printf("     I3 checked from %ld states, I4 from %ld (every state change on every timeline)\n", ST.i3, ST.i4);
    printf("     I7: %ld releases came after the state their press began in, none acted\n", mk.i7);
    printf("     any non-screen effect: %.1f%% of mixed, %.1f%% of pocket timelines (Recovery's links-on "
           "counts)\n",
           mixed ? 100.0 * (mk.with_effect - mk.pocket_effect) / mixed : 0.0,
           mk.pocket ? 100.0 * mk.pocket_effect / mk.pocket : 0.0);
    printf("     restart/serial/new password/Wi-Fi off: %.1f%% of mixed, %ld of %ld pocket timelines\n",
           mixed ? 100.0 * mk.mixed_risky / mixed : 0.0, mk.pocket_risky, mk.pocket);
    static const char *const K[] = {"none", "set_ap", "channel", "pass", "screen", "usb_mode", "frontend",
                                    "rescan", "restart", "serial_once", "recover"};
    printf("     effects:");
    for (int k = 1; k <= UI_FX_RECOVER_LINKS; ++k) {
        printf(" %s %ld", K[k], mk.kinds[k]);
    }
    printf("\n");
}

static void scenarios(void)
{
    test_carousel();
    test_screen_off_wake();
    test_wifi_off();
    test_wifi_on();
    test_channel();
    test_newpass();
    test_usb_serial();
    test_serial_once();
    test_timeouts();
    test_failure();
    test_web_change();
    test_press_counts();
    test_hold_feedback();
    test_boot_splash();
    test_home_row4();
    test_rescan();
    test_tracker();
    test_tracker_rows();
    test_recovery_everywhere();
    test_press_outlives_note();
    test_press_from_locked();
    test_prompt_set_back();
    test_held_presses();
}

int main(int argc, char **argv)
{
    // --soak: only the 100k-timeline monkey; --monkey N: only N timelines.
    const bool soak = argc > 1 && !strcmp(argv[1], "--soak");
    const long only = argc > 2 && !strcmp(argv[1], "--monkey") ? atol(argv[2]) : 0;
    if (only > 0) {
        test_monkey(only);
    } else if (!soak) {
        // From 0 ms; then from 20 s before the uint32 millisecond wrap (~49.7
        // days of uptime), so the longer timelines and the search cross it;
        // then the scenarios alone from 1.5 s before it, so nearly every
        // check runs after it (BOOT ends 500 ms before the wrap).
        static const uint32_t T0[3] = {0, UINT32_MAX - 20000u, UINT32_MAX - 1500u};
        for (int pass = 0; pass < 3; ++pass) {
            fx_t0 = T0[pass];
            if (pass) {
                printf("---- again from %lu ms, %lu ms before the uint32 wrap\n", (unsigned long)fx_t0,
                       (unsigned long)(UINT32_MAX - fx_t0));
            }
            AFTER_WRAP = 0;
            scenarios();
            if (pass) {
                printf("     %ld scenario state checks ran after the clock wrapped\n", AFTER_WRAP);
                CHECK(AFTER_WRAP > (pass == 1 ? 10 : 300));
            } else {
                test_generator(); // no clock
            }
            if (pass < 2) {
                test_search(8, fx_t0);
            }
        }
        fx_t0 = 0;
    }
    if (only <= 0) {
        test_monkey(soak ? 100000 : 5000);
    }
    if (failures) {
        printf("FAILED (%d)\n", failures);
        return 1;
    }
    printf("PASSED (0 failures)\n");
    return 0;
}
