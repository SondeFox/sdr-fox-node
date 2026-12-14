// SPDX-License-Identifier: Apache-2.0
//
// The text of every on-device screen (docs/UI.md §5-§7): ui_view() turns the
// state machine and its model into 8 rows of 21 cells plus attributes.
#include "ui_view.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "settings_rules.h"
#include "ui_wifi.h"

#define UI_AP_IP "192.168.4.1"
#define UI_USB_IP "192.168.7.1"
#define UI_RTLTCP_PORT "1234"

#if defined(__GNUC__)
#define UI_PRINTF(a, b) __attribute__((format(printf, a, b)))
#else
#define UI_PRINTF(a, b)
#endif

// ---------------------------------------------------------------- cells

static char cell_char(char c)
{
    const unsigned char u = (unsigned char)c;
    return (u >= 0x20 && u < 0x7f) || c == UI_SOLID_CELL ? c : '?';
}

static size_t slen(const char *s, size_t cap)
{
    size_t n = 0;
    while (n < cap && s[n]) {
        ++n;
    }
    return n;
}

// Writes text into row r from col, in a field of width cells; a longer text
// is cut to width - 1 characters plus '~'.
static void put(ui_screen_t *s, int r, int col, int width, const char *text)
{
    if (r < 0 || r > 7 || col < 0 || col > 20) {
        return;
    }
    if (width > 21 - col) {
        width = 21 - col;
    }
    if (width <= 0 || !text) {
        return;
    }
    size_t n = strlen(text);
    const bool cut = n > (size_t)width;
    if (cut) {
        n = (size_t)width - 1;
    }
    for (size_t i = 0; i < n; ++i) {
        s->row[r][col + (int)i] = cell_char(text[i]);
    }
    if (cut) {
        s->row[r][col + (int)n] = '~';
    }
}

static void line(ui_screen_t *s, int r, const char *text)
{
    put(s, r, 0, 21, text);
}

