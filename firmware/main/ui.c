// SPDX-License-Identifier: MIT OR Apache-2.0
//
// On-device UI state machine (docs/UI.md §8). Pure C with no clock: every call
// carries now_ms, and effects leave as ui_fx_t values for the firmware to run.
#include "ui.h"

#include <stdio.h>
#include <string.h>

#include "settings_rules.h"
#include "ui_wifi.h"

// ---------------------------------------------------------------- helpers

const char *ui_p_s(const char *s)
{
    return s ? s : "";
}

static bool elapsed(uint32_t now, uint32_t since, uint32_t ms)
{
    return (uint32_t)(now - since) >= ms;
}

static bool reached(uint32_t now, uint32_t until)
{
    return (int32_t)(now - until) >= 0;
}

bool ui_p_visible(const ui_t *u, uint8_t page)
{
    switch (page) {
    case UI_PG_HOME:
    case UI_PG_WIFI:
    case UI_PG_RADIO:
    case UI_PG_NODE:
        return true;
    case UI_PG_QR:
        return u->m.ap_up;
    case UI_PG_USB:
        return u->m.has_usb_otg;
    case UI_PG_TRACKER:
        return u->m.has_tracker;
    default:
        return false;
    }
}

int ui_p_items(const ui_t *u, uint8_t menu, uint8_t it[UI_MAX_ITEMS])
{
    int n = 0;
    switch (menu) {
    case UI_MENU_WIFI:
        it[n++] = UI_IT_NEWPASS;
        if (u->m.has_usb_otg) {
            it[n++] = UI_IT_WIFI_AP;
        }
        it[n++] = UI_IT_CHANNEL;
        break;
    case UI_MENU_USB:
        it[n++] = UI_IT_PORT_MODE;
        if (u->m.usb_net_running) {
            it[n++] = UI_IT_SERIAL_ONCE;
        }
        break;
    case UI_MENU_RADIO:
        it[n++] = UI_IT_FRONTEND;
        if (u->m.listen_mode == LISTEN_SCAN) {
            it[n++] = UI_IT_RESCAN;
        }
        break;
    case UI_MENU_NODE:
        it[n++] = UI_IT_RESTART;
        it[n++] = UI_IT_SCREEN;
        break;
    default:
        break;
    }
    it[n++] = UI_IT_BACK;
    return n;
}

uint8_t ui_p_item(const ui_t *u)
{
    uint8_t it[UI_MAX_ITEMS];
    const int n = ui_p_items(u, u->menu, it);
    return it[u->cursor < n ? u->cursor : n - 1];
}

uint32_t ui_p_pending(const ui_model_t *m)
{
    uint32_t p = 0;
    if (m->usb_mode != m->boot_usb_mode) {
        p |= SETTINGS_PENDING_USB_MODE;
    }
    if (m->frontend != m->boot_frontend) {
        p |= SETTINGS_PENDING_FRONTEND;
    }
    return p;
}

uint8_t ui_p_edit_current(const ui_t *u)
{
    switch (u->edit_kind) {
    case UI_EDIT_CHANNEL:
        return u->m.ap_channel;
    case UI_EDIT_USB_MODE:
        return u->m.usb_mode;
    case UI_EDIT_FRONTEND:
        return u->m.frontend;
    default:
        return u->m.screen_off;
    }
}

const char *ui_p_fe_name(const ui_model_t *m, uint8_t frontend)
{
    switch (frontend) {
    case FRONTEND_LR2021:
        return "LR2021";
    case FRONTEND_SX127X:
        return (m->chip && m->chip[0] == 'S') ? m->chip : "SX1276";
    case FRONTEND_TESTGEN_IQ:
        return "TEST IQ";
    case FRONTEND_TESTGEN_EDGES:
        return "TEST FSK";
    default:
        return "?";
    }
}

void ui_p_screen_label(char *out, size_t cap, uint8_t v)
{
    const unsigned s = 10u * v;
    if (v == 0) {
        snprintf(out, cap, "never");
    } else if (s <= 60 || s % 60) {
        snprintf(out, cap, "%u s", s);
    } else {
        snprintf(out, cap, "%u min", s / 60);
    }
}

const char *ui_p_wifi_ap_value(const ui_model_t *m)
{
    return m->ap_enabled ? "on" : m->ap_forced ? "forced" : "off";
}

// Copies s into a 21-column field (cut to 20 + '~'), printable ASCII only.
static void fit21(char out[22], const char *s)
{
    size_t n = strlen(s);
    const bool cut = n > 21;
    if (cut) {
        n = 20;
    }
    for (size_t i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)s[i];
        out[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
    }
    if (cut) {
        out[n++] = '~';
    }
    out[n] = '\0';
}

