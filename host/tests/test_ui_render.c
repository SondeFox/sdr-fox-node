// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Golden screens, raster goldens, QR checks and the view fuzz (docs/UI.md
// §15.3), and the interactive simulator of §15.6. Run from host/:
//   test_ui_render [--update] [--golden DIR] [--screens DIR]
//   test_ui_render --sim [--no-raster]    (also built as build/uisim)
// --update rewrites the goldens from the current code (review the diff
// against the mockups in docs/UI.md first); --screens writes a PBM of every
// golden (lit pixels white, as on the panel) plus a .payload file for the QR
// screens, for review and for tools/qr_decode_check.py.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "qrcodegen.h"
#include "settings_rules.h"
#include "ui.h"
#include "ui_fb.h"
#include "ui_raster.h"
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

static bool g_update;
static const char *g_dir = "tests/ui_golden";
static const char *g_screens;

static ui_t U;               // big: keep it off the stack
static ui_qr_cache_t QC;     // the firmware keeps one static cache too

// ---------------------------------------------------------------- files

static size_t read_file(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return (size_t)-1;
    }
    const size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = '\0';
    return n;
}

static bool write_file(const char *path, const void *buf, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        return false;
    }
    const bool ok = fwrite(buf, 1, n, f) == n;
    fclose(f);
    return ok;
}

// Compares text with the golden file (or rewrites it with --update).
static void golden(const char *name, const char *ext, const void *data, size_t n)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/%s.%s", g_dir, name, ext);
    if (g_update) {
        CHECK(write_file(path, data, n));
        return;
    }
    static char want[8192];
    const size_t got = read_file(path, want, sizeof(want));
    if (got == (size_t)-1) {
        fprintf(stderr, "  FAIL missing golden %s (run with --update)\n", path);
        ++failures;
        return;
    }
    if (got != n || memcmp(want, data, n) != 0) {
        fprintf(stderr, "  FAIL golden %s differs\n", path);
        if (!strcmp(ext, "txt")) {
            fprintf(stderr, "--- want\n%s--- got\n%.*s", want, (int)n, (const char *)data);
        }
        ++failures;
    }
}

// ---------------------------------------------------------------- dumps

static size_t row_golden(const ui_screen_t *s, int r, char *out, size_t cap)
{
    // One dump line plus the attribute items of that row.
    char full[2048];
    ui_dump(s, full, sizeof(full));
    const char *p = full;
    for (int i = 0; i < r; ++i) {
        p = strchr(p, '\n') + 1;
    }
    const char *e = strchr(p, '\n');
    size_t n = (size_t)snprintf(out, cap, "%.*s\n@ inv=", (int)(e - p), p);
    char items[256] = "";
    if (s->inv_rows & (1u << r)) {
        snprintf(items, sizeof(items), "%d:*", r);
    } else {
        for (int c = 0; c < 21; ++c) {
            if (s->inv_cells[r] & (1u << c)) {
                int k = c;
                while (k + 1 < 21 && (s->inv_cells[r] & (1u << (k + 1)))) {
                    ++k;
                }
                char it[16];
                if (k > c) {
                    snprintf(it, sizeof(it), "%s%d:%d-%d", items[0] ? "," : "", r, c, k);
                } else {
                    snprintf(it, sizeof(it), "%s%d:%d", items[0] ? "," : "", r, c);
                }
                strncat(items, it, sizeof(items) - strlen(items) - 1);
                c = k;
            }
        }
    }
    n += (size_t)snprintf(out + n, cap - n, "%s\n", items[0] ? items : "-");
    return n;
}

static void test_text_goldens(void)
{
    char dump[2048];
    ui_screen_t s;
    for (int i = 0; i < FX_N_GOLDENS; ++i) {
        const fx_golden_t *g = &FX_GOLDENS[i];
        fx_render(g, &U, &s);
        size_t n;
        if (g->row < 0) {
            n = ui_dump(&s, dump, sizeof(dump));
            CHECK(n > 0);
        } else {
            n = row_golden(&s, g->row, dump, sizeof(dump));
        }
        golden(g->name, "txt", dump, n);
    }
    printf("ok   text_goldens (%d)\n", FX_N_GOLDENS);
}

// ---------------------------------------------------------------- raster

static void render_fb(const fx_golden_t *g, ui_fb_t *fb, ui_screen_t *s)
{
    fx_render(g, &U, s);
    ui_raster(s, &QC, fb);
}

static const fx_golden_t *find_golden(const char *name)
{
    for (int i = 0; i < FX_N_GOLDENS; ++i) {
        if (!strcmp(FX_GOLDENS[i].name, name)) {
            return &FX_GOLDENS[i];
        }
    }
    return NULL;
}

static void test_raster_goldens(void)
{
    static const char *const NAMES[] = {"home_streaming", "wifi_generated", "qr_default", "menu_wifi"};
    ui_fb_t fb;
    ui_screen_t s;
    uint8_t pbm[UI_FB_PBM_MAX];
    for (size_t i = 0; i < sizeof(NAMES) / sizeof(NAMES[0]); ++i) {
        render_fb(find_golden(NAMES[i]), &fb, &s);
        const size_t n = ui_fb_to_pbm(&fb, pbm, sizeof(pbm), false);
        CHECK(n == 10 + UI_FB_BYTES);
        golden(NAMES[i], "pbm", pbm, n);
    }

    // wifi_generated: the grouped line is 116 px from x = 5, gaps at 41-44 and 81-84.
    render_fb(find_golden("wifi_generated"), &fb, &s);
    CHECK(s.big_row == 3 && s.big_grouped);
    int minx = 999, maxx = -1;
    bool gap_lit = false;
    for (int y = 24; y < 40; ++y) {
        for (int x = 0; x < 128; ++x) {
            if (!ui_fb_get(&fb, x, y)) {
                continue;
            }
            minx = x < minx ? x : minx;
            maxx = x > maxx ? x : maxx;
            if ((x >= 41 && x <= 44) || (x >= 81 && x <= 84)) {
                gap_lit = true;
            }
        }
    }
    CHECK(!gap_lit);
    CHECK(minx >= 5 && maxx <= 5 + 116 - 1);
    // Each group of 4 glyphs has ink of its own.
    for (int g = 0; g < 3; ++g) {
        bool ink = false;
        for (int y = 24; y < 40; ++y) {
            for (int x = 5 + 40 * g; x < 5 + 40 * g + 36; ++x) {
                ink |= ui_fb_get(&fb, x, y);
            }
        }
        CHECK(ink);
    }
    // menu_wifi: row 2 inverted over x 0-125, x 126-127 dark.
    render_fb(find_golden("menu_wifi"), &fb, &s);
    CHECK(s.inv_rows == (1u << 2));
    int lit = 0;
    for (int y = 16; y < 24; ++y) {
        for (int x = 0; x < 126; ++x) {
            lit += ui_fb_get(&fb, x, y);
        }
        CHECK(!ui_fb_get(&fb, 126, y) && !ui_fb_get(&fb, 127, y));
    }
    CHECK(lit > 126 * 8 / 2); // mostly lit: inverted text
    // home_streaming: the large word sits in rows 2-3 (y 16-31), never inverted.
    render_fb(find_golden("home_streaming"), &fb, &s);
    CHECK(s.big_row == 2 && !strcmp(s.big, "STREAMING"));
    printf("ok   raster_goldens\n");
}

// ---------------------------------------------------------------- QR

static int qr_ecc(const uint8_t qr[])
{
    // Format bits, first copy (qrcodegen drawFormatBits): returns 0 L, 1 M, 2 Q, 3 H.
    int bits = 0;
    for (int i = 0; i <= 5; ++i) {
        bits |= qrcodegen_getModule(qr, 8, i) << i;
    }
    bits |= qrcodegen_getModule(qr, 8, 7) << 6;
    bits |= qrcodegen_getModule(qr, 8, 8) << 7;
    bits |= qrcodegen_getModule(qr, 7, 8) << 8;
    for (int i = 9; i < 15; ++i) {
        bits |= qrcodegen_getModule(qr, 14 - i, 8) << i;
    }
    bits ^= 0x5412;
    static const int LEVEL[4] = {1, 0, 3, 2}; // code -> L M Q H index
    return LEVEL[(bits >> 13) & 3];
}