UI_PRINTF(3, 4) static void linef(ui_screen_t *s, int r, const char *fmt, ...)
{
    char b[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    line(s, r, b);
}

// A paired value: right ends at the field's last cell, the text on its left
// is cut with '~' to leave at least one space.
static void pair(ui_screen_t *s, int r, int col, int width, const char *left, const char *right)
{
    int rl = (int)strlen(right);
    if (rl > width) {
        rl = width;
    }
    put(s, r, col + width - rl, rl, right);
    if (width - rl - 1 > 0) {
        put(s, r, col, width - rl - 1, left);
    }
}

static void inv_row(ui_screen_t *s, int r)
{
    s->inv_rows |= (uint8_t)(1u << r);
}

static void inv_cells(ui_screen_t *s, int r, int c0, int c1)
{
    for (int c = c0; c <= c1; ++c) {
        s->inv_cells[r] |= 1u << c;
    }
}

static void clear_row(ui_screen_t *s, int r)
{
    memset(s->row[r], ' ', 21);
    s->row[r][21] = '\0';
    s->inv_rows &= (uint8_t)~(1u << r);
    s->inv_cells[r] = 0;
}

// The large line on rows r and r+1; the dump shows it on row r, with one space
// for each group gap.
static void big(ui_screen_t *s, int r, const char *text, bool grouped)
{
    char b[15];
    const size_t n = strlen(text);
    if (n > 14) {
        memcpy(b, text, 13);
        b[13] = '~';
        b[14] = '\0';
    } else {
        memcpy(b, text, n + 1);
    }
    for (size_t i = 0; b[i]; ++i) {
        const unsigned char c = (unsigned char)b[i];
        if (c < 0x20 || c >= 0x7f) {
            b[i] = '?';
        }
    }
    grouped = grouped && strlen(b) == UI_WIFI_PASS_LEN;
    s->big_row = (int8_t)r;
    memcpy(s->big, b, sizeof(b));
    s->big_grouped = grouped;
    if (grouped) {
        char d[15];
        snprintf(d, sizeof(d), "%.4s %.4s %.4s", b, b + 4, b + 8);
        line(s, r, d);
    } else {
        line(s, r, b);
    }
}

// ---------------------------------------------------------------- numbers

int ui_batt_pct(int mv)
{
    // Meshtastic's default Li-ion OCV_ARRAY (src/power.h; GPL-3.0, numeric
    // data only, see PROVENANCE.md): 100 % ... 0 % in 10 % steps.
    static const int MV[11] = {4190, 4050, 3990, 3890, 3800, 3720, 3630, 3530, 3420, 3300, 3100};
    if (mv < 2600) {
        return -1;
    }
    if (mv > 4200) {
        return 101;
    }
    if (mv >= MV[0]) {
        return 100;
    }
    if (mv <= MV[10]) {
        return 0;
    }
    for (int i = 1; i < 11; ++i) {
        if (mv >= MV[i]) {
            const int lo = MV[i], hi = MV[i - 1];
            return 100 - 10 * i + ((mv - lo) * 10 + (hi - lo) / 2) / (hi - lo);
        }
    }
    return 0;
}

static void mhz(char *b, size_t cap, uint32_t hz)
{
    snprintf(b, cap, "%.4f MHz", hz / 1e6);
}

static void uptime(char *b, size_t cap, uint32_t s)
{
    const unsigned d = (unsigned)(s / 86400u), h = (unsigned)(s / 3600u % 24u), m = (unsigned)(s / 60u % 60u);
    if (d) {
        snprintf(b, cap, "%ud %02u:%02u", d, h, m);
    } else {
        snprintf(b, cap, "%02u:%02u", h, m);
    }
}

static void phones(char *b, size_t cap, unsigned n, const char *one_verb, const char *many_verb)
{
    if (n == 1) {
        snprintf(b, cap, "1 phone%s", one_verb);
    } else {
        snprintf(b, cap, "%u phones%s", n, many_verb);
    }
}

static bool usb_link(const ui_model_t *m)
{
    return m->usb_net_running && m->usb_host;
}

static bool is_default_pass(const ui_model_t *m)
{
    return m->default_pass && m->default_pass[0] && !strncmp(m->pass, m->default_pass, sizeof(m->pass));
}

// ---------------------------------------------------------------- titles

static const char *menu_title(uint8_t menu)
{
    switch (menu) {
    case UI_MENU_WIFI:
        return "WI-FI SETUP";
    case UI_MENU_USB:
        return "USB SETUP";
    case UI_MENU_RADIO:
        return "RADIO SETUP";
    default:
        return "NODE";
    }
}

static const char *edit_title(uint8_t kind)
{
    switch (kind) {
    case UI_EDIT_CHANNEL:
        return "WI-FI CHANNEL";
    case UI_EDIT_USB_MODE:
        return "USB PORT MODE";
    case UI_EDIT_FRONTEND:
        return "FRONT END";
    default:
        return "SCREEN OFF AFTER";
    }
}

static const char *confirm_title(uint8_t kind)
{
    switch (kind) {
    case UI_CONFIRM_WIFI_OFF:
        return "TURN WI-FI OFF?";
    case UI_CONFIRM_SERIAL_ONCE:
        return "SERIAL FOR FLASHING?";
    default:
        return "RESTART?";
    }
}

static const char *title_of(const ui_t *u, uint8_t st)
{
    switch (st) {
    case UI_ST_EDIT:
        return edit_title(u->edit_kind);
    case UI_ST_CONFIRM:
        return confirm_title(u->confirm_kind);
    case UI_ST_NEWPASS:
        return "NEW WI-FI PASSWORD";
    case UI_ST_RESTART_PROMPT:
        return "RESTART TO APPLY";
    case UI_ST_RECOVERY:
        return "RECOVERY";
    default:
        return menu_title(u->menu);
    }
}

// ---------------------------------------------------------------- status pages

static void header(const ui_t *u, ui_screen_t *s, const char *title)
{
    const ui_model_t *m = &u->m;
    put(s, 0, 0, 11, title);
    s->row[0][11] = m->ap_up ? 'W' : '-';
    if (m->ap_up && m->stations > 0) {
        inv_cells(s, 0, 11, 11);
    }
    if (m->has_usb_otg) {
        s->row[0][12] = m->usb_failed        ? '!'
                        : !m->usb_net_running ? 'S'
                        : (m->usb_host && !m->usb_suspended) ? 'U'
                                                             : 'u';
    }
    if (m->client) {
        s->row[0][13] = '>';
    }
    if (ui_p_pending(m)) {
        s->row[0][14] = 'R';
        inv_cells(s, 0, 14, 14);
    }
    if (m->has_battery) {
        const int pct = ui_batt_pct(m->bat_mv);
        char b[8];
        if (pct < 0) {
            snprintf(b, sizeof(b), "  --");
        } else if (pct > 100 || m->bat_charging) {
            snprintf(b, sizeof(b), " chg");
        } else {
            snprintf(b, sizeof(b), "%3d%%", pct);
        }
        put(s, 0, 17, 4, b);
        if (pct >= 0 && pct <= 15 && !m->bat_charging) {
            inv_cells(s, 0, 17, 20);
        }
    }
}

// "403M: use 860-1020M", inverted: the radio cannot tune where the client
// asked, so the stream is noise.
static void freq_warning(ui_screen_t *s, int row, const ui_model_t *m)
{
    const uint32_t hz = m->native_iq ? m->center_hz : m->listen_hz;
    linef(s, row, "%luM: use %lu-%luM", (unsigned long)(hz / 1000000u),
          (unsigned long)(m->fe_min_hz / 1000000u), (unsigned long)(m->fe_max_hz / 1000000u));
    inv_row(s, row);
}

// HOME rows 4-5 while streaming, and the throughput/level rows.
static void home_stream_rows(const ui_t *u, ui_screen_t *s, bool all)
{
    const ui_model_t *m = &u->m;
    const char *link = m->client_link == UI_LINK_USB ? "USB" : m->client_link == UI_LINK_WIFI ? "WiFi" : NULL;
    char a[48], b[32];
    if (link) {
        // "to <peer> (USB|WiFi)"; the parentheses go first when it is too
        // long (a Wi-Fi peer 192.168.4.100-254), then §5.5's '~' cut.
        snprintf(a, sizeof(a), "to %.23s (%s)", m->peer, link);
        if (strlen(a) > 21) {
            snprintf(a, sizeof(a), "to %.23s %s", m->peer, link);
        }
    } else {
        snprintf(a, sizeof(a), "to %.23s", m->peer);
    }
    line(s, 4, a);
    if (m->freq_out_of_range) {
        // The client tuned where the chip cannot (an SX1272 at 403 MHz).
        freq_warning(s, 5, m);
    } else if (m->rate_too_high) {
        // The client asked for more than the node can feed (SDR++ defaults
        // to 2.4 MS/s): its stream is mostly gaps. Say what to set.
        linef(s, 5, "rate %luk: use %luk", (unsigned long)(m->rate_hz / 1000u),
              (unsigned long)(m->max_rate_hz / 1000u));
        inv_row(s, 5);
    } else {
        snprintf(a, sizeof(a), "%.2f Mbit/s", (double)m->mbit_s);
        snprintf(b, sizeof(b), "%lu kS/s", (unsigned long)(m->rate_hz / 1000u));
        pair(s, 5, 0, 21, a, b);
    }
    if (!all) {
        return;
    }
    mhz(a, sizeof(a), m->native_iq ? m->center_hz : m->listen_hz);
    snprintf(b, sizeof(b), "SNR %.1f", (double)m->snr_db);
    pair(s, 6, 0, 21, a, b);
    if (m->native_iq) {
        linef(s, 7, "%.0fdBFS loss %lu drop %lu", (double)m->level, (unsigned long)m->fifo_losses,
              (unsigned long)m->blocks_dropped);
    } else {
        linef(s, 7, "%.0fdBm lost %lu drop %lu", (double)m->level, (unsigned long)m->edge_overflows,
              (unsigned long)m->blocks_dropped);
    }
}

static void home_wifi_rows(const ui_t *u, ui_screen_t *s, bool with_ip)
{
    const ui_model_t *m = &u->m;
    if (!m->ap_up) {
        line(s, 4, "W off");
        return;
    }
    char a[48], b[8];
    snprintf(a, sizeof(a), "W %.32s", m->ssid);
    snprintf(b, sizeof(b), "ch %u", m->ap_channel);
    pair(s, 4, 0, 21, a, b);
    const size_t pl = slen(m->pass, sizeof(m->pass));
    if (pl == 0) {
        line(s, 5, "  open, no password");
    } else if (pl > 16) {
        line(s, 5, "  pw: see WI-FI page");
    } else {
        linef(s, 5, "  pw %.16s", m->pass);
    }
    if (with_ip) {
        line(s, 6, "  " UI_AP_IP ":" UI_RTLTCP_PORT);
    }
}

static void usb_status_row(const ui_t *u, ui_screen_t *s, int r)
{
    const ui_model_t *m = &u->m;
    if (!m->has_usb_otg) {
        return;
    }
    line(s, r, m->usb_failed          ? "U start failed"
               : m->usb_serial_once   ? "U serial (1 boot)"
               : !m->usb_net_running  ? "U serial console"
               : !m->usb_host         ? "U no host (plug USB)"
               : m->usb_suspended     ? "U host asleep"
                                      : "U " UI_USB_IP ":" UI_RTLTCP_PORT);
}

static void page_home(const ui_t *u, ui_screen_t *s)
{
    const ui_model_t *m = &u->m;
    header(u, s, "HOME");
    line(s, 1, "tap:next hold:scr off");
    if (!m->fe_ok) {
        big(s, 2, "NO RADIO", false);
        linef(s, 4, "%s did not answer", m->chip && m->chip[0] ? m->chip : "radio");
        line(s, 5, "(see /api/log). Links");
        line(s, 6, "still work:");
        if (m->ap_up) {
            line(s, 7, "W " UI_AP_IP ":" UI_RTLTCP_PORT);
        } else if (usb_link(m)) {
            line(s, 7, "U " UI_USB_IP ":" UI_RTLTCP_PORT);
        } else if (m->has_usb_otg) {
            usb_status_row(u, s, 7);
        } else {
            line(s, 7, "W off");
        }
        return;
    }
    if (!m->ap_up && !usb_link(m)) {
        big(s, 2, "NO LINK", false);
        line(s, 4, "Wi-Fi is off and no");
        line(s, 5, "USB host is attached.");
        line(s, 6, "Plug in USB. To turn");
        line(s, 7, "Wi-Fi on: tap hold x2");
        return;
    }
    if (m->testgen) {
        big(s, 2, "TEST SIGNAL", false);
        if (m->client) {
            home_stream_rows(u, s, false);
        } else {
            home_wifi_rows(u, s, false);
        }
        line(s, 6, m->native_iq ? "synthetic IQ, no RF" : "synthetic FSK, no RF");
        inv_row(s, 6);
        line(s, 7, "radio: RADIO > hold");
        return;
    }
    if (m->client) {
        big(s, 2, "STREAMING", false);
        home_stream_rows(u, s, true);
        return;
    }
    big(s, 2, "READY", false);
    home_wifi_rows(u, s, true);
    usb_status_row(u, s, 7);
}

static void wifi_ssid_row(const ui_t *u, ui_screen_t *s, int r)
{
    char a[40], b[8];
    snprintf(a, sizeof(a), "%.32s", u->m.ssid);
    snprintf(b, sizeof(b), "ch %u", u->m.ap_channel);
    pair(s, r, 0, 21, a, b);
}

static void page_wifi(const ui_t *u, ui_screen_t *s)
{
    const ui_model_t *m = &u->m;
    header(u, s, "WI-FI");
    line(s, 1, "tap:next hold:Wi-Fi");
    const size_t pl = slen(m->pass, sizeof(m->pass));
    if (!m->ap_up) {
        big(s, 2, "Wi-Fi OFF", false);
        line(s, 4, "USB is the only link.");
        wifi_ssid_row(u, s, 5);
        if (pl == 0) {
            line(s, 6, "open, no password");
        } else {
            linef(s, 6, "pw %.64s", m->pass);
        }
        line(s, 7, "turn on: hold, hold");
        return;
    }
    wifi_ssid_row(u, s, 2);
    bool row5_free = true; // row 5 holds only a hint that the forced notice may replace
    if (pl == 0) {
        big(s, 3, "OPEN", false);
        line(s, 5, "no password: anyone");
        inv_row(s, 5);
        row5_free = false;
    } else if (pl == UI_WIFI_PASS_LEN && ui_wifi_pass_generated(m->pass)) {
        big(s, 3, m->pass, true);
        line(s, 5, "WPA2, type no spaces");
    } else if (pl <= 14) {
        big(s, 3, m->pass, false);
        if (is_default_pass(m)) {
            line(s, 5, "default pw: change it");
            inv_row(s, 5);
        } else {
            line(s, 5, "WPA2 password");
        }
    } else {
        // Small text wrapped at 21 over rows 3-5 (63 characters at most).
        char seg[22];
        for (int r = 0; r < 3 && (size_t)(21 * r) < pl; ++r) {
            snprintf(seg, sizeof(seg), "%.21s", m->pass + 21 * r);
            line(s, 3 + r, seg);
        }
        if (pl <= 42) {
            line(s, 5, is_default_pass(m) ? "default pw: change it" : "WPA2 password");
            if (is_default_pass(m)) {
                inv_row(s, 5);
            }
        } else {
            row5_free = false;
        }
    }
    char b[16];
    snprintf(b, sizeof(b), "%u joined", m->stations);
    pair(s, 6, 0, 21, UI_AP_IP, b);
    if (m->ap_forced && !m->ap_enabled) {
        // The setting is off, but no USB network runs this boot.
        const int r = row5_free ? 5 : 7;
        clear_row(s, r);
        line(s, r, "on for this boot only");
        inv_row(s, r);
        if (r == 5) {
            line(s, 7, "(no USB network now)");
        }
    } else {
        line(s, 7, "rtl_tcp :" UI_RTLTCP_PORT " web :80");
    }
}

static void q(ui_screen_t *s, int r, const char *text)
{
    put(s, r, 11, 10, text);
}

static void page_qr(const ui_t *u, ui_screen_t *s)
{
    const ui_model_t *m = &u->m;
    char ssid[33], pass[65];
    snprintf(ssid, sizeof(ssid), "%.32s", m->ssid);
    snprintf(pass, sizeof(pass), "%.64s", m->pass);
    s->qr = true;
    ui_wifi_qr_payload(s->qr_payload, sizeof(s->qr_payload), ssid, pass);
    q(s, 0, "JOIN WI-FI");
    q(s, 1, "or type:");
    // SSID on rows 2-3, broken after the last '-', '_' or space in the first 10.
    const size_t n = strlen(ssid);
    if (n <= 10) {
        q(s, 2, ssid);
    } else {
        size_t first = 10;
        for (size_t i = 0; i < 10; ++i) {
            if (ssid[i] == '-' || ssid[i] == '_' || ssid[i] == ' ') {
                first = i + 1;
            }
        }
        char a[11];
        memcpy(a, ssid, first);
        a[first] = '\0';
        q(s, 2, a);
        q(s, 3, ssid + first);
    }
    char ch[8];
    snprintf(ch, sizeof(ch), "ch %u", m->ap_channel);
    const size_t pl = strlen(pass);
    if (pl == 0) {
        q(s, 4, "open net:");
        q(s, 5, "no pass");
        q(s, 6, ch);
    } else {
        q(s, 4, "password");
        if (pl <= 10) {
            q(s, 5, pass);
            pair(s, 6, 11, 10, ch, "WPA2");
        } else if (ui_wifi_pass_generated(pass)) {
            char a[9];
            memcpy(a, pass, 8);
            a[8] = '\0';
            q(s, 5, a);
            pair(s, 6, 11, 10, pass + 8, ch);
        } else if (pl <= 20) {
            char a[11];
            memcpy(a, pass, 10);
            a[10] = '\0';
            q(s, 5, a);
            q(s, 6, pass + 10);
        } else {
            q(s, 5, "see WI-FI");
            q(s, 6, "page");
        }
    }
    q(s, 7, "hold:setup");
}

static void page_usb(const ui_t *u, ui_screen_t *s)
{
    const ui_model_t *m = &u->m;
    header(u, s, "USB");
    line(s, 1, "tap:next hold:USB");
    if (m->usb_failed) {
        line(s, 2, "port: network FAILED");
        inv_row(s, 2);
        line(s, 3, "see /api/log. Wi-Fi");
        line(s, 4, "is on for this boot.");
        return;
    }
    if (m->usb_serial_once) {
        line(s, 2, "port: serial, 1 boot");
        line(s, 3, "flash with esptool");
        line(s, 4, "now. Next boot: USB");
        line(s, 5, "network again.");
        line(s, 7, "Wi-Fi is the link.");
        return;
    }
    if (!m->usb_net_running) {
        line(s, 2, "port: serial console");
        line(s, 3, "USB-Serial-JTAG: logs");
        line(s, 4, "and esptool. No USB");
        line(s, 5, "network this boot.");
        if (m->usb_mode == USB_MODE_NETWORK) {
            line(s, 7, "network after restart");
            inv_row(s, 7);
        } else {
            line(s, 7, "Wi-Fi is the link.");
        }
        return;
    }
    char kind[8] = "";
    const char *k = ui_p_s(m->usb_kind);
    size_t i = 0;
    for (; k[i] && i < sizeof(kind) - 1; ++i) {
        kind[i] = (k[i] >= 'a' && k[i] <= 'z') ? (char)(k[i] - 'a' + 'A') : k[i];
    }
    kind[i] = '\0';
    if (kind[0]) {
        linef(s, 2, "port: network (%s)", kind);
    } else {
        line(s, 2, "port: network");
    }
    line(s, 3, !m->usb_host ? "host: none - plug in" : m->usb_suspended ? "host: asleep/locked" : "host: attached");
    line(s, 4, "node " UI_USB_IP);
    line(s, 5, "rtl_tcp :" UI_RTLTCP_PORT " web :80");
    linef(s, 6, "rx %-7lu tx %lu", (unsigned long)m->usb_rx, (unsigned long)m->usb_tx);
    if (m->usb_mode == USB_MODE_SERIAL) {
        line(s, 7, "serial after restart");
        inv_row(s, 7);
    } else {
        linef(s, 7, "tx drop %-3lu retry %lu", (unsigned long)m->usb_tx_drops, (unsigned long)m->usb_tx_retries);
    }
}

static void page_radio(const ui_t *u, ui_screen_t *s)
{
    const ui_model_t *m = &u->m;
    header(u, s, "RADIO");
    line(s, 1, "tap:next hold:radio");
    if (!m->fe_ok) {
        linef(s, 2, "%s NOT FOUND", m->chip && m->chip[0] ? m->chip : "RADIO");
        inv_row(s, 2);
        line(s, 3, "check /api/log");
        return;
    }
    if (m->testgen) {
        line(s, 2, m->native_iq ? "TEST GEN IQ - NO RF" : "TEST GEN FSK - NO RF");
        inv_row(s, 2);
    } else {
        pair(s, 2, 0, 21, ui_p_s(m->fe_label), "ok");
    }
    char a[32];
    if (m->native_iq) {
        mhz(a, sizeof(a), m->center_hz);
        linef(s, 3, "ctr %s", a);
        if (m->freq_out_of_range) {
            freq_warning(s, 4, m);
        } else if (m->rate_too_high) {
            linef(s, 4, "rate %luk: use %luk", (unsigned long)(m->rate_hz / 1000u),
                  (unsigned long)(m->max_rate_hz / 1000u));
            inv_row(s, 4);
        } else {
            linef(s, 4, "%luk  in %.0f S/s", (unsigned long)(m->rate_hz / 1000u), m->in_rate);
        }
        linef(s, 5, "%.0fdBFS  SNR %.1f dB", (double)m->level, (double)m->snr_db);
        linef(s, 6, "FIFO loss %lu  err %lu", (unsigned long)m->fifo_losses, (unsigned long)m->fifo_errors);
        char g[8];
        if (m->gain_step) {
            snprintf(g, sizeof(g), "%u", m->gain_step);
        } else {
            snprintf(g, sizeof(g), "AGC");
        }
        linef(s, 7, "gain %s drop %lu cpu%.0f%%", g, (unsigned long)m->blocks_dropped,
              (double)m->cpu_load * 100.0);
    } else {
        // "follow" / "fixed" / "scan" -> "fol" / "fix" / "scan"
        const char *mode = ui_p_s(m->mode);
        char md[5];
        snprintf(md, sizeof(md), "%.*s", !strncmp(mode, "scan", 4) ? 4 : 3, mode);
        mhz(a, sizeof(a), m->listen_hz);
        linef(s, 3, "lsn %s %s", a, md);
        if (m->freq_out_of_range) {
            freq_warning(s, 4, m);
        } else if (m->rate_too_high) {
            linef(s, 4, "rate %luk: use %luk", (unsigned long)(m->rate_hz / 1000u),
                  (unsigned long)(m->max_rate_hz / 1000u));
            inv_row(s, 4);
        } else {
            linef(s, 4, "%luk  prof %s", (unsigned long)(m->rate_hz / 1000u), ui_p_s(m->profile));
        }
        linef(s, 5, "%.0fdBm fl %.0f SNR %.0f", (double)m->level, (double)m->floor, (double)m->snr_db);
        linef(s, 6, "AFC %+ld Hz duty %.0f%%", (long)m->afc_hz, (double)m->duty * 100.0);
        linef(s, 7, "edges %lu/s  lost %lu", (unsigned long)m->edges_per_s, (unsigned long)m->edge_overflows);
    }
}

static void pending_text(char *b, size_t cap, uint32_t p)
{
    snprintf(b, cap, "%s", p == (SETTINGS_PENDING_USB_MODE | SETTINGS_PENDING_FRONTEND) ? "USB+radio"
                           : (p & SETTINGS_PENDING_USB_MODE)                             ? "USB port"
                                                                                         : "radio");
}

static void page_node(const ui_t *u, ui_screen_t *s)
{
    const ui_model_t *m = &u->m;
    header(u, s, "NODE");
    line(s, 1, "tap:next hold:node");
    const int pct = ui_batt_pct(m->bat_mv);
    char a[40], b[24];
    if (!m->has_battery || pct < 0) {
        line(s, 2, "battery: none");
    } else {
        snprintf(a, sizeof(a), "battery %.2f V", m->bat_mv / 1000.0);
        if (pct > 100 || m->bat_charging) {
            snprintf(b, sizeof(b), "chg%c", m->bat_cal ? ' ' : '?');
        } else {
            snprintf(b, sizeof(b), "%d%%%c", pct, m->bat_cal ? ' ' : '?');
        }
        pair(s, 2, 0, 21, a, b);
    }
    uptime(b, sizeof(b), m->uptime_s);
    linef(s, 3, "up %s", b);
    line(s, 4, ui_p_s(m->board));
    snprintf(a, sizeof(a), "fw %.30s", ui_p_s(m->fw));
    snprintf(b, sizeof(b), "reset: %.10s", ui_p_s(m->reset));
    pair(s, 5, 0, 21, a, b);
    linef(s, 6, "heap %luK psram %.1fM", (unsigned long)(m->heap_free / 1024u), m->psram_free / 1048576.0);
    const uint32_t p = ui_p_pending(m);
    if (p) {
        pending_text(b, sizeof(b), p);
        linef(s, 7, "restart for %s", b); // "restart pending: USB+radio" would not fit
        inv_row(s, 7);
    } else if (m->screen_off == 0) {
        line(s, 7, "screen always on");
    } else {
        ui_p_screen_label(b, sizeof(b), m->screen_off);
        linef(s, 7, "screen off after %s", b);
    }
}

// ---- TRACKER (§6.8): read-only, so every text here must fit by itself.

// A count in at most max (>= 4) characters: exact while it fits, then whole
// thousands ("12k"), millions ("12M") and billions ("4G"), rounded down.
static void count(char *b, size_t cap, uint32_t n, int max)
{
    static const char UNIT[3] = {'k', 'M', 'G'};
    if (snprintf(b, cap, "%lu", (unsigned long)n) <= max) {
        return;
    }
    for (int i = 0; i < 3; ++i) {
        n /= 1000u;
        if (snprintf(b, cap, "%lu%c", (unsigned long)n, UNIT[i]) <= max) {
            return;
        }
    }
}

// "7 s ago" under 100 s, "12 min ago" under 100 min, then hours; 10 characters
// at most (">999 h ago": 1000 hours or more, six weeks).
static void age(char *b, size_t cap, uint32_t s)
{
    if (s < 100u) {
        snprintf(b, cap, "%lu s ago", (unsigned long)s);
    } else if (s < 100u * 60u) {
        snprintf(b, cap, "%lu min ago", (unsigned long)(s / 60u));
    } else if (s < 1000u * 3600u) {
        snprintf(b, cap, "%lu h ago", (unsigned long)(s / 3600u));
    } else {
        snprintf(b, cap, ">999 h ago");
    }
}

// "12345 m"; 8 characters at most. Empty without an altitude (INT32_MIN).
static void altitude(char *b, size_t cap, int32_t m)
{
    if (m == INT32_MIN) {
        b[0] = '\0';
    } else if (m > 99999) {
        snprintf(b, cap, ">99999 m");
    } else if (m < -9999) {
        snprintf(b, cap, "<-9999 m");
    } else {
        snprintf(b, cap, "%ld m", (long)m);
    }
}

static void page_tracker(const ui_t *u, ui_screen_t *s)
{
    const ui_model_t *m = &u->m;
    header(u, s, "TRACKER");
    line(s, 1, "tap:next hold:scr off");
    char a[32], b[24], n[16];
    bool off = false;
    switch (m->trk_state) {
    case UI_TRK_IDLE:
        line(s, 2, "on: nothing to decode");
        break;
    case UI_TRK_CLIENT:
        line(s, 2, "paused: SDR client");
        break;
    case UI_TRK_REPLAY:
        line(s, 2, "decoding a recording");
        break;
    case UI_TRK_DECODING:
        if (m->trk_n_freqs > 1) {
            snprintf(b, sizeof(b), "%u freqs", m->trk_n_freqs);
        } else {
            mhz(b, sizeof(b), m->trk_freq_hz);
        }
        pair(s, 2, 0, 21, "decoding", b);
        break;
    default: // UI_TRK_OFF
        line(s, 2, "off (set on web page)");
        off = true;
        break;
    }
    if (!off) { // rows 3-5: what it decodes; nothing while it is off
        if (m->trk_overload) {
            line(s, 3, "OVERLOAD: input lost");
            inv_row(s, 3);
        } else {
            // 12 + 1 + 8 columns: "99999 frames", and "load100%" closes up.
            count(n, sizeof(n), m->trk_frames, 5);
            snprintf(a, sizeof(a), "%s frame%s", n, m->trk_frames == 1 ? "" : "s");
            snprintf(b, sizeof(b), "load%s%u%%", m->trk_load_pct < 100 ? " " : "", m->trk_load_pct);
            pair(s, 3, 0, 21, a, b);
        }
        if (!m->trk_sonde) {
            line(s, 4, "no sonde heard yet");
        } else {
            snprintf(a, sizeof(a), "%.15s", m->trk_serial[0] ? m->trk_serial : "no serial yet");
            snprintf(b, sizeof(b), "%.10s", ui_p_s(m->trk_type));
            // The name whole, and what is left for the type (5 columns at
            // least): the type is the part one can do without.
            const int room = 21 - 1 - (int)strlen(a);
            if ((int)strlen(b) > room) {
                b[room - 1] = '~';
                b[room] = 0;
            }
            pair(s, 4, 0, 21, a, b);
            altitude(a, sizeof(a), m->trk_alt_m);
            age(b, sizeof(b), m->trk_age_s);
            pair(s, 5, 0, 21, a, b);
        }
    }
    switch (m->up_state) { // row 6: the upload to SondeHub
    case UI_UP_OFF:
        line(s, 6, "upload off");
        break;
    case UI_UP_NO_CALLSIGN:
        line(s, 6, "upload: no callsign");
        break;
    case UI_UP_NO_CLOCK:
        line(s, 6, "upload: no clock");
        break;
    case UI_UP_NO_UPLINK:
        line(s, 6, "upload: no uplink");
        break;
    case UI_UP_WAITING:
        line(s, 6, "upload: error, retry");
        break;
    case UI_UP_BLOCKED:
        line(s, 6, "upload: not in build");
        break;
    case UI_UP_READY:
        // "uploaded 9999" + 1 + "wait 99"; with 100 or more waiting only
        // "sent" fits ("sent 9999 wait 65535").
        snprintf(b, sizeof(b), "wait %u", m->up_wait);
        count(n, sizeof(n), m->up_sent, 4);
        snprintf(a, sizeof(a), "%s %s", m->up_wait < 100 ? "uploaded" : "sent", n);
        pair(s, 6, 0, 21, a, b);
        break;
    default: // UI_UP_NONE: no upload in this firmware
        break;
    }
    switch (m->gps_state) { // row 7: the GPS, or without one the clock
    case UI_GPS_OFF:
        line(s, 7, "GPS off");
        break;
    case UI_GPS_NO_MODULE:
        line(s, 7, "GPS: no module");
        break;
    case UI_GPS_SEARCH:
        line(s, 7, "GPS searching");
        break;
    case UI_GPS_FIX:
        snprintf(b, sizeof(b), "%u sat%s", m->gps_sats, m->gps_sats == 1 ? "" : "s");
        pair(s, 7, 0, 21, "GPS fix", b);
        break;
    default: // UI_GPS_NONE: no GPS on this board
        switch (m->clock_src) {
        case UI_CLK_SERVER:
            line(s, 7, "clock: time server");
            break;
        case UI_CLK_GPS:
            line(s, 7, "clock: GPS");
            break;
        case UI_CLK_HAND:
            line(s, 7, "clock: set by hand");
            break;
        default: // UI_CLK_NONE
            line(s, 7, "clock not set");
            break;
        }
        break;
    }
}

static void page(const ui_t *u, ui_screen_t *s, uint8_t p)
{
    switch (p) {
    case UI_PG_WIFI:
        page_wifi(u, s);
        break;
    case UI_PG_QR:
        page_qr(u, s);
        break;
    case UI_PG_USB:
        page_usb(u, s);
        break;
    case UI_PG_RADIO:
        page_radio(u, s);
        break;
    case UI_PG_NODE:
        page_node(u, s);
        break;
    case UI_PG_TRACKER:
        page_tracker(u, s);
        break;
    default:
        page_home(u, s);
        break;
    }
}

// ---------------------------------------------------------------- menus etc.

static const char *item_label(uint8_t it)
{
    switch (it) {
    case UI_IT_NEWPASS:
        return "New password";
    case UI_IT_WIFI_AP:
        return "Wi-Fi AP";
    case UI_IT_CHANNEL:
        return "Channel";
    case UI_IT_PORT_MODE:
        return "Port mode";
    case UI_IT_SERIAL_ONCE:
        return "Serial for flashing";
    case UI_IT_FRONTEND:
        return "Front end";
    case UI_IT_RESCAN:
        return "Rescan";
    case UI_IT_RESTART:
        return "Restart";
    case UI_IT_SCREEN:
        return "Screen off";
    default:
        return "Back";
    }
}

// Value shown right-aligned; returns true when it waits for a restart.
static bool item_value(const ui_t *u, uint8_t it, char *b, size_t cap)
{
    const ui_model_t *m = &u->m;
    b[0] = '\0';
    switch (it) {
    case UI_IT_WIFI_AP:
        snprintf(b, cap, "%s", ui_p_wifi_ap_value(m));
        return false;
    case UI_IT_CHANNEL:
        snprintf(b, cap, "%u", m->ap_channel);
        return false;
    case UI_IT_PORT_MODE: {
        const bool p = m->usb_mode != m->boot_usb_mode;
        snprintf(b, cap, "%s%s", m->usb_mode == USB_MODE_SERIAL ? "serial" : "network", p ? "*" : "");
        return p;
    }
    case UI_IT_FRONTEND: {
        const bool p = m->frontend != m->boot_frontend;
        snprintf(b, cap, "%s%s", ui_p_fe_name(m, m->frontend), p ? "*" : "");
        return p;
    }
    case UI_IT_SCREEN:
        ui_p_screen_label(b, cap, m->screen_off);
        return false;
    default:
        return false;
    }
}

static const char *item_help(const ui_t *u, uint8_t it, char *b, size_t cap)
{
    const ui_model_t *m = &u->m;
    switch (it) {
    case UI_IT_NEWPASS:
        return "random 12 chars + QR";
    case UI_IT_WIFI_AP:
        return m->ap_enabled ? "off: USB-only, live" : m->ap_forced ? "forced on: hold=keep" : "on: applies now";
    case UI_IT_CHANNEL:
        return "1, 6, 11; applies now";
    case UI_IT_PORT_MODE:
    case UI_IT_FRONTEND:
        return "applies at restart";
    case UI_IT_SERIAL_ONCE:
        return "1 boot, for esptool";
    case UI_IT_RESCAN:
        return "sweep the span again";
    case UI_IT_RESTART: {
        const uint32_t p = ui_p_pending(m);
        if (!p) {
            return "clients drop ~3 s";
        }
        char t[12];
        pending_text(t, sizeof(t), p);
        snprintf(b, cap, "applies: %s", t);
        return b;
    }
    case UI_IT_SCREEN:
        return "any press wakes it";
    default:
        return "";
    }
}

static void title(ui_screen_t *s, const char *t, const char *hint)
{
    line(s, 0, t);
    line(s, 1, hint);
}

static void v_menu(const ui_t *u, ui_screen_t *s)
{
    title(s, menu_title(u->menu), "tap:move hold:select");
    uint8_t it[UI_MAX_ITEMS];
    const int n = ui_p_items(u, u->menu, it);
    const int cur = u->cursor < n ? u->cursor : n - 1;
    bool star = false;
    char v[24], h[24];
    for (int i = 0; i < n && i < 5; ++i) {
        const int r = 2 + i;
        s->row[r][0] = i == cur ? '>' : ' ';
        star |= item_value(u, it[i], v, sizeof(v));
        if (v[0]) {
            pair(s, r, 1, 20, item_label(it[i]), v);
        } else {
            put(s, r, 1, 20, item_label(it[i]));
        }
        if (i == cur) {
            inv_row(s, r);
        }
    }
    if (star && n < 5) {
        line(s, 6, "* = after restart");
    }
    line(s, 7, item_help(u, it[cur], h, sizeof(h)));
}

static void v_edit(const ui_t *u, ui_screen_t *s)
{
    const ui_model_t *m = &u->m;
    title(s, edit_title(u->edit_kind), "tap:change hold:set");
    const uint8_t v = u->edit_val, cur = ui_p_edit_current(u);
    char a[24], now[24];
    switch (u->edit_kind) {
    case UI_EDIT_CHANNEL:
        snprintf(a, sizeof(a), "ch %u", v);
        snprintf(now, sizeof(now), "%u", cur);
        big(s, 3, a, false);
        if (v != cur) {
            linef(s, 5, "now %u  (1, 6 or 11)", cur);
        }
        if (m->stations) {
            phones(a, sizeof(a), m->stations, " drops, then", " drop, then");
            line(s, 6, a);
            line(s, 7, "rejoins by itself.");
        } else {
            line(s, 6, "no phone joined now");
        }
        break;
    case UI_EDIT_USB_MODE:
        big(s, 3, v == USB_MODE_SERIAL ? "SERIAL" : "NETWORK", false);
        snprintf(now, sizeof(now), "%s", cur == USB_MODE_SERIAL ? "serial" : "network");
        if (v != cur) {
            linef(s, 5, "now: %s", now);
        }
        if (v == USB_MODE_SERIAL) {
            line(s, 6, "logs + esptool, no");
            line(s, 7, "USB network. Restart.");
        } else {
            line(s, 6, "USB network device");
            line(s, 7, UI_USB_IP ". Restart.");
        }
        break;
    case UI_EDIT_FRONTEND:
        big(s, 3, ui_p_fe_name(m, v), false);
        snprintf(now, sizeof(now), "%s", ui_p_fe_name(m, cur));
        if (v != cur) {
            linef(s, 5, "now: %s", now);
        }
        if (v == FRONTEND_TESTGEN_IQ) {
            line(s, 6, "synthetic IQ, no RF:");
            line(s, 7, "tests link + client");
        } else if (v == FRONTEND_TESTGEN_EDGES) {
            line(s, 6, "synthetic sonde FSK,");
            line(s, 7, "no RF. Restart.");
        } else {
            line(s, 6, "real radio. Restart.");
        }
        break;
    default:
        ui_p_screen_label(a, sizeof(a), v);
        big(s, 3, a, false);
        ui_p_screen_label(now, sizeof(now), cur);
        if (v != cur) {
            linef(s, 5, "now: %s", now);
        }
        if (v == 0) {
            line(s, 6, "never: dims + shifts");
            line(s, 7, "to limit burn-in");
        } else {
            line(s, 6, "any press wakes it;");
            line(s, 7, "dims after 30 s");
        }
        break;
    }
    if (v == cur) {
        // "now X - hold: keep", shortened when it does not fit.
        char k[48];
        snprintf(k, sizeof(k), "now %s - hold: keep", now);
        if (strlen(k) > 21) {
            snprintf(k, sizeof(k), "now %s - keep", now);
        }
        line(s, 5, k);
    }
}

static void choices(ui_screen_t *s, int r, uint8_t cur, const char *a, const char *b)
{
    s->row[r][0] = cur == 0 ? '>' : ' ';
    put(s, r, 1, 20, a);
    s->row[r + 1][0] = cur == 1 ? '>' : ' ';
    put(s, r + 1, 1, 20, b);
    inv_row(s, r + (cur ? 1 : 0));
}

static void v_confirm(const ui_t *u, ui_screen_t *s)
{
    const ui_model_t *m = &u->m;
    title(s, confirm_title(u->confirm_kind), "tap:move hold:select");
    char a[32];
    switch (u->confirm_kind) {
    case UI_CONFIRM_WIFI_OFF:
        if (usb_link(m)) {
            if (m->stations) {
                phones(a, sizeof(a), m->stations, " joined; a", " joined; a");
                line(s, 2, a);
            } else {
                line(s, 2, "No phone joined; a");
            }
            line(s, 3, "client on Wi-Fi will");
            line(s, 4, "drop. USB stays up.");
        } else {
            line(s, 2, "No USB host now: no");
            line(s, 3, "link until you plug");
            line(s, 4, "in USB.");
        }
        choices(s, 6, u->ccur, "Cancel", "Turn Wi-Fi off");
        break;
    case UI_CONFIRM_SERIAL_ONCE:
        line(s, 2, "Restart with USB as a");
        line(s, 3, "serial port for one");
        line(s, 4, "boot (esptool). USB +");
        line(s, 5, m->ap_enabled ? "Wi-Fi clients drop." : "Wi-Fi on for it.");
        choices(s, 6, u->ccur, "Cancel", "Restart to serial");
        break;
    default: {
        line(s, 2, "Clients drop; back in");
        line(s, 3, "about 3 s.");
        const uint32_t p = ui_p_pending(m);
        if (p == (SETTINGS_PENDING_USB_MODE | SETTINGS_PENDING_FRONTEND)) {
            line(s, 4, "Applies: USB port and");
            line(s, 5, "front end.");
        } else if (p & SETTINGS_PENDING_USB_MODE) {
            line(s, 4, "Applies: USB port =");
            line(s, 5, m->usb_mode == USB_MODE_SERIAL ? "serial." : "network.");
        } else if (p & SETTINGS_PENDING_FRONTEND) {
            line(s, 4, "Applies: front end =");
            linef(s, 5, "%s.", ui_p_fe_name(m, m->frontend));
        }
        choices(s, 6, u->ccur, "Cancel", "Restart now");
        break;
    }
    }
}

static void v_newpass(const ui_t *u, ui_screen_t *s)
{
    title(s, "NEW WI-FI PASSWORD", "tap:move hold:select");
    line(s, 2, "new:");
    big(s, 3, u->cand, true);
    if (u->m.stations) {
        char a[32];
        phones(a, sizeof(a), u->m.stations, " will drop", " will drop");
        line(s, 5, a);
    } else {
        line(s, 5, "old password stops");
    }
    choices(s, 6, u->ccur, "Cancel", "Use it, show QR");
}

static void v_restart_prompt(const ui_t *u, ui_screen_t *s)
{
    const ui_model_t *m = &u->m;
    // The saved value, which may since have changed from the web (to another
    // pending one: set back, the prompt closes, §7.7).
    const uint8_t saved = ui_p_edit_current(u);
    title(s, "RESTART TO APPLY", "tap:move hold:select");
    if (u->edit_kind == UI_EDIT_USB_MODE) {
        line(s, 2, "Saved: USB port mode");
        linef(s, 3, "= %s. It runs", saved == USB_MODE_SERIAL ? "serial" : "network");
        line(s, 4, "after a restart; now");
        linef(s, 5, "still %s.", m->boot_usb_mode == USB_MODE_SERIAL ? "serial" : "network");
    } else {
        line(s, 2, "Saved: front end =");
        linef(s, 3, "%s. It runs", ui_p_fe_name(m, saved));
        line(s, 4, "after a restart; now");
        linef(s, 5, "still %s.", ui_p_fe_name(m, m->boot_frontend));
    }
    choices(s, 6, u->ccur, "Later", "Restart now");
}

static void v_recovery(const ui_t *u, ui_screen_t *s)
{
    title(s, "RECOVERY", "tap:move hold:select");
    choices(s, 2, u->ccur, "Links on", "Exit");
    if (u->ccur) {
        line(s, 5, "back to the page");
    } else if (u->m.has_usb_otg) {
        line(s, 5, "Wi-Fi AP on now, USB");
        line(s, 6, "network at restart,");
        line(s, 7, "ch 1-11, pw kept.");
    } else {
        line(s, 5, "Wi-Fi AP on, channel");
        line(s, 6, "1-11, pw kept.");
    }
}

static void v_note(const ui_t *u, ui_screen_t *s)
{
    const ui_model_t *m = &u->m;
    const bool toast = u->msg_id > UI_MSG_NOTE_LAST;
    if (toast) {
        line(s, 0, menu_title(u->menu));
    } else {
        line(s, 1, "press: OK");
    }
    char a[32];
    switch (u->msg_id) {
    case UI_MSG_CANT_WIFI_OFF_SERIAL:
    case UI_MSG_CANT_WIFI_OFF_NOUSB:
        line(s, 0, "CAN'T TURN WI-FI OFF");
        line(s, 2, "It would leave no");
        if (u->msg_id == UI_MSG_CANT_WIFI_OFF_SERIAL) {
            line(s, 3, "network link: the USB");
            line(s, 4, "port is set to serial");
            line(s, 5, "console. Set USB port");
            line(s, 6, "mode to network");
            line(s, 7, "first.");
        } else {
            line(s, 3, "network link: USB is");
            line(s, 4, "not a network device");
            line(s, 5, "this boot. Restart");
            line(s, 6, "first.");
        }
        break;
    case UI_MSG_CANT_USE_SERIAL:
        line(s, 0, "CAN'T USE SERIAL");
        line(s, 2, "Wi-Fi is off, so USB");
        line(s, 3, "is the only link.");
        line(s, 4, "Turn Wi-Fi on first.");
        break;
    case UI_MSG_WIFI_IS_OFF:
        line(s, 0, "WI-FI IS OFF");
        line(s, 2, "Turn the Wi-Fi AP on");
        line(s, 3, "first: a new password");
        line(s, 4, "applies to the AP.");
        break;
    case UI_MSG_FAILED:
        line(s, 0, "FAILED");
        line(s, 2, u->msg_arg);
        line(s, 3, "Nothing was changed.");
        break;
    case UI_MSG_LINKS_ON:
        line(s, 0, "LINKS ON");
        line(s, 2, "Wi-Fi AP is on.");
        if (u->msg_val) {
            line(s, 3, "USB port: network");
            line(s, 4, "after a restart.");
        }
        break;
    case UI_MSG_TOAST_WIFI_OFF:
        line(s, 3, "Wi-Fi is off.");
        line(s, 4, "USB: " UI_USB_IP);
        break;
    case UI_MSG_TOAST_WIFI_ON:
        line(s, 3, "Wi-Fi on:");
        linef(s, 4, "%.32s", m->ssid);
        break;
    case UI_MSG_TOAST_CHANNEL:
        linef(s, 3, "channel %ld", (long)u->msg_val);
        line(s, 4, "phones rejoin");
        break;
    case UI_MSG_TOAST_SCREEN:
        line(s, 3, "screen off after");
        ui_p_screen_label(a, sizeof(a), (uint8_t)u->msg_val);
        line(s, 4, a);
        break;
    case UI_MSG_TOAST_CANCELLED:
        line(s, 3, "change cancelled");
        break;
    case UI_MSG_TOAST_RESCAN:
        line(s, 3, "rescanning");
        break;
    default:
        break;
    }
}

static void v_restarting(const ui_t *u, ui_screen_t *s)
{
    const ui_model_t *m = &u->m;
    if (u->fx.kind == UI_FX_SERIAL_ONCE) {
        line(s, 0, "RESTARTING TO SERIAL");
        line(s, 2, "USB is a serial port");
        line(s, 3, "for this boot. Flash:");
        line(s, 4, "esptool --chip");
        line(s, 5, "esp32s3 write-flash");
        line(s, 6, "Next boot: network");
        line(s, 7, "device again.");
        return;
    }
    line(s, 0, "RESTARTING");
    line(s, 2, "back in about 3 s");
    // Only the links that will exist after the restart.
    const bool usb_next = m->has_usb_otg && m->usb_mode == USB_MODE_NETWORK;
    if (m->ap_enabled || !usb_next) {
        linef(s, 4, "W %.32s", m->ssid);
    }
    if (usb_next) {
        line(s, 5, "U " UI_USB_IP);
    }
}

static void v_boot(const ui_t *u, ui_screen_t *s)
{
    // Board and firmware from ui_set_identity() until the first model.
    const char *board = u->have_model && u->m.board ? u->m.board : u->id_board;
    const char *fw = u->have_model && u->m.fw ? u->m.fw : u->id_fw;
    line(s, 0, "SDR-FOX node");
    line(s, 1, ui_p_s(board));
    if (fw && fw[0]) {
        linef(s, 7, "fw %s", fw);
    }
    line(s, 3, "starting...");
    line(s, 5, "tap: next");
    line(s, 6, "hold 1 s: open/select");
}

// ---------------------------------------------------------------- row 1

static void hold_label(const ui_t *u, char *b, size_t cap)
{
    const ui_model_t *m = &u->m;
    if (u->press_note) {
        // The press began on a note: its release only dismisses it, even once
        // the note has timed out under it (§7.9).
        snprintf(b, cap, "ok");
        return;
    }
    switch (u->st) {
    case UI_ST_MENU:
        switch (ui_p_item(u)) {
        case UI_IT_NEWPASS:
            snprintf(b, cap, "new password");
            break;
        case UI_IT_WIFI_AP:
            snprintf(b, cap, "%s", m->ap_enabled ? "Wi-Fi off..." : "Wi-Fi on");
            break;
        case UI_IT_CHANNEL:
            snprintf(b, cap, "edit channel");
            break;
        case UI_IT_PORT_MODE:
            snprintf(b, cap, "edit USB port");
            break;
        case UI_IT_SERIAL_ONCE:
            snprintf(b, cap, "serial...");
            break;
        case UI_IT_FRONTEND:
            snprintf(b, cap, "edit radio");
            break;
        case UI_IT_RESCAN:
            snprintf(b, cap, "rescan");
            break;
        case UI_IT_RESTART:
            snprintf(b, cap, "restart...");
            break;
        case UI_IT_SCREEN:
            snprintf(b, cap, "edit timeout");
            break;
        default:
            snprintf(b, cap, "back");
            break;
        }
        break;
    case UI_ST_EDIT: {
        const uint8_t v = u->edit_val;
        if (u->taps == 0 || v == ui_p_edit_current(u)) {
            snprintf(b, cap, "keep");
        } else if (u->edit_kind == UI_EDIT_CHANNEL) {
            snprintf(b, cap, "set ch %u", v);
        } else if (u->edit_kind == UI_EDIT_USB_MODE) {
            snprintf(b, cap, "set %s", v == USB_MODE_SERIAL ? "serial" : "network");
        } else if (u->edit_kind == UI_EDIT_FRONTEND) {
            snprintf(b, cap, "set %s", ui_p_fe_name(m, v));
        } else {
            char t[12];
            ui_p_screen_label(t, sizeof(t), v);
            snprintf(b, cap, "set %s", t);
        }
        break;
    }
    case UI_ST_CONFIRM: {
        static const char *const ACT[] = {"Wi-Fi off", "to serial", "restart"};
        snprintf(b, cap, "%s", u->ccur ? ACT[u->confirm_kind <= UI_CONFIRM_RESTART ? u->confirm_kind : 2] : "cancel");
        break;
    }
    case UI_ST_NEWPASS:
        snprintf(b, cap, "%s", u->ccur ? "use password" : "cancel");
        break;
    case UI_ST_RESTART_PROMPT:
        snprintf(b, cap, "%s", u->ccur ? "restart" : "later");
        break;
    case UI_ST_RECOVERY:
        snprintf(b, cap, "%s", u->ccur ? "exit" : "links on");
        break;
    case UI_ST_NOTE:
        snprintf(b, cap, "ok");
        break;
    default: // PAGE, OFF
        switch (u->page) {
        case UI_PG_HOME:
        case UI_PG_TRACKER: // no menu: the hold is HOME's
            snprintf(b, cap, "screen off");
            break;
        case UI_PG_WIFI:
        case UI_PG_QR:
            snprintf(b, cap, "Wi-Fi setup");
            break;
        case UI_PG_USB:
            snprintf(b, cap, "USB setup");
            break;
        case UI_PG_RADIO:
            snprintf(b, cap, "radio setup");
            break;
        default:
            snprintf(b, cap, "node menu");
            break;
        }
        break;
    }
}

static void hold_row(const ui_t *u, ui_hold_t h, ui_screen_t *s)
{
    clear_row(s, 1);
    char b[24];
    switch (h.phase) {
    case UI_HOLD_BAR: {
        unsigned fill = (h.permille * 14u + 500u) / 1000u;
        if (fill > 14) {
            fill = 14;
        }
        line(s, 1, "hold [");
        for (unsigned i = 0; i < 14; ++i) {
            s->row[1][6 + i] = i < fill ? UI_SOLID_CELL : ' ';
        }
        s->row[1][20] = ']';
        break;
    }
    case UI_HOLD_LONG:
        hold_label(u, b, sizeof(b));
        linef(s, 1, "let go: %.13s", b);
        inv_row(s, 1);
        break;
    case UI_HOLD_CANCEL:
        linef(s, 1, "let go: cancel  rec %u", h.secs_left);
        break;
    case UI_HOLD_VLONG:
        line(s, 1, "let go: RECOVERY");
        inv_row(s, 1);
        break;
    case UI_HOLD_STUCK:
        line(s, 1, "stuck? let go");
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------- entry

void ui_view(const ui_t *u, ui_hold_t hold, uint32_t now_ms, ui_screen_t *s)
{
    memset(s, 0, sizeof(*s));
    for (int r = 0; r < 8; ++r) {
        memset(s->row[r], ' ', 21);
        s->row[r][21] = '\0';
    }
    s->big_row = -1;
    s->screen_on = u->screen_on;
    s->dimmed = u->dimmed;
    s->shift = ui_shift(u);

    const bool takes_input = u->st != UI_ST_BOOT && u->st != UI_ST_APPLYING && u->st != UI_ST_RESTARTING;
    // A swallowed press (it woke the screen, began where input is dropped, or
    // outlived its screen) shows nothing until it could still matter. One
    // that began on a note keeps its "let go: ok" (§4.3).
    const bool used_up = u->swallow && !u->press_note;
    const bool show_hold = takes_input && hold.phase != UI_HOLD_NONE &&
                           !(used_up && (hold.phase == UI_HOLD_BAR || hold.phase == UI_HOLD_LONG));
    const bool show_event = u->event_text[0] && (int32_t)(now_ms - u->event_until) < 0;
    bool fixed_row1 = false;
    switch (u->st) {
    case UI_ST_BOOT:
        v_boot(u, s);
        fixed_row1 = true;
        break;
    case UI_ST_OFF:
    case UI_ST_PAGE: {
        uint8_t p = u->page;
        if (p == UI_PG_QR) {
            // The QR field fills row 1: while hold feedback or an event line
            // shows, the WI-FI page is drawn so row 1 can carry it (§4.4).
            if (show_hold || show_event) {
                p = UI_PG_WIFI;
            } else {
                fixed_row1 = true;
            }
        }
        page(u, s, p);
        break;
    }
    case UI_ST_MENU:
        v_menu(u, s);
        break;
    case UI_ST_EDIT:
        v_edit(u, s);
        break;
    case UI_ST_CONFIRM:
        v_confirm(u, s);
        break;
    case UI_ST_NEWPASS:
        v_newpass(u, s);
        break;
    case UI_ST_RESTART_PROMPT:
        v_restart_prompt(u, s);
        break;
    case UI_ST_RECOVERY:
        v_recovery(u, s);
        break;
    case UI_ST_APPLYING:
        line(s, 0, title_of(u, u->fx_from));
        line(s, 3, "applying...");
        fixed_row1 = true;
        break;
    case UI_ST_NOTE:
        v_note(u, s);
        fixed_row1 = true;
        break;
    default:
        v_restarting(u, s);
        fixed_row1 = true;
        break;
    }
    if (show_hold) {
        hold_row(u, hold, s);
    } else if (!fixed_row1 && show_event) {
        clear_row(s, 1);
        line(s, 1, u->event_text);
    }
}

// ---------------------------------------------------------------- dump

typedef struct {
    char *p;
    size_t cap, n;
    bool ok;
} wr_t;

static void wc(wr_t *w, char c)
{
    if (w->n + 1 < w->cap) {
        w->p[w->n++] = c;
    } else {
        w->ok = false;
    }
}

static void ws(wr_t *w, const char *s)
{
    for (; *s; ++s) {
        wc(w, *s);
    }
}

static void wn(wr_t *w, unsigned v)
{
    char b[12];
    snprintf(b, sizeof(b), "%u", v);
    ws(w, b);
}

size_t ui_dump(const ui_screen_t *s, char *out, size_t cap)
{
    if (!out || cap == 0) {
        return 0;
    }
    wr_t w = {out, cap, 0, true};
    for (int r = 0; r < 8; ++r) {
        wc(&w, '|');
        for (int c = 0; c < 21; ++c) {
            char ch = s->row[r][c];
            if ((s->qr && c <= 10) || ch == UI_SOLID_CELL) {
                ch = '#';
            } else if ((unsigned char)ch < 0x20 || (unsigned char)ch >= 0x7f) {
                ch = '?';
            }
            wc(&w, ch);
        }
        ws(&w, "|\n");
    }
    ws(&w, "@ inv=");
    bool any = false;
    for (int r = 0; r < 8; ++r) {
        if (s->inv_rows & (1u << r)) {
            if (any) {
                wc(&w, ',');
            }
            wn(&w, (unsigned)r);
            ws(&w, ":*");
            any = true;
            continue;
        }
        for (int c = 0; c < 21; ++c) {
            if (!(s->inv_cells[r] & (1u << c))) {
                continue;
            }
            int e = c;
            while (e + 1 < 21 && (s->inv_cells[r] & (1u << (e + 1)))) {
                ++e;
            }
            if (any) {
                wc(&w, ',');
            }
            wn(&w, (unsigned)r);
            wc(&w, ':');
            wn(&w, (unsigned)c);
            if (e > c) {
                wc(&w, '-');
                wn(&w, (unsigned)e);
            }
            any = true;
            c = e;
        }
    }
    if (!any) {
        wc(&w, '-');
    }
    ws(&w, " big=");
    if (s->big_row < 0) {
        wc(&w, '-');
    } else {
        wn(&w, (unsigned)s->big_row);
        if (s->big_grouped) {
            wc(&w, 'g');
        }
    }
    ws(&w, " qr=");
    wc(&w, s->qr ? '1' : '0');
    ws(&w, " on=");
    wc(&w, s->screen_on ? '1' : '0');
    ws(&w, " dim=");
    wc(&w, s->dimmed ? '1' : '0');
    wc(&w, '\n');
    if (!w.ok) {
        out[0] = '\0';
        return 0;
    }
    out[w.n] = '\0';
    return w.n;
}