// The link rule (settings_links_ok) for the saved values with one change.
static bool links_ok_with(const ui_t *u, int ap_enabled, int usb_mode)
{
    node_settings_t before, next;
    memset(&before, 0, sizeof(before));
    before.version = SETTINGS_VERSION;
    before.ap_enabled = u->m.ap_enabled;
    before.usb_mode = u->m.usb_mode;
    before.ap_channel = u->m.ap_channel;
    before.frontend = u->m.frontend;
    before.screen_off = u->m.screen_off;
    next = before;
    if (ap_enabled >= 0) {
        next.ap_enabled = (uint8_t)ap_enabled;
    }
    if (usb_mode >= 0) {
        next.usb_mode = (uint8_t)usb_mode;
    }
    return settings_links_ok(&next, &before, u->m.has_usb_otg, u->m.usb_net_running);
}

static void wipe_cand(ui_t *u)
{
    memset(u->cand, 0, sizeof(u->cand));
}

// ---------------------------------------------------------------- states

static void enter(ui_t *u, uint8_t st, uint32_t now)
{
    if (u->st == UI_ST_NEWPASS && st != UI_ST_NEWPASS) {
        wipe_cand(u);
    }
    // G6: a press belongs to the state its DOWN arrived in. If the UI moves
    // on while it is held (a note or toast times out, BOOT ends, an effect
    // finishes, a model change), its release must not act on what follows.
    // A release itself ends the press before it changes state.
    if (u->pressing) {
        u->swallow = true;
    }
    u->st = st;
    u->taps = 0;
    u->t_enter = now;
}

static void enter_page(ui_t *u, uint8_t p, uint32_t now)
{
    if (!ui_p_visible(u, p)) {
        p = (p == UI_PG_QR) ? UI_PG_WIFI : UI_PG_HOME;
    }
    u->page = p;
    u->origin = p;
    u->menu = UI_MENU_NONE;
    u->cursor = 0;
    u->ccur = 0;
    enter(u, UI_ST_PAGE, now);
}

static void screen_off(ui_t *u, uint32_t now)
{
    u->screen_on = false;
    u->dimmed = false;
    u->page = UI_PG_HOME;
    u->origin = UI_PG_HOME;
    u->menu = UI_MENU_NONE;
    enter(u, UI_ST_OFF, now);
}

static void enter_menu(ui_t *u, uint8_t menu, uint8_t cursor, uint8_t origin, uint32_t now)
{
    u->menu = menu;
    u->cursor = cursor;
    u->origin = origin;
    u->page = origin;
    enter(u, UI_ST_MENU, now);
}

static void back_to_menu(ui_t *u, uint32_t now)
{
    uint8_t it[UI_MAX_ITEMS];
    const int n = ui_p_items(u, u->menu, it);
    if (u->cursor >= n) {
        u->cursor = (uint8_t)(n - 1);
    }
    enter(u, UI_ST_MENU, now);
}

static void enter_choice(ui_t *u, uint8_t st, uint32_t now)
{
    u->ccur = 0; // Cancel / Later / Links on
    enter(u, st, now);
}

// Continue with a state recorded earlier (note follow-up, failure path).
static void resume(ui_t *u, uint8_t st, uint8_t page, uint32_t now)
{
    switch (st) {
    case UI_ST_MENU:
        back_to_menu(u, now);
        break;
    case UI_ST_RESTART_PROMPT:
        enter_choice(u, UI_ST_RESTART_PROMPT, now);
        break;
    default:
        enter_page(u, page, now);
        break;
    }
}

static void note(ui_t *u, uint8_t msg, uint8_t next_st, uint8_t next_page, uint32_t now)
{
    u->msg_id = msg;
    u->msg_until = now + (msg <= UI_MSG_NOTE_LAST ? UI_NOTE_MS : UI_TOAST_MS);
    u->msg_next_st = next_st;
    u->msg_next_page = next_page;
    enter(u, UI_ST_NOTE, now);
}

static void note_failed(ui_t *u, const char *err, uint8_t next_st, uint8_t next_page, uint32_t now)
{
    snprintf(u->msg_arg, sizeof(u->msg_arg), "%s", (err && err[0]) ? err : "error");
    note(u, UI_MSG_FAILED, next_st, next_page, now);
}

static void set_event(ui_t *u, const char *text, uint32_t ms, uint32_t now)
{
    fit21(u->event_text, text);
    u->event_until = now + ms;
}

// Emits one effect. RESTART and SERIAL_ONCE go to RESTARTING, the rest to
// APPLYING. after_fail: MENU, or PAGE(origin) from RECOVERY.
static void emit(ui_t *u, ui_fx_kind_t kind, int32_t arg, const char *pass, uint8_t after_ok,
                 uint8_t after_msg, uint32_t now)
{
    if (u->fx_pending || u->fx_taken) {
        return; // at most one outstanding (cannot happen: input is dropped meanwhile)
    }
    memset(&u->fx, 0, sizeof(u->fx));
    u->fx.kind = kind;
    u->fx.arg = arg;
    if (pass) {
        snprintf(u->fx.pass, sizeof(u->fx.pass), "%s", pass);
    }
    u->fx_pending = true;
    u->fx_from = u->st;
    u->after_ok = after_ok;
    u->after_msg = after_msg;
    if (u->st == UI_ST_RECOVERY) {
        u->after_fail_st = UI_ST_PAGE;
        u->after_fail_page = u->origin;
    } else {
        u->after_fail_st = UI_ST_MENU;
        u->after_fail_page = u->origin;
    }
    const bool restart = kind == UI_FX_RESTART || kind == UI_FX_SERIAL_ONCE;
    enter(u, restart ? UI_ST_RESTARTING : UI_ST_APPLYING, now);
}