static int encode(const char *payload, uint8_t qr[], uint8_t tmp[])
{
    if (!qrcodegen_encodeText(payload, tmp, qr, qrcodegen_Ecc_LOW, 1, 9, qrcodegen_Mask_AUTO, true)) {
        return 0;
    }
    return qrcodegen_getSize(qr);
}

static void test_qr(void)
{
    static uint8_t qr[qrcodegen_BUFFER_LEN_FOR_VERSION(9)], tmp[qrcodegen_BUFFER_LEN_FOR_VERSION(9)];
    char p[224];
    CHECK(ui_wifi_qr_payload(p, sizeof(p), FX_SSID, "sondefox") == 37);
    CHECK(encode(p, qr, tmp) == 29);
    CHECK(qr_ecc(qr) == 1); // M after boost
    CHECK(ui_wifi_qr_payload(p, sizeof(p), FX_SSID, FX_GEN_PASS) == 41);
    CHECK(encode(p, qr, tmp) == 29);
    CHECK(qr_ecc(qr) == 1);
    CHECK(ui_wifi_qr_payload(p, sizeof(p), FX_SSID, "abcdefghjkmnpqrs") == 45);
    CHECK(encode(p, qr, tmp) == 29);
    CHECK(qr_ecc(qr) == 0); // 16 characters: 3-L

    // Module placement on qr_default: module (i, j) is the 2x2 block at
    // (3 + 2i, 2 + 2j), unlit when dark; every other pixel in x 0-64 is lit.
    ui_fb_t fb;
    ui_screen_t s;
    render_fb(find_golden("qr_default"), &fb, &s);
    CHECK(s.qr && QC.ok && QC.version == 3 && QC.scale == 2 && QC.x == 3 && QC.y == 2);
    CHECK(encode(s.qr_payload, qr, tmp) == 29);
    int bad = 0;
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x <= 64; ++x) {
            bool want = true;
            if (x >= 3 && x < 3 + 58 && y >= 2 && y < 2 + 58) {
                want = !qrcodegen_getModule(qr, (x - 3) / 2, (y - 2) / 2);
            }
            bad += ui_fb_get(&fb, x, y) != want;
        }
        bad += ui_fb_get(&fb, 65, y); // the dark gap
    }
    CHECK(bad == 0);
    // Module edges on even rows: rows 15 and 16 (the colour seam) are in
    // different modules.
    CHECK((15 - 2) / 2 != (16 - 2) / 2);

    // Worst case: a 32-character SSID and a 63-character password with every
    // character escaped (208 B) still encodes, at v <= 9 and 1x inside the field.
    char ssid[33], pass[64];
    memset(ssid, ';', 32);
    ssid[32] = '\0';
    for (int i = 0; i < 63; ++i) {
        pass[i] = "\\;,:\""[i % 5];
    }
    pass[63] = '\0';
    CHECK(ui_wifi_qr_payload(p, sizeof(p), ssid, pass) == 208);
    ui_screen_t w;
    memset(&w, 0, sizeof(w));
    for (int r = 0; r < 8; ++r) {
        memset(w.row[r], ' ', 21);
    }
    w.big_row = -1;
    w.qr = true;
    snprintf(w.qr_payload, sizeof(w.qr_payload), "%s", p);
    ui_raster(&w, &QC, &fb);
    CHECK(QC.ok && QC.version >= 4 && QC.version <= 9 && QC.scale == 1);
    const int n = 17 + 4 * QC.version;
    CHECK(QC.x >= 0 && QC.x + n <= 65 && QC.y >= 0 && QC.y + n <= 64);
    // The cache re-encodes only when the payload changes.
    const int v = QC.version;
    QC.version = 99;
    ui_raster(&w, &QC, &fb);
    CHECK(QC.version == 99);
    QC.version = v;
    printf("ok   qr (37 B 3-M, 41 B 3-M, 45 B 3-L, placement, 208 B v%d)\n", v);
}

// ---------------------------------------------------------------- fuzz

static bool unescape_field(const char **pp, char *out, size_t cap)
{
    const char *p = *pp;
    size_t n = 0;
    while (*p && *p != ';') {
        if (*p == '\\') {
            ++p;
            if (!*p) {
                return false;
            }
        }
        if (n + 1 >= cap) {
            return false;
        }
        out[n++] = *p++;
    }
    out[n] = '\0';
    if (*p != ';') {
        return false;
    }
    *pp = p + 1;
    return true;
}

// Parses a WIFI: payload back into SSID and password ("" when open).
static bool parse_payload(const char *p, char ssid[64], char pass[128])
{
    bool open;
    if (!strncmp(p, "WIFI:T:WPA;S:", 13)) {
        open = false;
        p += 13;
    } else if (!strncmp(p, "WIFI:T:nopass;S:", 16)) {
        open = true;
        p += 16;
    } else {
        return false;
    }
    if (!unescape_field(&p, ssid, 64)) {
        return false;
    }
    pass[0] = '\0';
    if (!open) {
        if (strncmp(p, "P:", 2)) {
            return false;
        }
        p += 2;
        if (!unescape_field(&p, pass, 128)) {
            return false;
        }
    }
    return !strcmp(p, ";");
}

#define N_VARIANTS 20 // 16-19: the TRACKER page is in the carousel

