// SPDX-License-Identifier: MIT OR Apache-2.0
//
// The UI context (struct ui) and the helpers ui.c and ui_view.c share. Only
// those two files and the host tests look inside; everything else uses the
// functions in ui.h, plus ui_set_identity() below. Included from ui.h after
// ui_model_t and ui_fx_t.
#pragma once

#include "ui.h"

// Firmware, right after ui_init(): the board name and firmware version for
// rows 1 and 7 of the BOOT splash, which shows before the first model (that
// arrives only once every status getter is up, docs/UI.md §6.1). Both strings
// must outlive the context; NULL leaves the row blank.
void ui_set_identity(ui_t *u, const char *board, const char *fw);

typedef enum {
    UI_ST_BOOT,
    UI_ST_OFF,
    UI_ST_PAGE,
    UI_ST_MENU,
    UI_ST_EDIT,
    UI_ST_CONFIRM,
    UI_ST_NEWPASS,
    UI_ST_RESTART_PROMPT,
    UI_ST_RECOVERY,
    UI_ST_APPLYING,
    UI_ST_NOTE,
    UI_ST_RESTARTING,
    UI_ST_COUNT,
} ui_st_t;

typedef enum { UI_MENU_NONE, UI_MENU_WIFI, UI_MENU_USB, UI_MENU_RADIO, UI_MENU_NODE } ui_menu_t;

typedef enum {
    UI_IT_NEWPASS,
    UI_IT_WIFI_AP,
    UI_IT_CHANNEL,
    UI_IT_PORT_MODE,
    UI_IT_SERIAL_ONCE,
    UI_IT_FRONTEND,
    UI_IT_RESCAN,
    UI_IT_RESTART,
    UI_IT_SCREEN,
    UI_IT_BACK,
} ui_item_t;

#define UI_MAX_ITEMS 6

typedef enum { UI_EDIT_CHANNEL, UI_EDIT_USB_MODE, UI_EDIT_FRONTEND, UI_EDIT_SCREEN } ui_edit_kind_t;
typedef enum { UI_CONFIRM_WIFI_OFF, UI_CONFIRM_SERIAL_ONCE, UI_CONFIRM_RESTART } ui_confirm_kind_t;

typedef enum {
    UI_MSG_NONE,
    // notes: 4 s, row 1 "press: OK"
    UI_MSG_CANT_WIFI_OFF_SERIAL, // the saved USB mode is serial
    UI_MSG_CANT_WIFI_OFF_NOUSB,  // the USB network device does not run this boot
    UI_MSG_CANT_USE_SERIAL,
    UI_MSG_WIFI_IS_OFF,
    UI_MSG_FAILED, // msg_arg: the error name
    UI_MSG_LINKS_ON, // msg_val: 1 if the USB mode changed
    UI_MSG_NOTE_LAST = UI_MSG_LINKS_ON,
    // toasts: 1.5 s, blank row 1, titled with the menu they return to
    UI_MSG_TOAST_WIFI_OFF,
    UI_MSG_TOAST_WIFI_ON,
    UI_MSG_TOAST_CHANNEL, // msg_val: the channel
    UI_MSG_TOAST_SCREEN,  // msg_val: screen_off
    UI_MSG_TOAST_CANCELLED,
    UI_MSG_TOAST_RESCAN,
} ui_msg_t;

#define UI_NOTE_MS 4000u
#define UI_TOAST_MS 1500u
#define UI_EVENT_MS 5000u
#define UI_EVENT_SHORT_MS 1500u
#define UI_WAKE_MS 15000u
#define UI_IDLE_MS 30000u   // menus time out; status pages dim
#define UI_QR_IDLE_MS 60000u
#define UI_SHIFT_MS 60000u
#define UI_BOOT_MIN_MS 1000u
#define UI_BOOT_MAX_MS 5000u

// What happens when the running effect reports success.
typedef enum {
    UI_AFTER_NONE,
    UI_AFTER_TOAST_MENU,     // after_msg toast, then MENU
    UI_AFTER_PROMPT,         // pending ? RESTART_PROMPT : "change cancelled" toast, then MENU
    UI_AFTER_PAGE_QR,        // PAGE(QR), t_input = now
    UI_AFTER_LINKS_ON,       // LINKS ON note, then PAGE(WIFI)
    UI_AFTER_TOAST_RADIO,    // "rescanning" toast, then PAGE(RADIO)
} ui_after_t;

struct ui {
    // state
    uint8_t st;     // ui_st_t
    uint8_t page;   // ui_page_t shown (PAGE), or the page a menu belongs to
    uint8_t origin; // page a menu, edit, confirmation or recovery returns to
    uint8_t menu;   // ui_menu_t, kept through edits, confirmations and notes
    uint8_t cursor; // menu cursor
    uint16_t taps;  // SHORTs since entering st
    // edit
    uint8_t edit_kind, edit_val;
    // confirmations (CONFIRM, NEWPASS, RESTART_PROMPT, RECOVERY)
    uint8_t confirm_kind, ccur;
    // new password candidate (never stored unless used)
    char cand[13];
    // note / toast
    uint8_t msg_id; // ui_msg_t
    char msg_arg[24];
    int32_t msg_val;
    uint32_t msg_until;
    uint8_t msg_next_st, msg_next_page;
    // effect
    ui_fx_t fx;
    bool fx_pending; // emitted, not yet taken
    bool fx_taken;   // taken, ui_fx_done() not yet called
    uint8_t fx_from; // ui_st_t that started it (the APPLYING title)
    uint8_t after_ok, after_msg;
    uint8_t after_fail_st, after_fail_page;
    // timers (ms)
    uint32_t t_enter, t_input, t_wake_until, t_shift;
    // screen
    bool screen_on, dimmed;
    uint8_t shift_idx;
    // the press in progress (docs/UI.md §4.3, G2, G6)
    bool pressing;   // a DOWN arrived and no release yet
    bool press_note; // that DOWN arrived in NOTE: row 1 says "let go: ok" all through it
    bool swallow;    // the press is used up: its release does nothing but VLONG (G1)
    // row 1
    char event_text[22];
    uint32_t event_until;
    // model
    ui_model_t m, prev;
    bool have_model;
    uint32_t (*rand32)(void);
    // BOOT splash before the first model (ui_set_identity)
    const char *id_board, *id_fw;
};

// Shared by ui.c and ui_view.c.
bool ui_p_visible(const ui_t *u, uint8_t page);
int ui_p_items(const ui_t *u, uint8_t menu, uint8_t items[UI_MAX_ITEMS]);
uint8_t ui_p_item(const ui_t *u); // item under the cursor
uint32_t ui_p_pending(const ui_model_t *m);
uint8_t ui_p_edit_current(const ui_t *u);
const char *ui_p_fe_name(const ui_model_t *m, uint8_t frontend);
void ui_p_screen_label(char *out, size_t cap, uint8_t screen_off);
const char *ui_p_wifi_ap_value(const ui_model_t *m); // "on", "off", "forced"
const char *ui_p_s(const char *s);                   // NULL -> ""