// The pending bit of the setting a restart prompt is about: the restart-class
// edit that saved it.
static uint32_t prompt_bit(const ui_t *u)
{
    return u->edit_kind == UI_EDIT_USB_MODE ? SETTINGS_PENDING_USB_MODE : SETTINGS_PENDING_FRONTEND;
}

static uint8_t cant_wifi_off_msg(const ui_t *u)
{
    return u->m.usb_mode == USB_MODE_SERIAL ? UI_MSG_CANT_WIFI_OFF_SERIAL : UI_MSG_CANT_WIFI_OFF_NOUSB;
}

// ---------------------------------------------------------------- edits

// Ascending over {1, 6, 11} plus the saved channel if it is another of 1-11.
// Never 12 or 13: the IDF's default country ("01") refuses them (§7.5).
static uint8_t next_channel(uint8_t cur, uint8_t v)
{
    uint8_t list[4] = {1, 6, 11, 0};
    int n = 3;
    if (cur >= 1 && cur <= 11 && cur != 1 && cur != 6 && cur != 11) {
        list[n++] = cur;
        for (int i = n - 1; i > 0 && list[i] < list[i - 1]; --i) { // ascending
            const uint8_t t = list[i];
            list[i] = list[i - 1];
            list[i - 1] = t;
        }
    }
    for (int i = 0; i < n; ++i) {
        if (list[i] > v) {
            return list[i];
        }
    }
    return list[0];
}

static uint8_t next_screen(uint8_t cur, uint8_t v)
{
    // Tap order 3, 6, 30, 0 ("never" last), plus the current value in
    // ascending place among the timed ones.
    uint8_t list[5] = {3, 6, 30, 0, 0};
    int n = 3;
    if (cur != 0 && cur != 3 && cur != 6 && cur != 30) {
        list[n++] = cur;
        for (int i = n - 1; i > 0 && list[i] < list[i - 1]; --i) {
            const uint8_t t = list[i];
            list[i] = list[i - 1];
            list[i - 1] = t;
        }
    }
    list[n++] = 0;
    for (int i = 0; i < n; ++i) {
        if (list[i] == v) {
            return list[(i + 1) % n];
        }
    }
    for (int i = 0; i + 1 < n; ++i) { // not in the list: next larger timed value
        if (list[i] > v) {
            return list[i];
        }
    }
    return list[0];
}

static uint8_t next_frontend(const ui_model_t *m, uint8_t v)
{
    const int n = m->n_fe > 4 ? 4 : m->n_fe;
    if (n == 0) {
        return v;
    }
    for (int i = 0; i < n; ++i) {
        if (m->fe_choices[i] == v) {
            return m->fe_choices[(i + 1) % n];
        }
    }
    return m->fe_choices[0];
}

static uint8_t edit_next(const ui_t *u)
{
    const uint8_t v = u->edit_val;
    const uint8_t cur = ui_p_edit_current(u);
    switch (u->edit_kind) {
    case UI_EDIT_CHANNEL:
        return next_channel(cur, v);
    case UI_EDIT_USB_MODE:
        return v == USB_MODE_NETWORK ? USB_MODE_SERIAL : USB_MODE_NETWORK;
    case UI_EDIT_FRONTEND:
        return next_frontend(&u->m, v);
    default:
        return next_screen(cur, v);
    }
}

static void enter_edit(ui_t *u, uint8_t kind, uint32_t now)
{
    u->edit_kind = kind;
    u->edit_val = ui_p_edit_current(u);
    enter(u, UI_ST_EDIT, now);
}

// ---------------------------------------------------------------- events

static void on_page(ui_t *u, ui_btn_event_t ev, uint32_t now)
{
    if (ev == UI_BTN_SHORT) {
        for (int i = 1; i <= UI_PG_COUNT; ++i) {
            const uint8_t q = (uint8_t)((u->page + i) % UI_PG_COUNT);
            if (ui_p_visible(u, q)) {
                enter_page(u, q, now);
                return;
            }
        }
        return;
    }
    if (ev != UI_BTN_LONG) {
        return;
    }
    switch (u->page) {
    case UI_PG_HOME:
    case UI_PG_TRACKER: // a status page with no menu: it takes a pocket hold as HOME does
        screen_off(u, now);
        break;
    case UI_PG_WIFI:
    case UI_PG_QR: {
        uint8_t cursor = 0;
        if (!u->m.ap_up) {
            uint8_t it[UI_MAX_ITEMS];
            const int n = ui_p_items(u, UI_MENU_WIFI, it);
            for (int i = 0; i < n; ++i) {
                if (it[i] == UI_IT_WIFI_AP) {
                    cursor = (uint8_t)i;
                }
            }
        }
        enter_menu(u, UI_MENU_WIFI, cursor, UI_PG_WIFI, now);
        break;
    }
    case UI_PG_USB:
        enter_menu(u, UI_MENU_USB, 0, UI_PG_USB, now);
        break;
    case UI_PG_RADIO:
        enter_menu(u, UI_MENU_RADIO, 0, UI_PG_RADIO, now);
        break;
    default:
        enter_menu(u, UI_MENU_NODE, 0, UI_PG_NODE, now);
        break;
    }
}