static ui_model_t variant(int k)
{
    ui_model_t m = fx_base();
    switch (k) {
    case 0:
        break;
    case 1: // 32-character SSID with characters that need escaping
        memset(m.ssid, 'S', 32);
        memcpy(m.ssid + 3, ";,:\\\"", 5);
        m.ssid[32] = '\0';
        break;
    case 2: // 63-character password
        for (int i = 0; i < 63; ++i) {
            m.pass[i] = "abc;,:\\\"xyz-1234"[i % 16];
        }
        m.pass[63] = '\0';
        break;
    case 3: // open network
        m.pass[0] = '\0';
        break;
    case 4:
        snprintf(m.peer, sizeof(m.peer), "%s", "255.255.255.255");
        m.client_link = UI_LINK_WIFI;
        m.mbit_s = 123.456f;
        break;
    case 5: // counters at UINT32_MAX
        m.usb_rx = m.usb_tx = m.usb_tx_drops = m.usb_tx_retries = UINT32_MAX;
        m.fifo_losses = m.fifo_errors = m.edge_overflows = m.edges_per_s = m.blocks_dropped = UINT32_MAX;
        m.uptime_s = m.heap_free = m.psram_free = UINT32_MAX;
        m.rate_hz = UINT32_MAX;
        m.stations = 255;
        break;
    case 6:
        m.center_hz = m.listen_hz = 2400000000u;
        m.rate_hz = 2400000u;
        m.in_rate = 2400012.0;
        break;
    case 7:
        m.snr_db = -12.3f;
        m.level = -127.6f;
        m.floor = -140.0f;
        break;
    case 8: // no OTG: no USB page, no Wi-Fi AP item, AP forced
        m.has_usb_otg = false;
        m.usb_net_running = m.usb_host = false;
        m.ap_forced = true;
        m.client_link = UI_LINK_WIFI;
        break;
    case 9:
        m.has_battery = false;
        m.bat_mv = -1;
        break;
    case 10:
        m.bat_mv = 4250; // charging
        m.bat_cal = false;
        break;
    case 11:
        m.bat_mv = 3000; // 0 %
        break;
    case 12: // AP down, no host: no link
        fx_ap_off(&m);
        m.usb_host = false;
        fx_no_client(&m);
        break;
    case 13: // SX127x test generator, serial USB, both restarts pending
        fx_sx(&m);
        fx_usb_serial(&m);
        m.testgen = true;
        m.frontend = FRONTEND_TESTGEN_IQ;
        m.usb_mode = USB_MODE_NETWORK;
        m.listen_mode = LISTEN_SCAN;
        m.mode = "scan";
        break;
    case 14: // no radio, NULL strings, channel 3 (set from the web), screen never
        m.fe_ok = false;
        m.fe_label = m.chip = m.profile = m.mode = m.usb_kind = m.reset = m.board = m.fw = NULL;
        m.ap_channel = 3;
        m.screen_off = 0;
        m.usb_suspended = true;
        m.usb_failed = true;
        m.usb_net_running = false;
        break;
    case 16: // TRACKER decoding, every number at its largest, no type name
        fx_tracker(&m);
        m.trk_freq_hz = m.trk_frames = m.trk_age_s = m.up_sent = UINT32_MAX;
        m.trk_load_pct = m.gps_sats = 255;
        m.up_wait = UINT16_MAX;
        m.trk_alt_m = 2000000000;
        snprintf(m.trk_serial, sizeof(m.trk_serial), "%s", "ABCDEFGHIJKLMNO"); // 15: all that fits
        m.trk_type = NULL;
        break;
    case 17: // TRACKER overloaded on 255 frequencies; a serial that is not text
             // and has no terminator, a long type name; no OTG, no GPS
        fx_tracker(&m);
        m.has_usb_otg = false;
        m.usb_net_running = m.usb_host = false;
        m.ap_forced = true;
        m.trk_n_freqs = 255;
        m.trk_overload = true;
        m.trk_alt_m = -2000000000;
        m.trk_age_s = UINT32_MAX;
        memset(m.trk_serial, 0xe9, sizeof(m.trk_serial));
        m.trk_serial[1] = '\t';
        m.trk_type = "a type name longer than the row is wide";
        m.up_state = UI_UP_BLOCKED;
        m.gps_state = UI_GPS_NONE;
        m.clock_src = UI_CLK_HAND;
        break;
    case 18: // TRACKER with values that are no state at all; AP down
        fx_tracker(&m);
        fx_ap_off(&m);
        m.trk_state = m.up_state = m.gps_state = m.clock_src = 255;
        m.trk_alt_m = INT32_MIN;
        break;
    case 19: // TRACKER paused by a client; no serial, no altitude, both restarts pending
        fx_tracker(&m);
        m.client = true;
        m.client_link = UI_LINK_WIFI;
        snprintf(m.peer, sizeof(m.peer), "%s", "255.255.255.255");
        m.trk_state = UI_TRK_CLIENT;
        m.trk_serial[0] = '\0';
        m.trk_alt_m = INT32_MIN;
        m.trk_age_s = 5999;
        m.up_wait = 256;
        m.up_sent = 99999999u;
        m.usb_mode = USB_MODE_SERIAL;
        m.frontend = FRONTEND_TESTGEN_IQ;
        m.bat_mv = 3000;
        break;
    default: // everything at once
        memset(m.ssid, '"', 32);
        m.ssid[32] = '\0';
        memset(m.pass, '\\', 63);
        m.pass[63] = '\0';
        snprintf(m.peer, sizeof(m.peer), "%s", "255.255.255.255");
        m.usb_rx = m.usb_tx = m.blocks_dropped = m.fifo_losses = UINT32_MAX;
        m.center_hz = m.listen_hz = 2400000000u;
        m.snr_db = -99.9f;
        m.bat_mv = 4300;
        m.stations = 99;
        m.ap_channel = 11;
        m.screen_off = 255;
        m.frontend = FRONTEND_TESTGEN_EDGES;
        m.usb_mode = USB_MODE_SERIAL;
        m.ap_forced = true;
        m.ap_enabled = 0;
        break;
    }
    return m;
}

static int fuzz_screens;

static void check_screen(const ui_t *u, ui_hold_t hold, uint32_t now)
{
    ui_screen_t s;
    ui_view(u, hold, now, &s);
    ++fuzz_screens;
    for (int r = 0; r < 8; ++r) {
        CHECK(s.row[r][21] == '\0');
        for (int c = 0; c < 21; ++c) {
            const unsigned char ch = (unsigned char)s.row[r][c];
            if (!((ch >= 0x20 && ch < 0x7f) || ch == 0x7f)) {
                fprintf(stderr, "  bad char %02x at %d:%d in %s\n", ch, r, c, ui_state_name(u));
                ++failures;
            }
        }
    }
    const bool status = (u->st == UI_ST_PAGE || u->st == UI_ST_OFF);
    if (s.big_row >= 0) {
        CHECK(s.big_row >= 2 && s.big_row <= 6);
        CHECK(strlen(s.big) <= 14 && strlen(s.big) > 0);
        CHECK(!(s.inv_rows & (3u << s.big_row))); // never inverted
        for (int c = 0; c < 21; ++c) {
            CHECK(s.row[s.big_row + 1][c] == ' ');
        }
        CHECK(!s.big_grouped || strlen(s.big) == 12);
        CHECK(!s.qr);
    }
    CHECK(!(s.inv_rows & 1u)); // row 0 is never inverted as a whole
    const bool long_feedback = hold.phase == UI_HOLD_LONG || hold.phase == UI_HOLD_VLONG;
    if (s.inv_rows & 2u) {
        CHECK(long_feedback);
    }
    for (int r = 1; r < 8; ++r) {
        CHECK(s.inv_cells[r] == 0);
    }
    if (s.inv_cells[0]) {
        CHECK(status && !s.qr);
        CHECK((s.inv_cells[0] & ~((1u << 11) | (1u << 14) | (0xfu << 17))) == 0);
    }
    if (u->st == UI_ST_MENU) {
        // Exactly the cursor row (plus the hold line) is inverted.
        CHECK((s.inv_rows & ~2u) == (1u << (2 + u->cursor)));
    }
    if (s.qr) {
        CHECK(u->st == UI_ST_PAGE && u->page == UI_PG_QR && hold.phase == UI_HOLD_NONE);
        CHECK(s.inv_rows == 0 && s.big_row < 0);
        for (int r = 0; r < 8; ++r) {
            for (int c = 0; c <= 10; ++c) {
                CHECK(s.row[r][c] == ' ');
            }
        }
        char ssid[64], pass[128];
        CHECK(parse_payload(s.qr_payload, ssid, pass));
        CHECK(!strcmp(ssid, u->m.ssid));
        CHECK(!strcmp(pass, u->m.pass));
        ui_fb_t fb;
        ui_raster(&s, &QC, &fb);
        CHECK(QC.ok);
        const int n = 17 + 4 * QC.version;
        CHECK(QC.x >= 0 && QC.x + n * QC.scale <= 65 && QC.y >= 0 && QC.y + n * QC.scale <= 64);
    } else if (s.big_row >= 0 && fuzz_screens % 7 == 0) {
        ui_fb_t fb;
        ui_raster(&s, &QC, &fb);
    }
    char dump[2048];
    CHECK(ui_dump(&s, dump, sizeof(dump)) > 0);
}

static void check_all_holds(const ui_t *u, uint32_t now)
{
    static const uint32_t HELD[] = {0, 650, 1200, 5000, 12000, 21000};
    for (size_t i = 0; i < sizeof(HELD) / sizeof(HELD[0]); ++i) {
        check_screen(u, i == 0 ? fx_no_hold() : fx_hold_at(HELD[i]), now);
    }
}

static const ui_btn_event_t FUZZ_EV[] = {UI_BTN_SHORT, UI_BTN_LONG, UI_BTN_TOO_SHORT, UI_BTN_CANCEL,
                                         UI_BTN_VLONG, UI_BTN_NONE /* tick + 31 s */};

typedef struct {
    ui_t u;
    uint32_t now;
} fz_node_t;

static char seen[4096][40];
static int n_seen;

// Every state the fuzz must reach (and every note variant, by msg_id).
static const char *const ALL_STATES[] = {
    "boot", "off", "page:home", "page:wifi", "page:qr", "page:usb", "page:radio", "page:node", "page:tracker",
    "menu:wifi", "menu:usb", "menu:radio", "menu:node", "edit:channel", "edit:usb_mode", "edit:frontend",
    "edit:screen", "confirm:wifi_off", "confirm:serial_once", "confirm:restart", "newpass", "restart_prompt",
    "recovery", "applying", "restarting", "note:cant_wifi_off", "note:cant_use_serial", "note:wifi_is_off",
    "note:failed", "note:links_on", "toast:wifi_off", "toast:wifi_on", "toast:channel", "toast:screen",
    "toast:change_cancelled", "toast:rescanning",
};
#define N_ALL ((int)(sizeof(ALL_STATES) / sizeof(ALL_STATES[0])))
static bool reached[N_ALL];
static bool reached_msg[UI_MSG_TOAST_RESCAN + 1];

static void mark_reached(const ui_t *u)
{
    const char *name = ui_state_name(u);
    for (int i = 0; i < N_ALL; ++i) {
        if (!strcmp(ALL_STATES[i], name)) {
            reached[i] = true;
        }
    }
    if (u->st == UI_ST_NOTE && u->msg_id <= UI_MSG_TOAST_RESCAN) {
        reached_msg[u->msg_id] = true;
    }
}

static bool new_key(const ui_t *u)
{
    mark_reached(u);
    char k[40];
    snprintf(k, sizeof(k), "%s/%u/%u/%u/%u/%u", ui_state_name(u), u->cursor, u->ccur, u->edit_val,
             u->page, u->swallow);
    for (int i = 0; i < n_seen; ++i) {
        if (!strcmp(seen[i], k)) {
            return false;
        }
    }
    if (n_seen < 4096) {
        snprintf(seen[n_seen++], sizeof(seen[0]), "%s", k);
    }
    return true;
}

static void fuzz_dfs(const fz_node_t *n, int depth)
{
    if (new_key(&n->u)) {
        check_all_holds(&n->u, n->now);
    }
    if (depth == 0 || n->u.st == UI_ST_RESTARTING) {
        return;
    }
    for (size_t i = 0; i < sizeof(FUZZ_EV) / sizeof(FUZZ_EV[0]); ++i) {
        for (int outcome = 0; outcome < 2; ++outcome) {
            fz_node_t c = *n;
            if (FUZZ_EV[i] == UI_BTN_NONE) {
                if (outcome) {
                    break;
                }
                for (int t = 0; t < 31; ++t) {
                    c.now += 1000;
                    ui_tick(&c.u, c.now);
                }
            } else {
                ui_event(&c.u, UI_BTN_DOWN, c.now);
                c.now += fx_hold_ms(FUZZ_EV[i]);
                ui_event(&c.u, FUZZ_EV[i], c.now);
            }
            if (c.u.st == UI_ST_APPLYING || c.u.st == UI_ST_RESTARTING) {
                if (new_key(&c.u)) {
                    check_all_holds(&c.u, c.now);
                }
            }
            ui_fx_t fx;
            const bool had = ui_take_fx(&c.u, &fx);
            if (!had && outcome) {
                break; // the failure branch only matters when an effect ran
            }
            if (had) {
                ui_fx_done(&c.u, outcome == 0, "ESP_ERR_INVALID_STATE", c.now + 30);
            }
            c.now += 40;
            ui_tick(&c.u, c.now);
            fuzz_dfs(&c, depth - 1);
        }
    }
}

static void test_fuzz(void)
{
    static fz_node_t root;
    int total_states = 0;
    for (int k = 0; k < N_VARIANTS; ++k) {
        ui_model_t m = variant(k);
        n_seen = 0;
        fx_rand_reset();
        ui_init(&root.u, fx_rand32, 0);
        root.now = 0;
        check_all_holds(&root.u, 0); // BOOT without a model
        ui_set_model(&root.u, &m, 0);
        check_all_holds(&root.u, 0); // BOOT with a model
        mark_reached(&root.u);
        root.now = 1000;
        ui_tick(&root.u, root.now);
        // An event line on every page.
        ui_model_t m2 = m;
        m2.client = !m.client;
        snprintf(m2.peer, sizeof(m2.peer), "%s", "255.255.255.255");
        ui_set_model(&root.u, &m2, root.now);
        check_all_holds(&root.u, root.now);
        ui_set_model(&root.u, &m, root.now);
        // Search 5 gestures deep from every page of the carousel.
        for (int p = 0; p < UI_PG_COUNT; ++p) {
            static fz_node_t start;
            start = root;
            for (int i = 0; i < UI_PG_COUNT && start.u.page != p; ++i) {
                ui_event(&start.u, UI_BTN_DOWN, start.now);
                start.now += 150;
                ui_event(&start.u, UI_BTN_SHORT, start.now);
            }
            if (start.u.st == UI_ST_PAGE && start.u.page == p) {
                fuzz_dfs(&start, 5);
            }
        }
        total_states += n_seen;
    }
    int missing = 0;
    for (int i = 0; i < N_ALL; ++i) {
        if (!reached[i]) {
            fprintf(stderr, "  FAIL fuzz never reached %s\n", ALL_STATES[i]);
            ++missing;
        }
    }
    for (int i = UI_MSG_CANT_WIFI_OFF_SERIAL; i <= UI_MSG_TOAST_RESCAN; ++i) {
        if (!reached_msg[i]) {
            fprintf(stderr, "  FAIL fuzz never reached note/toast %d\n", i);
            ++missing;
        }
    }
    failures += missing;
    printf("ok   fuzz (%d variants x every page, %d distinct states covering all %d state kinds, %d screens)\n",
           N_VARIANTS, total_states, N_ALL, fuzz_screens);
}

// The TRACKER page is read-only and all numbers: every combination of its
// states with every number at its ends, through the same checks as the fuzz
// (21 printable cells per row, no inverted cells below row 0, ...). On top of
// those: rows 3 and 5-7 are sized so that nothing in them is ever cut (no '~'),
// and only the overload row is inverted.
static void test_tracker_sweep(void)
{
    static const uint32_t U32[] = {0, 1, 99, 100, 5999, 6000, 99999, 100000, 3599999, 3600000, 999999999u, UINT32_MAX};
    static const int32_t ALT[] = {INT32_MIN, INT32_MIN + 1, -2000000000, -10000, -9999, 0, 12345, 99999,
                                  100000,    2000000000,    INT32_MAX};
    static const uint8_t U8[] = {0, 1, 2, 99, 100, 255};
    static const uint16_t U16[] = {0, 9, 99, 100, 256, UINT16_MAX};
    static const char *const SERIAL[] = {"", "X1234567", "ABCDEFGHIJKLMNO", "\x01\x7f\xff~"};
    static const char *const TYPE[] = {NULL, "", "RS41", "Horus v2", "a type name longer than the row is wide"};
#define N(a) ((int)(sizeof(a) / sizeof((a)[0])))
    ui_model_t m = fx_base();
    fx_tracker(&m);
    fx_start(&U, &m);
    fx_taps(&U, FX_TAPS_TRACKER);
    CHECK(!strcmp(ui_state_name(&U), "page:tracker"));
    const int before = fuzz_screens;
    long cut = 0, inv = 0, big_frames = 0, big_freq = 0; // the last two: the sweep did reach the large values
    int i = 0; // walks the value tables, one step per screen, each at its own pace
    for (int trk = 0; trk <= UI_TRK_REPLAY + 1; ++trk) {
        for (int up = 0; up <= UI_UP_BLOCKED + 1; ++up) {
            for (int gps = 0; gps <= UI_GPS_FIX + 1; ++gps) {
                for (int clk = 0; clk <= UI_CLK_HAND + 1; ++clk) {
                    for (int flags = 0; flags < 4; ++flags) {
                        for (int rep = 0; rep < 12; ++rep, ++i) {
                            m.trk_state = (uint8_t)trk;
                            m.up_state = (uint8_t)up;
                            m.gps_state = (uint8_t)gps;
                            m.clock_src = (uint8_t)clk;
                            m.trk_overload = flags & 1;
                            m.trk_sonde = flags & 2;
                            m.trk_freq_hz = U32[i % N(U32)];
                            m.trk_frames = U32[(i / 17) % N(U32)];
                            m.trk_age_s = U32[(i / 3) % N(U32)];
                            m.up_sent = U32[(i / 5) % N(U32)];
                            m.trk_alt_m = ALT[i % N(ALT)];
                            m.trk_n_freqs = U8[(i / 5) % N(U8)];
                            m.trk_load_pct = U8[(i / 7) % N(U8)];
                            m.gps_sats = U8[(i / 11) % N(U8)];
                            m.up_wait = U16[(i / 13) % N(U16)];
                            snprintf(m.trk_serial, sizeof(m.trk_serial), "%s", SERIAL[i % N(SERIAL)]);
                            m.trk_type = TYPE[(i / 4) % N(TYPE)];
                            ui_set_model(&U, &m, fx_now);
                            check_screen(&U, fx_no_hold(), fx_now);
                            ui_screen_t s;
                            ui_view(&U, fx_no_hold(), fx_now, &s);
                            CHECK(U.st == UI_ST_PAGE && U.page == UI_PG_TRACKER && s.big_row < 0 && !s.qr);
                            CHECK(!strncmp(s.row[0], "TRACKER    ", 11) && !strcmp(s.row[1], "tap:next hold:scr off"));
                            const bool off = trk == UI_TRK_OFF || trk > UI_TRK_REPLAY;
                            const uint8_t want_inv = !off && m.trk_overload ? 1u << 3 : 0;
                            inv += s.inv_rows != want_inv;
                            cut += strchr(s.row[3], '~') || strchr(s.row[5], '~') || strchr(s.row[6], '~') ||
                                   strchr(s.row[7], '~');
                            // A value never runs into its label: a pair keeps a space between.
                            if (!off && !m.trk_overload) {
                                cut += !strstr(s.row[3], " load");
                                big_frames += m.trk_frames >= 100000;
                            }
                            big_freq += trk == UI_TRK_DECODING && m.trk_n_freqs <= 1 && m.trk_freq_hz >= 1000000000u;
                        }
                    }
                }
            }
        }
    }
    CHECK(cut == 0);
    CHECK(inv == 0);
    CHECK(big_frames > 0 && big_freq > 0);
    check_all_holds(&U, fx_now); // and the last one under every hold phase
    printf("ok   tracker sweep (%d screens: every state of the decoder, upload, GPS and clock, numbers at "
           "their ends)\n",
           fuzz_screens - before);
#undef N
}