static void on_menu(ui_t *u, ui_btn_event_t ev, uint32_t now)
{
    uint8_t it[UI_MAX_ITEMS];
    const int n = ui_p_items(u, u->menu, it);
    if (u->cursor >= n) {
        u->cursor = (uint8_t)(n - 1);
    }
    if (ev == UI_BTN_SHORT) {
        u->cursor = (uint8_t)((u->cursor + 1) % n);
        return;
    }
    if (ev != UI_BTN_LONG) {
        return;
    }
    switch (it[u->cursor]) {
    case UI_IT_NEWPASS:
        if (!u->m.ap_up) {
            note(u, UI_MSG_WIFI_IS_OFF, UI_ST_MENU, u->origin, now);
        } else if (!u->rand32) {
            note_failed(u, "no RNG", UI_ST_MENU, u->origin, now);
        } else {
            ui_wifi_gen_pass(u->cand, UI_WIFI_PASS_LEN, u->rand32);
            enter_choice(u, UI_ST_NEWPASS, now);
        }
        break;
    case UI_IT_WIFI_AP:
        if (u->m.ap_enabled) {
            if (!links_ok_with(u, 0, -1)) {
                note(u, cant_wifi_off_msg(u), UI_ST_MENU, u->origin, now);
            } else {
                u->confirm_kind = UI_CONFIRM_WIFI_OFF;
                enter_choice(u, UI_ST_CONFIRM, now);
            }
        } else {
            // Off or forced: turning it on (or keeping it on) only adds a link.
            emit(u, UI_FX_SET_AP, 1, NULL, UI_AFTER_TOAST_MENU, UI_MSG_TOAST_WIFI_ON, now);
        }
        break;
    case UI_IT_CHANNEL:
        enter_edit(u, UI_EDIT_CHANNEL, now);
        break;
    case UI_IT_PORT_MODE:
        enter_edit(u, UI_EDIT_USB_MODE, now);
        break;
    case UI_IT_FRONTEND:
        enter_edit(u, UI_EDIT_FRONTEND, now);
        break;
    case UI_IT_SCREEN:
        enter_edit(u, UI_EDIT_SCREEN, now);
        break;
    case UI_IT_SERIAL_ONCE:
        u->confirm_kind = UI_CONFIRM_SERIAL_ONCE;
        enter_choice(u, UI_ST_CONFIRM, now);
        break;
    case UI_IT_RESCAN:
        emit(u, UI_FX_RESCAN, 0, NULL, UI_AFTER_TOAST_RADIO, UI_MSG_TOAST_RESCAN, now);
        break;
    case UI_IT_RESTART:
        u->confirm_kind = UI_CONFIRM_RESTART;
        enter_choice(u, UI_ST_CONFIRM, now);
        break;
    default: // Back
        enter_page(u, u->origin, now);
        break;
    }
}

static void on_edit(ui_t *u, ui_btn_event_t ev, uint32_t now)
{
    if (ev == UI_BTN_SHORT) {
        u->edit_val = edit_next(u);
        return;
    }
    if (ev != UI_BTN_LONG) {
        return;
    }
    const uint8_t v = u->edit_val;
    // No tap since the edit opened, or the value is the saved one: keep.
    if (u->taps == 0 || v == ui_p_edit_current(u)) {
        back_to_menu(u, now);
        return;
    }
    switch (u->edit_kind) {
    case UI_EDIT_CHANNEL:
        emit(u, UI_FX_SET_CHANNEL, v, NULL, UI_AFTER_TOAST_MENU, UI_MSG_TOAST_CHANNEL, now);
        break;
    case UI_EDIT_SCREEN:
        emit(u, UI_FX_SET_SCREEN, v, NULL, UI_AFTER_TOAST_MENU, UI_MSG_TOAST_SCREEN, now);
        break;
    case UI_EDIT_USB_MODE:
        if (v == USB_MODE_SERIAL && !links_ok_with(u, -1, USB_MODE_SERIAL)) {
            note(u, UI_MSG_CANT_USE_SERIAL, UI_ST_MENU, u->origin, now);
        } else {
            emit(u, UI_FX_SET_USB_MODE, v, NULL, UI_AFTER_PROMPT, 0, now);
        }
        break;
    default:
        emit(u, UI_FX_SET_FRONTEND, v, NULL, UI_AFTER_PROMPT, 0, now);
        break;
    }
}