// ---------------------------------------------------------------- screens

static void write_screens(void)
{
    char path[512];
    uint8_t pbm[UI_FB_PBM_MAX];
    ui_fb_t fb;
    ui_screen_t s;
    for (int i = 0; i < FX_N_GOLDENS; ++i) {
        render_fb(&FX_GOLDENS[i], &fb, &s);
        const size_t n = ui_fb_to_pbm(&fb, pbm, sizeof(pbm), true);
        snprintf(path, sizeof(path), "%s/%s.pbm", g_screens, FX_GOLDENS[i].name);
        if (!write_file(path, pbm, n)) {
            fprintf(stderr, "cannot write %s\n", path);
            ++failures;
        }
        if (s.qr) {
            snprintf(path, sizeof(path), "%s/%s.payload", g_screens, FX_GOLDENS[i].name);
            write_file(path, s.qr_payload, strlen(s.qr_payload));
        }
    }
    // Not a golden: a near worst-case code (version 9 at 1x: most characters
    // escaped), so the decode check also covers the 1x path and the escaping.
    ui_model_t m = fx_base();
    memset(m.ssid, 0, sizeof(m.ssid));
    memset(m.pass, 0, sizeof(m.pass));
    for (int i = 0; i < 32; ++i) {
        static const char S[] = ";,:\\\"Fox";
        m.ssid[i] = S[i % (sizeof(S) - 1)];
    }
    for (int i = 0; i < 63; ++i) {
        static const char P[] = "\\;,:\"";
        m.pass[i] = P[i % (sizeof(P) - 1)];
    }
    fx_start(&U, &m);
    fx_taps(&U, 2);
    ui_view(&U, fx_no_hold(), fx_now, &s);
    ui_raster(&s, &QC, &fb);
    CHECK(s.qr && QC.ok && QC.scale == 1);
    snprintf(path, sizeof(path), "%s/qr_worst.pbm", g_screens);
    write_file(path, pbm, ui_fb_to_pbm(&fb, pbm, sizeof(pbm), true));
    snprintf(path, sizeof(path), "%s/qr_worst.payload", g_screens);
    write_file(path, s.qr_payload, strlen(s.qr_payload));
    printf("ok   screens: %d PBM files in %s, plus qr_worst (%zu B, version %d at 1x)\n", FX_N_GOLDENS, g_screens,
           strlen(s.qr_payload), QC.version);
}

// ---------------------------------------------------------------- uisim
//
// The interactive simulator (docs/UI.md §15.6): build/uisim (make uisim; the
// same code as test_ui_render --sim). Reads one command per line on stdin:
//   s  tap         l  hold (1.2 s)    x  too short (650 ms)
//   c  cancel (6 s)    v  recovery (12 s)    d N  press and keep it down N ms
//   t N  N ms with the button up        m FILE  load a saved /api/status
//   p  print again     q  quit          (the JSON may also hold /api/config keys)
// After each command it prints the dump, the attribute line and a #/. raster
// of the canonical frame, and writes frame.pbm (lit pixels white) in the
// current directory. Effects run at once on the simulated device.

// A small JSON reader: enough for /api/status and /api/config.
static const char *js_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        ++p;
    }
    return p;
}

// Reads a string at p (on its opening quote) into out; returns the end.
static const char *js_str(const char *p, char *out, size_t cap)
{
    size_t n = 0;
    if (*p != '"') {
        return NULL;
    }
    for (++p; *p && *p != '"'; ++p) {
        char c = *p;
        if (c == '\\') {
            ++p;
            switch (*p) {
            case 'n':
                c = '\n';
                break;
            case 't':
                c = '\t';
                break;
            case 'u':
                c = '?'; // non-ASCII never reaches the panel
                for (int i = 0; i < 4 && p[1]; ++i) {
                    ++p;
                }
                break;
            case '\0':
                return NULL;
            default:
                c = *p; // \" \\ \/
                break;
            }
        }
        if (out && n + 1 < cap) {
            out[n++] = c;
        }
    }
    if (out && cap) {
        out[n] = '\0';
    }
    return *p == '"' ? p + 1 : NULL;
}

// Skips one value; returns the end (NULL if malformed).
static const char *js_skip(const char *p)
{
    p = js_ws(p);
    if (*p == '"') {
        return js_str(p, NULL, 0);
    }
    if (*p == '{' || *p == '[') {
        const char close = *p == '{' ? '}' : ']';
        p = js_ws(p + 1);
        while (p && *p && *p != close) {
            if (close == '}') {
                p = js_str(p, NULL, 0);
                p = p ? js_ws(p) : NULL;
                if (!p || *p != ':') {
                    return NULL;
                }
                ++p;
            }
            p = js_skip(p);
            p = p ? js_ws(p) : NULL;
            if (p && *p == ',') {
                p = js_ws(p + 1);
            }
        }
        return p && *p == close ? p + 1 : NULL;
    }
    const char *start = p;
    while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\n') {
        ++p; // number, true, false, null
    }
    return p == start ? NULL : p; // no value here: malformed
}

// The value at a dotted path ("wifi.channel"), or NULL.
static const char *js_find(const char *json, const char *path)
{
    const char *p = js_ws(json);
    while (*path) {
        const char *dot = strchr(path, '.');
        const size_t klen = dot ? (size_t)(dot - path) : strlen(path);
        if (*p != '{') {
            return NULL;
        }
        p = js_ws(p + 1);
        const char *found = NULL;
        while (p && *p == '"') {
            char key[48];
            p = js_str(p, key, sizeof(key));
            p = p ? js_ws(p) : NULL;
            if (!p || *p != ':') {
                return NULL;
            }
            p = js_ws(p + 1);
            if (strlen(key) == klen && !strncmp(key, path, klen)) {
                found = p;
                break;
            }
            p = js_skip(p);
            p = p ? js_ws(p) : NULL;
            if (p && *p == ',') {
                p = js_ws(p + 1);
            }
        }
        if (!found) {
            return NULL;
        }
        p = found;
        path += klen + (dot ? 1 : 0);
    }
    return p;
}

static bool js_num(const char *json, const char *path, double *out)
{
    const char *p = js_find(json, path);
    if (!p || !(*p == '-' || (*p >= '0' && *p <= '9'))) {
        return false;
    }
    *out = strtod(p, NULL);
    return true;
}

static bool js_bool(const char *json, const char *path, bool *out)
{
    const char *p = js_find(json, path);
    if (p && !strncmp(p, "true", 4)) {
        *out = true;
        return true;
    }
    if (p && !strncmp(p, "false", 5)) {
        *out = false;
        return true;
    }
    return false;
}