static void on_confirm(ui_t *u, ui_btn_event_t ev, uint32_t now)
{
    if (ev == UI_BTN_SHORT) {
        u->ccur ^= 1;
        return;
    }
    if (ev != UI_BTN_LONG) {
        return;
    }
    if (u->ccur == 0) {
        back_to_menu(u, now);
        return;
    }
    switch (u->confirm_kind) {
    case UI_CONFIRM_WIFI_OFF:
        // Checked again: the model may have changed since the menu.
        if (!links_ok_with(u, 0, -1)) {
            note(u, cant_wifi_off_msg(u), UI_ST_MENU, u->origin, now);
        } else {
            emit(u, UI_FX_SET_AP, 0, NULL, UI_AFTER_TOAST_MENU, UI_MSG_TOAST_WIFI_OFF, now);
        }
        break;
    case UI_CONFIRM_SERIAL_ONCE:
        emit(u, UI_FX_SERIAL_ONCE, 0, NULL, UI_AFTER_NONE, 0, now);
        break;
    default:
        emit(u, UI_FX_RESTART, 0, NULL, UI_AFTER_NONE, 0, now);
        break;
    }
}

static void on_newpass(ui_t *u, ui_btn_event_t ev, uint32_t now)
{
    if (ev == UI_BTN_SHORT) {
        u->ccur ^= 1;
        return;
    }
    if (ev != UI_BTN_LONG) {
        return;
    }
    if (u->ccur == 0) {
        back_to_menu(u, now);
        return;
    }
    char pass[13];
    memcpy(pass, u->cand, sizeof(pass));
    emit(u, UI_FX_SET_PASS, 0, pass, UI_AFTER_PAGE_QR, 0, now);
    memset(pass, 0, sizeof(pass));
}

static void on_restart_prompt(ui_t *u, ui_btn_event_t ev, uint32_t now)
{
    if (ev == UI_BTN_SHORT) {
        u->ccur ^= 1;
        return;
    }
    if (ev != UI_BTN_LONG) {
        return;
    }
    if (u->ccur == 0) {
        back_to_menu(u, now); // Later
    } else {
        emit(u, UI_FX_RESTART, 0, NULL, UI_AFTER_NONE, 0, now);
    }
}

static void on_recovery(ui_t *u, ui_btn_event_t ev, uint32_t now)
{
    if (ev == UI_BTN_SHORT) {
        u->ccur ^= 1;
        return;
    }
    if (ev != UI_BTN_LONG) {
        return;
    }
    if (u->ccur == 0) {
        emit(u, UI_FX_RECOVER_LINKS, 0, NULL, UI_AFTER_LINKS_ON, 0, now);
    } else {
        enter_page(u, u->origin, now);
    }
}