static bool js_string(const char *json, const char *path, char *out, size_t cap)
{
    const char *p = js_find(json, path);
    return p && *p == '"' && js_str(p, out, cap) != NULL;
}

static bool js_null(const char *json, const char *path)
{
    const char *p = js_find(json, path);
    return p && !strncmp(p, "null", 4);
}

// Does the array at path hold the string s?
static bool js_has(const char *json, const char *path, const char *s)
{
    const char *p = js_find(json, path);
    if (!p || *p != '[') {
        return false;
    }
    p = js_ws(p + 1);
    while (p && *p == '"') {
        char v[32];
        p = js_str(p, v, sizeof(v));
        if (p && !strcmp(v, s)) {
            return true;
        }
        p = p ? js_ws(p) : NULL;
        if (p && *p == ',') {
            p = js_ws(p + 1);
        }
    }
    return false;
}

static uint8_t fe_from_name(const char *s)
{
    return !strcmp(s, "sx1276") || !strcmp(s, "sx127x")  ? FRONTEND_SX127X
           : !strcmp(s, "testgen-iq")                    ? FRONTEND_TESTGEN_IQ
           : !strcmp(s, "testgen-edges")                 ? FRONTEND_TESTGEN_EDGES
                                                         : FRONTEND_LR2021;
}

static const char *fe_label(uint8_t fe)
{
    return fe == FRONTEND_LR2021 ? "LR2021 raw IQ"
           : fe == FRONTEND_SX127X ? "SX1276 resynth"
           : fe == FRONTEND_TESTGEN_IQ ? "TEST GEN IQ"
                                       : "TEST GEN FSK";
}

static char sim_board[48], sim_profile[16], sim_mode[16], sim_kind[8];
static char sim_chip[16];

// Overlays a saved /api/status (and any /api/config keys) on the model.
// Returns the number of fields taken.
static int sim_load_json(const char *j, ui_model_t *m)
{
    int n = 0;
    double d;
    bool b;
    char s[80];
#define NUM(path, field, type)       \
    if (js_num(j, path, &d)) {       \
        m->field = (type)d;          \
        ++n;                         \
    }
#define BOOL(path, field)            \
    if (js_bool(j, path, &b)) {      \
        m->field = b;                \
        ++n;                         \
    }
    if (js_string(j, "board", sim_board, sizeof(sim_board))) {
        m->board = sim_board;
        ++n;
    }
    BOOL("frontend_ok", fe_ok);
    BOOL("native_iq", native_iq);
    BOOL("client", client);
    if (js_string(j, "peer", s, sizeof(s))) {
        snprintf(m->peer, sizeof(m->peer), "%s", s);
        ++n;
    }
    NUM("mbit_s", mbit_s, float);
    NUM("rate_hz", rate_hz, uint32_t);
    NUM("center_hz", center_hz, uint32_t);
    NUM("listen_hz", listen_hz, uint32_t);
    NUM("max_rate_hz", max_rate_hz, uint32_t);
    BOOL("rate_too_high", rate_too_high);
    NUM("fe_min_hz", fe_min_hz, uint32_t);
    NUM("fe_max_hz", fe_max_hz, uint32_t);
    BOOL("freq_out_of_range", freq_out_of_range);
    if (js_string(j, "chip", sim_chip, sizeof(sim_chip)) && sim_chip[0]) {
        m->chip = sim_chip;
        ++n;
    }
    if (js_string(j, "profile", sim_profile, sizeof(sim_profile))) {
        m->profile = sim_profile;
        ++n;
    }
    if (js_string(j, "mode", sim_mode, sizeof(sim_mode))) {
        m->mode = sim_mode;
        ++n;
    }
    NUM("rssi_dbm", level, float);
    NUM("floor_dbm", floor, float);
    NUM("snr_db", snr_db, float);
    NUM("afc_hz", afc_hz, int32_t);
    NUM("duty", duty, float);
    NUM("edges_per_s", edges_per_s, uint32_t);
    NUM("edge_overflows", edge_overflows, uint32_t);
    NUM("blocks_dropped", blocks_dropped, uint32_t);
    NUM("cpu_load", cpu_load, float);
    NUM("iq_in_rate", in_rate, double);
    NUM("uptime_s", uptime_s, uint32_t);
    NUM("heap", heap_free, uint32_t);
    NUM("stations", stations, uint8_t);
    if (js_string(j, "ssid", s, sizeof(s))) {
        snprintf(m->ssid, sizeof(m->ssid), "%s", s);
        ++n;
    }
    if (js_num(j, "reset_reason", &d)) { // esp_reset_reason_t
        static const char *const R[] = {"other", "power", "other", "sw", "panic", "wdt",
                                        "wdt",   "wdt",   "deep",  "brown"};
        const int r = (int)d;
        m->reset = r >= 0 && r < 10 ? R[r] : "other";
        ++n;
    }
    NUM("lr2021.losses", fifo_losses, uint32_t);
    NUM("lr2021.errors", fifo_errors, uint32_t);
    NUM("lr2021.gain_step", gain_step, uint8_t);
    if (js_string(j, "usb.mode", sim_kind, sizeof(sim_kind)) && strcmp(sim_kind, "off")) {
        m->usb_kind = sim_kind;
        ++n;
    }
    BOOL("usb.mounted", usb_host);
    BOOL("usb.suspended", usb_suspended);
    NUM("usb.rx", usb_rx, uint32_t);
    NUM("usb.tx", usb_tx, uint32_t);
    NUM("usb.tx_retries", usb_tx_retries, uint32_t);
    NUM("usb.tx_drops", usb_tx_drops, uint32_t);
    BOOL("usb.net_running", usb_net_running);
    BOOL("usb.serial_once", usb_serial_once);
    BOOL("usb.failed", usb_failed);
    if (js_find(j, "usb.net_running")) {
        // The boot's USB mode: serial only when the port is a console by setting.
        m->boot_usb_mode = (m->usb_net_running || m->usb_failed || m->usb_serial_once) ? USB_MODE_NETWORK
                                                                                       : USB_MODE_SERIAL;
        m->usb_mode = m->boot_usb_mode;
    }
    BOOL("wifi.enabled", ap_enabled);
    BOOL("wifi.up", ap_up);
    BOOL("wifi.forced", ap_forced);
    NUM("wifi.channel", ap_channel, uint8_t);
    NUM("wifi.stations", stations, uint8_t);
    if (js_bool(j, "wifi.default_pass", &b)) {
        // /api/status does not carry the password itself.
        snprintf(m->pass, sizeof(m->pass), "%s", b ? ui_p_s(m->default_pass) : FX_GEN_PASS);
        ++n;
    }
    if (js_string(j, "client_link", s, sizeof(s))) {
        m->client_link = !strcmp(s, "usb") ? UI_LINK_USB : UI_LINK_WIFI;
        ++n;
    } else if (js_null(j, "client_link")) {
        m->client_link = UI_LINK_NONE;
        ++n;
    }
    if (js_null(j, "battery")) {
        m->bat_mv = -1;
        ++n;
    }
    NUM("battery.mv", bat_mv, int);
    BOOL("battery.calibrated", bat_cal);
    BOOL("battery.charging", bat_charging);
    // The front end: a name in /api/status (the one running), a number in
    // /api/config (the saved one).
    if (js_string(j, "frontend", s, sizeof(s))) {
        m->boot_frontend = m->frontend = fe_from_name(s);
        ++n;
    }
    // /api/config
    if (js_string(j, "ap_pass", s, sizeof(s))) {
        snprintf(m->pass, sizeof(m->pass), "%s", s);
        ++n;
    }
    NUM("ap_enabled", ap_enabled, uint8_t);
    NUM("ap_channel", ap_channel, uint8_t);
    NUM("screen_off", screen_off, uint8_t);
    NUM("listen_mode", listen_mode, uint8_t);
    NUM("usb_mode", usb_mode, uint8_t);
    NUM("frontend", frontend, uint8_t);
    NUM("boot.usb_mode", boot_usb_mode, uint8_t);
    NUM("boot.frontend", boot_frontend, uint8_t);
    BOOL("caps.usb_otg", has_usb_otg);
    BOOL("caps.battery", has_battery);
#undef NUM
#undef BOOL
    // The board's choices and labels follow the front end.
    const bool sx = m->boot_frontend == FRONTEND_SX127X || m->frontend == FRONTEND_SX127X;
    const uint8_t lr_list[3] = {FRONTEND_LR2021, FRONTEND_TESTGEN_IQ, FRONTEND_TESTGEN_EDGES};
    const uint8_t sx_list[3] = {FRONTEND_SX127X, FRONTEND_TESTGEN_EDGES, FRONTEND_TESTGEN_IQ};
    memcpy(m->fe_choices, sx ? sx_list : lr_list, 3);
    m->n_fe = 3;
    m->chip = sx ? "SX1276" : "LR2021";
    m->fe_label = fe_label(m->boot_frontend);
    m->testgen = m->boot_frontend == FRONTEND_TESTGEN_IQ || m->boot_frontend == FRONTEND_TESTGEN_EDGES;
    // pending_restart (status): the saved value differs from the running one.
    if (js_has(j, "pending_restart", "usb_mode") && m->usb_mode == m->boot_usb_mode) {
        m->usb_mode = m->boot_usb_mode ^ 1u;
    }
    if (js_has(j, "pending_restart", "frontend") && m->frontend == m->boot_frontend) {
        m->frontend = m->fe_choices[m->fe_choices[0] == m->boot_frontend ? 1 : 0];
    }
    if (m->listen_mode == LISTEN_FOLLOW && m->mode && !strcmp(m->mode, "scan")) {
        m->listen_mode = LISTEN_SCAN;
    }
    return n;
}

static const char SIM_STATUS_SAMPLE[] =
    "{\"frontend\":\"testgen-iq\",\"frontend_desc\":\"synthetic IQ\",\"frontend_ok\":true,\"native_iq\":true,"
    "\"board\":\"Meshnology W12\",\"client\":true,\"peer\":\"192.168.4.100\",\"mbit_s\":3.210,\"rate_hz\":1024000,"
    "\"center_hz\":404500000,\"listen_hz\":404500000,\"profile\":\"RS41\",\"mode\":\"scan\",\"scan_state\":\"\","
    "\"rssi_dbm\":-55.5,\"floor_dbm\":-101.0,\"snr_db\":7.5,\"afc_hz\":-300,\"duty\":0.5000,\"edges_per_s\":0,"
    "\"edge_overflows\":0,\"blocks_dropped\":7,\"cpu_load\":0.250,\"iq_in_rate\":1024010.0,\"uptime_s\":3725,"
    "\"reset_reason\":1,\"heap\":150000,\"ssid\":\"My \\\"Fox\\\"\",\"stations\":2,"
    "\"lr2021\":{\"sessions\":1,\"losses\":4,\"errors\":1,\"ring_drops\":0,\"peak_fifo\":3,\"gain_step\":0,"
    "\"last_err\":0},\"usb\":{\"mode\":\"ecm\",\"mounted\":false,\"suspended\":false,\"ip\":\"192.168.7.1\",\"rx\":5,"
    "\"tx\":6,\"tx_retries\":0,\"tx_drops\":2,\"net_running\":true,\"serial_once\":false,\"failed\":false},"
    "\"wifi\":{\"enabled\":true,\"up\":true,\"forced\":false,\"channel\":11,\"stations\":2,\"default_pass\":false},"
    "\"client_link\":\"wifi\",\"battery\":{\"mv\":4012,\"pct\":82,\"charging\":false,\"calibrated\":false},"
    "\"pending_restart\":[\"usb_mode\"],\"ui\":{\"present\":true,\"panel\":\"ok\",\"screen_on\":true,"
    "\"state\":\"page:home\"}}";

static void test_sim_loader(void)
{
    ui_model_t m = fx_base();
    CHECK(sim_load_json(SIM_STATUS_SAMPLE, &m) > 40);
    CHECK(!strcmp(m.board, "Meshnology W12") && m.fe_ok && m.native_iq && m.client);
    CHECK(!strcmp(m.peer, "192.168.4.100") && m.client_link == UI_LINK_WIFI && m.mbit_s > 3.2f);
    CHECK(m.rate_hz == 1024000 && m.center_hz == 404500000u && !strcmp(m.profile, "RS41"));
    CHECK(m.listen_mode == LISTEN_SCAN && m.level < -55.0f && m.fifo_losses == 4 && m.fifo_errors == 1);
    CHECK(m.gain_step == 0 && m.blocks_dropped == 7 && m.uptime_s == 3725 && !strcmp(m.reset, "power"));
    CHECK(!strcmp(m.ssid, "My \"Fox\"") && m.stations == 2 && m.ap_channel == 11 && m.ap_enabled && m.ap_up);
    CHECK(!strcmp(m.usb_kind, "ecm") && !m.usb_host && m.usb_net_running && m.usb_tx_drops == 2);
    CHECK(m.boot_usb_mode == USB_MODE_NETWORK && m.usb_mode == USB_MODE_SERIAL); // pending
    CHECK(m.boot_frontend == FRONTEND_TESTGEN_IQ && m.frontend == FRONTEND_TESTGEN_IQ && m.testgen);
    CHECK(m.bat_mv == 4012 && !m.bat_cal && !strcmp(m.pass, FX_GEN_PASS));
    // /api/config keys and a null battery.
    CHECK(sim_load_json("{\"ap_pass\":\"hunter22x\",\"screen_off\":0,\"frontend\":3,\"battery\":null,"
                        "\"boot\":{\"frontend\":2,\"usb_mode\":0},\"caps\":{\"usb_otg\":false}}",
                        &m) == 7);
    CHECK(!strcmp(m.pass, "hunter22x") && m.screen_off == 0 && m.frontend == FRONTEND_LR2021 &&
          m.boot_frontend == FRONTEND_TESTGEN_IQ && m.bat_mv == -1 && !m.has_usb_otg);
    // Malformed input takes nothing and does not crash.
    CHECK(sim_load_json("{\"board\":\"x", &m) == 0 && sim_load_json("", &m) == 0 &&
          sim_load_json("[1,2]", &m) == 0);
    // The loaded model renders.
    ui_model_t s = fx_base();
    sim_load_json(SIM_STATUS_SAMPLE, &s);
    fx_start(&U, &s);
    ui_screen_t scr;
    ui_view(&U, fx_no_hold(), fx_now, &scr);
    CHECK(!strcmp(scr.row[2], "TEST SIGNAL          ") && !strcmp(scr.row[4], "to 192.168.4.100 WiFi"));
    CHECK(scr.row[0][14] == 'R' && scr.row[0][12] == 'u');
    printf("ok   uisim status loader\n");
}

typedef struct {
    ui_btn_t b;
    ui_model_t dev;
    uint32_t now, next_model;
    bool down; // 'd': the button stays down until the next command
    bool raster;
} sim_t;

static sim_t SIM;

static void sim_reboot(sim_t *sm)
{
    ui_model_t *d = &sm->dev;
    d->boot_usb_mode = d->usb_mode;
    d->boot_frontend = d->frontend;
    d->fe_label = fe_label(d->boot_frontend);
    d->testgen = d->boot_frontend == FRONTEND_TESTGEN_IQ || d->boot_frontend == FRONTEND_TESTGEN_EDGES;
    d->usb_failed = false;
    d->usb_net_running = d->has_usb_otg && !d->usb_serial_once && d->usb_mode == USB_MODE_NETWORK;
    d->usb_host = d->usb_net_running;
    d->ap_forced = !d->usb_net_running;
    d->ap_up = d->ap_enabled || d->ap_forced;
    d->client = false;
    ui_init(&U, fx_rand32, sm->now);
    ui_set_identity(&U, d->board, d->fw);
    sm->next_model = sm->now + 1500; // the status getters come up later
}