void ui_event(ui_t *u, ui_btn_event_t ev, uint32_t now)
{
    if (ev == UI_BTN_NONE) {
        return;
    }
    const bool locked = u->st == UI_ST_BOOT || u->st == UI_ST_APPLYING || u->st == UI_ST_RESTARTING;
    if (ev != UI_BTN_DOWN) {
        // A release ends the press: whatever it does below acts on the state
        // the press began in (or is dropped by G3), and nothing after it can
        // use the press up any more.
        u->pressing = false;
        u->press_note = false;
    }
    // G1: blind recovery from anywhere that takes input.
    if (ev == UI_BTN_VLONG && !locked) {
        u->screen_on = true;
        u->dimmed = false;
        u->swallow = false;
        u->t_input = now;
        u->origin = u->page;
        u->menu = UI_MENU_NONE;
        enter_choice(u, UI_ST_RECOVERY, now);
        return;
    }
    // G2
    if (ev == UI_BTN_DOWN) {
        u->t_input = now;
        // A new press starts afresh, even if the last one ended without a
        // release (stuck, or disarmed). One that starts while the screen is
        // off (it wakes it), or on a screen that takes no input, is used up:
        // BOOT, APPLYING and RESTARTING end by themselves, and the release
        // must not act on whatever comes next.
        u->pressing = true;
        u->press_note = u->st == UI_ST_NOTE; // its release dismisses the note
        u->swallow = locked || u->st == UI_ST_OFF;
        if (locked) {
            return;
        }
        u->dimmed = false;
        if (u->st == UI_ST_OFF) {
            u->screen_on = true;
            enter_page(u, u->page, now);
        }
        return;
    }
    // G3: a used-up press (it woke the screen, began where input is dropped,
    // or outlived the state it began in) does nothing else.
    if (u->swallow && (ev == UI_BTN_SHORT || ev == UI_BTN_TOO_SHORT || ev == UI_BTN_LONG ||
                       ev == UI_BTN_CANCEL)) {
        u->swallow = false;
        return;
    }
    // G4
    if (locked) {
        return;
    }
    u->t_input = now; // a release is input too: idle times count from it
    // G5
    if (ev == UI_BTN_TOO_SHORT && u->st != UI_ST_NOTE) {
        set_event(u, "hold until bar fills", UI_EVENT_SHORT_MS, now);
        return;
    }
    if (ev == UI_BTN_CANCEL) {
        set_event(u, "cancelled", UI_EVENT_SHORT_MS, now);
        return;
    }
    // G6
    if (ev == UI_BTN_SHORT) {
        ++u->taps;
    }
    switch (u->st) {
    case UI_ST_OFF: // a release without its DOWN (test API): just wake
        u->screen_on = true;
        enter_page(u, u->page, now);
        break;
    case UI_ST_PAGE:
        on_page(u, ev, now);
        break;
    case UI_ST_MENU:
        on_menu(u, ev, now);
        break;
    case UI_ST_EDIT:
        on_edit(u, ev, now);
        break;
    case UI_ST_CONFIRM:
        on_confirm(u, ev, now);
        break;
    case UI_ST_NEWPASS:
        on_newpass(u, ev, now);
        break;
    case UI_ST_RESTART_PROMPT:
        on_restart_prompt(u, ev, now);
        break;
    case UI_ST_RECOVERY:
        on_recovery(u, ev, now);
        break;
    case UI_ST_NOTE: // the press began here (else G3 dropped it)
        if (ev == UI_BTN_SHORT || ev == UI_BTN_TOO_SHORT || ev == UI_BTN_LONG) {
            resume(u, u->msg_next_st, u->msg_next_page, now);
        }
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------- model

void ui_set_model(ui_t *u, const ui_model_t *m, uint32_t now)
{
    const bool first = !u->have_model;
    const uint8_t sel = u->menu != UI_MENU_NONE ? ui_p_item(u) : UI_IT_BACK;
    u->prev = first ? *m : u->m;
    u->m = *m;
    u->have_model = true;

    if (u->menu != UI_MENU_NONE) { // keep the cursor on the same item
        uint8_t it[UI_MAX_ITEMS];
        const int n = ui_p_items(u, u->menu, it);
        uint8_t c = u->cursor < n ? u->cursor : (uint8_t)(n - 1);
        for (int i = 0; i < n; ++i) {
            if (it[i] == sel) {
                c = (uint8_t)i;
            }
        }
        u->cursor = c;
    }
    // An edit opens on the saved value and follows it until the first tap,
    // so a change from the web never becomes a "changed" value by itself.
    if (u->st == UI_ST_EDIT && u->taps == 0) {
        u->edit_val = ui_p_edit_current(u);
    }
    // The restart prompt is about the setting just saved. Set back from the
    // web, nothing waits for a restart any more: close it, so "Restart now"
    // cannot restart for nothing (§7.7). A press held meanwhile is used up.
    if (u->st == UI_ST_RESTART_PROMPT && !(ui_p_pending(&u->m) & prompt_bit(u))) {
        note(u, UI_MSG_TOAST_CANCELLED, UI_ST_MENU, u->origin, now);
    }
    if (u->st == UI_ST_PAGE && !ui_p_visible(u, u->page)) {
        enter_page(u, u->page == UI_PG_QR ? UI_PG_WIFI : UI_PG_HOME, now);
    }
    if (first) {
        return;
    }

    const ui_model_t *p = &u->prev;
    char text[48];
    text[0] = '\0';
    if (m->client && !p->client) {
        snprintf(text, sizeof(text), "+ client %.23s", m->peer);
    } else if (!m->client && p->client) {
        snprintf(text, sizeof(text), "- client left");
    } else if (m->usb_host != p->usb_host) {
        snprintf(text, sizeof(text), "%s", m->usb_host ? "USB host attached" : "USB host left");
    } else if (m->stations > p->stations) {
        snprintf(text, sizeof(text), "+ phone joined Wi-Fi");
    } else if (m->stations < p->stations) {
        snprintf(text, sizeof(text), "- phone left Wi-Fi");
    }
    if (text[0]) {
        set_event(u, text, UI_EVENT_MS, now);
        u->t_wake_until = now + UI_WAKE_MS;
        u->dimmed = false;
        if (u->st == UI_ST_OFF) {
            u->screen_on = true;
            enter_page(u, u->page, now);
        }
    }
}

// ---------------------------------------------------------------- time

void ui_tick(ui_t *u, uint32_t now)
{
    if (u->event_text[0] && reached(now, u->event_until)) {
        u->event_text[0] = '\0';
    }
    // Keep the wake deadline near now once it has passed, so a uint32
    // wraparound can never revive it.
    if ((int32_t)(now - u->t_wake_until) > 0) {
        u->t_wake_until = now;
    }
    const bool waking = !reached(now, u->t_wake_until);
    switch (u->st) {
    case UI_ST_BOOT:
        if ((u->have_model && elapsed(now, u->t_enter, UI_BOOT_MIN_MS)) ||
            elapsed(now, u->t_enter, UI_BOOT_MAX_MS)) {
            // Idle time and the shift count from the first page.
            u->t_input = now;
            u->t_shift = now;
            enter_page(u, u->m.usb_serial_once ? UI_PG_USB : UI_PG_HOME, now);
        }
        break;
    case UI_ST_PAGE:
        if (u->pressing) {
            // No dim, screen-off or page change under a held press: with a
            // short screen timeout the panel would go dark exactly when the
            // hold feedback ("let go: RECOVERY") should show.
            break;
        }
        if (u->page == UI_PG_QR && elapsed(now, u->t_input, UI_QR_IDLE_MS)) {
            enter_page(u, UI_PG_WIFI, now);
        }
        if (!u->dimmed && elapsed(now, u->t_input, UI_IDLE_MS) && !waking) {
            u->dimmed = true;
        }
        if (u->m.screen_off > 0 && elapsed(now, u->t_input, 10000u * u->m.screen_off) && !waking) {
            screen_off(u, now);
            break;
        }
        if (elapsed(now, u->t_shift, UI_SHIFT_MS)) {
            u->shift_idx = (uint8_t)((u->shift_idx + 1) % 4);
            u->t_shift = now;
        }
        break;
    case UI_ST_MENU:
    case UI_ST_EDIT:
    case UI_ST_CONFIRM:
    case UI_ST_NEWPASS:
    case UI_ST_RESTART_PROMPT:
    case UI_ST_RECOVERY:
        // Walking away applies nothing (a restart prompt counts as Later).
        if (elapsed(now, u->t_input, UI_IDLE_MS)) {
            enter_page(u, u->origin, now);
        }
        break;
    case UI_ST_NOTE:
        if (reached(now, u->msg_until)) {
            resume(u, u->msg_next_st, u->msg_next_page, now);
        }
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------- effects

bool ui_take_fx(ui_t *u, ui_fx_t *fx)
{
    if (!u->fx_pending) {
        return false;
    }
    *fx = u->fx;
    u->fx_pending = false;
    u->fx_taken = true;
    return true;
}

// The saved values change as the effect reports success, so the screens are
// right before the next model arrives (at most 500 ms later).
static void apply_saved(ui_t *u, const ui_fx_t *fx)
{
    ui_model_t *m = &u->m;
    switch (fx->kind) {
    case UI_FX_SET_AP:
        m->ap_enabled = (uint8_t)fx->arg;
        break;
    case UI_FX_SET_CHANNEL:
        m->ap_channel = (uint8_t)fx->arg;
        break;
    case UI_FX_SET_PASS:
        snprintf(m->pass, sizeof(m->pass), "%s", fx->pass);
        break;
    case UI_FX_SET_SCREEN:
        m->screen_off = (uint8_t)fx->arg;
        break;
    case UI_FX_SET_USB_MODE:
        m->usb_mode = (uint8_t)fx->arg;
        break;
    case UI_FX_SET_FRONTEND:
        m->frontend = (uint8_t)fx->arg;
        break;
    case UI_FX_RECOVER_LINKS:
        m->ap_enabled = 1;
        if (m->has_usb_otg) {
            m->usb_mode = USB_MODE_NETWORK;
        }
        break;
    default:
        break;
    }
}

void ui_fx_done(ui_t *u, bool ok, const char *err, uint32_t now)
{
    if (!u->fx_pending && !u->fx_taken) {
        return;
    }
    const ui_fx_t fx = u->fx;
    u->fx_pending = false;
    u->fx_taken = false;
    memset(u->fx.pass, 0, sizeof(u->fx.pass));
    if (u->st != UI_ST_APPLYING && u->st != UI_ST_RESTARTING) {
        return; // left meanwhile (test API home)
    }
    if (!ok) {
        note_failed(u, err, u->after_fail_st, u->after_fail_page, now);
        return;
    }
    if (u->st == UI_ST_RESTARTING) {
        return; // terminal: the firmware restarts now
    }
    const bool usb_changed = u->m.has_usb_otg && u->m.usb_mode != USB_MODE_NETWORK;
    apply_saved(u, &fx);
    u->msg_val = fx.arg;
    switch (u->after_ok) {
    case UI_AFTER_TOAST_MENU:
        note(u, u->after_msg, UI_ST_MENU, u->origin, now);
        break;
    case UI_AFTER_PROMPT:
        // The prompt describes the setting just saved, so only that setting's
        // pending bit counts: setting USB back while a front-end change waits
        // is still "change cancelled" (the header keeps its R).
        if (ui_p_pending(&u->m) & prompt_bit(u)) {
            enter_choice(u, UI_ST_RESTART_PROMPT, now);
        } else {
            note(u, UI_MSG_TOAST_CANCELLED, UI_ST_MENU, u->origin, now);
        }
        break;
    case UI_AFTER_PAGE_QR:
        enter_page(u, UI_PG_QR, now);
        u->t_input = now;
        break;
    case UI_AFTER_LINKS_ON:
        u->msg_val = usb_changed;
        note(u, UI_MSG_LINKS_ON, UI_ST_PAGE, UI_PG_WIFI, now);
        break;
    case UI_AFTER_TOAST_RADIO:
        note(u, UI_MSG_TOAST_RESCAN, UI_ST_PAGE, UI_PG_RADIO, now);
        break;
    default:
        back_to_menu(u, now);
        break;
    }
}

// ---------------------------------------------------------------- setup

void ui_init(ui_t *u, uint32_t (*rand32)(void), uint32_t now)
{
    memset(u, 0, sizeof(*u));
    u->rand32 = rand32;
    u->screen_on = true;
    u->t_input = now;
    u->t_shift = now;
    u->t_wake_until = now;
    u->page = UI_PG_HOME;
    u->origin = UI_PG_HOME;
    enter(u, UI_ST_BOOT, now);
}

void ui_set_identity(ui_t *u, const char *board, const char *fw)
{
    u->id_board = board;
    u->id_fw = fw;
}

void ui_test_home(ui_t *u, uint32_t now)
{
    u->fx_pending = false; // an effect not yet taken never runs
    wipe_cand(u);
    u->screen_on = true;
    u->dimmed = false;
    u->pressing = false;
    u->press_note = false;
    u->swallow = false;
    u->t_input = now;
    u->t_shift = now;
    u->t_wake_until = now;
    enter_page(u, UI_PG_HOME, now);
}

// ---------------------------------------------------------------- queries

bool ui_screen_on(const ui_t *u)
{
    return u->screen_on;
}

bool ui_dimmed(const ui_t *u)
{
    return u->dimmed;
}

uint8_t ui_shift(const ui_t *u)
{
    static const uint8_t SHIFT[4] = {0, 1, 2, 1};
    return SHIFT[u->shift_idx & 3u];
}

static const char *const PAGE_NAME[UI_PG_COUNT] = {"home", "wifi", "qr", "usb", "radio", "node", "tracker"};
static const char *const MENU_NAME[] = {NULL, "wifi", "usb", "radio", "node"};
static const char *const EDIT_NAME[] = {"channel", "usb_mode", "frontend", "screen"};
static const char *const STATE_NAME[UI_ST_COUNT] = {
    "boot", "off", "page", "menu", "edit", "confirm", "newpass", "restart_prompt", "recovery",
    "applying", "note", "restarting",
};

static const char *page_name(uint8_t p)
{
    return p < UI_PG_COUNT ? PAGE_NAME[p] : "home";
}

const char *ui_state_name(const ui_t *u)
{
    static const char *const PAGES[UI_PG_COUNT] = {"page:home", "page:wifi",  "page:qr",     "page:usb",
                                                   "page:radio", "page:node", "page:tracker"};
    static const char *const MENUS[] = {"menu", "menu:wifi", "menu:usb", "menu:radio", "menu:node"};
    static const char *const EDITS[] = {"edit:channel", "edit:usb_mode", "edit:frontend", "edit:screen"};
    static const char *const CONFIRMS[] = {"confirm:wifi_off", "confirm:serial_once", "confirm:restart"};
    static const char *const NOTES[] = {
        "note",           "note:cant_wifi_off", "note:cant_wifi_off", "note:cant_use_serial",
        "note:wifi_is_off", "note:failed",      "note:links_on",      "toast:wifi_off",
        "toast:wifi_on",  "toast:channel",      "toast:screen",       "toast:change_cancelled",
        "toast:rescanning",
    };
    switch (u->st) {
    case UI_ST_PAGE:
        return PAGES[u->page < UI_PG_COUNT ? u->page : 0];
    case UI_ST_MENU:
        return MENUS[u->menu <= UI_MENU_NODE ? u->menu : 0];
    case UI_ST_EDIT:
        return EDITS[u->edit_kind & 3u];
    case UI_ST_CONFIRM:
        return CONFIRMS[u->confirm_kind <= UI_CONFIRM_RESTART ? u->confirm_kind : 0];
    case UI_ST_NOTE:
        return NOTES[u->msg_id <= UI_MSG_TOAST_RESCAN ? u->msg_id : 0];
    default:
        return u->st < UI_ST_COUNT ? STATE_NAME[u->st] : "?";
    }
}

static const char *item_label(uint8_t it)
{
    static const char *const L[] = {"New password", "Wi-Fi AP", "Channel", "Port mode",
                                    "Serial for flashing", "Front end", "Rescan", "Restart",
                                    "Screen off", "Back"};
    return it <= UI_IT_BACK ? L[it] : "?";
}

void ui_get_info(const ui_t *u, ui_info_t *out)
{
    memset(out, 0, sizeof(*out));
    out->state = u->st < UI_ST_COUNT ? STATE_NAME[u->st] : "?";
    out->page = page_name(u->page);
    out->origin = page_name(u->origin);
    out->menu = u->menu <= UI_MENU_NODE ? MENU_NAME[u->menu] : NULL;
    out->cursor = -1;
    if (u->menu != UI_MENU_NONE) {
        uint8_t it[UI_MAX_ITEMS];
        out->n_items = ui_p_items(u, u->menu, it);
        for (int i = 0; i < out->n_items; ++i) {
            out->items[i] = item_label(it[i]);
        }
    }
    switch (u->st) {
    case UI_ST_MENU:
        out->cursor = u->cursor;
        break;
    case UI_ST_CONFIRM:
    case UI_ST_NEWPASS:
    case UI_ST_RESTART_PROMPT:
    case UI_ST_RECOVERY:
        out->cursor = u->ccur;
        break;
    case UI_ST_EDIT:
        out->edit_kind = EDIT_NAME[u->edit_kind & 3u];
        out->edit_value = u->edit_val;
        break;
    default:
        break;
    }
    out->screen_on = u->screen_on;
    out->dimmed = u->dimmed;
    out->shift = ui_shift(u);
    out->pending_restart = ui_p_pending(&u->m);
}