// The firmware side of an effect, on the simulated device.
static void sim_fx(sim_t *sm)
{
    ui_fx_t fx;
    if (!ui_take_fx(&U, &fx)) {
        return;
    }
    static const char *const K[] = {"none",     "set_ap",   "set_channel", "set_pass",    "set_screen", "set_usb_mode",
                                    "set_frontend", "rescan", "restart",   "serial_once", "recover_links"};
    printf("effect: %s arg %ld%s%s\n", fx.kind <= UI_FX_RECOVER_LINKS ? K[fx.kind] : "?", (long)fx.arg,
           fx.pass[0] ? " pass " : "", fx.pass);
    ui_model_t *d = &sm->dev;
    node_settings_t before, next;
    memset(&before, 0, sizeof(before));
    before.ap_enabled = d->ap_enabled;
    before.usb_mode = d->usb_mode;
    next = before;
    if (fx.kind == UI_FX_SET_AP) {
        next.ap_enabled = (uint8_t)fx.arg;
    } else if (fx.kind == UI_FX_SET_USB_MODE) {
        next.usb_mode = (uint8_t)fx.arg;
    }
    bool ok = settings_links_ok(&next, &before, d->has_usb_otg, d->usb_net_running);
    if (ok) {
        switch (fx.kind) {
        case UI_FX_SET_AP:
            d->ap_enabled = (uint8_t)fx.arg;
            d->ap_up = d->ap_enabled || d->ap_forced;
            d->stations = d->ap_up ? d->stations : 0;
            break;
        case UI_FX_SET_CHANNEL:
            d->ap_channel = (uint8_t)fx.arg;
            break;
        case UI_FX_SET_PASS:
            snprintf(d->pass, sizeof(d->pass), "%s", fx.pass);
            break;
        case UI_FX_SET_SCREEN:
            d->screen_off = (uint8_t)fx.arg;
            break;
        case UI_FX_SET_USB_MODE:
            d->usb_mode = (uint8_t)fx.arg;
            break;
        case UI_FX_SET_FRONTEND:
            d->frontend = (uint8_t)fx.arg;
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
    }
    sm->now += 30;
    ui_fx_done(&U, ok, ok ? NULL : "ESP_ERR_INVALID_STATE", sm->now);
    if (ok && (fx.kind == UI_FX_RESTART || fx.kind == UI_FX_SERIAL_ONCE)) {
        printf("(restarting%s)\n", fx.kind == UI_FX_SERIAL_ONCE ? " to serial for one boot" : "");
        sm->dev.usb_serial_once = fx.kind == UI_FX_SERIAL_ONCE;
        sim_reboot(sm);
        ui_btn_init(&sm->b, sm->down, sm->now);
    } else if (sm->down) {
        ui_btn_disarm(&sm->b); // a press that spans an effect counts for nothing
    }
}

// ms of 10 ms samples with the button at level down (the firmware loop).
static void sim_run(sim_t *sm, uint32_t ms, bool down)
{
    sm->down = down;
    for (uint32_t end = sm->now + ms; (int32_t)(sm->now - end) < 0; sm->now += UI_BTN_SAMPLE_MS) {
        const ui_btn_event_t ev = ui_btn_feed(&sm->b, down, sm->now);
        if (ev != UI_BTN_NONE) {
            ui_event(&U, ev, sm->now);
            sim_fx(sm);
        }
        if ((int32_t)(sm->now - sm->next_model) >= 0) {
            ui_set_model(&U, &sm->dev, sm->now);
            sm->next_model = sm->now + 500;
        }
        ui_tick(&U, sm->now);
        sim_fx(sm);
    }
}

static void sim_print(const sim_t *sm)
{
    ui_screen_t s;
    ui_view(&U, ui_btn_hold(&sm->b, sm->now), sm->now, &s);
    char dump[2048];
    ui_dump(&s, dump, sizeof(dump));
    printf("t=%lu.%03lu s  %s%s\n%s", (unsigned long)(sm->now / 1000), (unsigned long)(sm->now % 1000),
           ui_state_name(&U), sm->down ? "  (button down)" : "", dump);
    ui_fb_t fb;
    ui_raster(&s, &QC, &fb);
    if (sm->raster) {
        char line[129];
        for (int y = 0; y < 64; ++y) {
            for (int x = 0; x < 128; ++x) {
                line[x] = ui_fb_get(&fb, x, y) ? '#' : '.';
            }
            line[128] = '\0';
            puts(line);
        }
    }
    uint8_t pbm[UI_FB_PBM_MAX];
    if (!write_file("frame.pbm", pbm, ui_fb_to_pbm(&fb, pbm, sizeof(pbm), true))) {
        fprintf(stderr, "cannot write frame.pbm\n");
    }
    fflush(stdout);
}

static int uisim(bool raster)
{
    sim_t *sm = &SIM;
    memset(sm, 0, sizeof(*sm));
    sm->raster = raster;
    sm->dev = fx_base();
    fx_rand_reset();
    ui_init(&U, fx_rand32, 0);
    ui_set_identity(&U, sm->dev.board, sm->dev.fw);
    ui_btn_init(&sm->b, false, 0);
    sm->next_model = 500;
    sim_print(sm);
    sim_run(sm, 1000, false);
    sim_print(sm);
    char cmd[512];
    while (fgets(cmd, sizeof(cmd), stdin)) {
        char *arg = cmd + 1;
        while (*arg == ' ' || *arg == '\t') {
            ++arg;
        }
        arg[strcspn(arg, "\r\n")] = '\0';
        const unsigned long n = strtoul(arg, NULL, 10);
        if (sm->down && cmd[0] != 'p' && cmd[0] != 'q') {
            sim_run(sm, 100, false); // let go of a 'd' press first
        }
        static const struct {
            char key;
            uint32_t ms;
        } G[] = {{'s', 150}, {'x', 650}, {'l', 1200}, {'c', 6000}, {'v', 12000}};
        bool gesture = false;
        for (size_t i = 0; i < sizeof(G) / sizeof(G[0]); ++i) {
            if (cmd[0] == G[i].key) {
                sim_run(sm, G[i].ms, true);
                sim_run(sm, 100, false);
                gesture = true;
            }
        }
        if (gesture) {
            // done
        } else if (cmd[0] == 'd' && n > 0) {
            sim_run(sm, (uint32_t)n, true);
        } else if (cmd[0] == 't' && n > 0) {
            sim_run(sm, (uint32_t)n, false);
        } else if (cmd[0] == 'm' && arg[0]) {
            static char json[32768];
            const size_t len = read_file(arg, json, sizeof(json));
            if (len == (size_t)-1) {
                printf("cannot read %s\n", arg);
                continue;
            }
            const int k = sim_load_json(json, &sm->dev);
            printf("loaded %d fields from %s\n", k, arg);
            ui_set_model(&U, &sm->dev, sm->now);
        } else if (cmd[0] == 'q') {
            break;
        } else if (cmd[0] != 'p') {
            printf("keys: s tap, l hold, x too short, c cancel, v recovery, d N press N ms, t N wait N ms,\n"
                   "      m FILE load /api/status, p print, q quit\n");
            continue;
        }
        sim_print(sm);
    }
    return 0;
}

int main(int argc, char **argv)
{
#ifdef UI_UISIM
    bool sim = true; // build/uisim
#else
    bool sim = false;
#endif
    bool raster = true;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--update")) {
            g_update = true;
        } else if (!strcmp(argv[i], "--golden") && i + 1 < argc) {
            g_dir = argv[++i];
        } else if (!strcmp(argv[i], "--screens") && i + 1 < argc) {
            g_screens = argv[++i];
        } else if (!strcmp(argv[i], "--sim")) {
            sim = true;
        } else if (!strcmp(argv[i], "--no-raster")) {
            raster = false;
        } else {
            fprintf(stderr, "usage: %s [--update] [--golden DIR] [--screens DIR] [--sim [--no-raster]]\n", argv[0]);
            return 2;
        }
    }
    if (sim) {
        return uisim(raster);
    }
    if (g_screens) {
        write_screens();
        return failures ? 1 : 0;
    }
    test_text_goldens();
    test_raster_goldens();
    test_qr();
    test_fuzz();
    test_tracker_sweep();
    test_sim_loader();
    if (failures) {
        printf("FAILED (%d)\n", failures);
        return 1;
    }
    printf("PASSED (0 failures)%s\n", g_update ? " - goldens rewritten" : "");
    return 0;
}
