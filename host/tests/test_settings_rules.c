// SPDX-License-Identifier: MIT OR Apache-2.0
// Settings rules (docs/UI.md §11, §15.2): the link rule, ranges, the v6 -> v7
// migration and the pending-restart mask. Including settings_types.h also
// compiles its static asserts on the host.
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "settings_rules.h"
#include "settings_types.h"

static int failures;
#define CHECK(c)                                                           \
    do {                                                                   \
        if (!(c)) {                                                        \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++failures;                                                    \
        }                                                                  \
    } while (0)

// The real v6 layout: v7 minus ap_enabled/screen_off, which were padding.
typedef struct {
    uint32_t version;
    uint8_t frontend, listen_mode, profile, afc, invert, noise, iq_shift, ap_channel, lr_gain_step, usb_mode;
    // 2 bytes of padding (offsets 14-15)
    uint32_t fixed_hz;
    int32_t follow_offset_hz;
    int32_t ppm_trim;
    char ap_ssid[33];
    char ap_pass[65];
} v6_settings_t;
_Static_assert(sizeof(v6_settings_t) == 128, "v6 blob");
_Static_assert(offsetof(v6_settings_t, usb_mode) == 13, "v6 usb_mode");
_Static_assert(offsetof(v6_settings_t, fixed_hz) == 16, "v6 fixed_hz");
_Static_assert(offsetof(v6_settings_t, ap_pass) == 61, "v6 ap_pass");

static node_settings_t good(void)
{
    node_settings_t s;
    memset(&s, 0, sizeof(s));
    s.version = SETTINGS_VERSION;
    s.frontend = FRONTEND_LR2021;
    s.ap_channel = 6;
    s.usb_mode = USB_MODE_NETWORK;
    s.ap_enabled = 1;
    s.screen_off = 6;
    strcpy(s.ap_pass, "sondefox");
    return s;
}

static void test_links_ok(void)
{
    int n = 0, allowed = 0;
    for (int k = 0; k < 32; ++k) {
        const bool next_ap = k & 1, next_net = k & 2, before_ap = k & 4, otg = k & 8, usb_now = k & 16;
        node_settings_t next = good(), before = good();
        next.ap_enabled = next_ap;
        next.usb_mode = next_net ? USB_MODE_NETWORK : USB_MODE_SERIAL;
        before.ap_enabled = before_ap;
        // Written out independently of the implementation:
        const bool link_next_boot = next_ap || (otg && next_net);
        const bool link_now = next_ap || !before_ap || usb_now;
        const bool want = link_next_boot && link_now;
        const bool got = settings_links_ok(&next, &before, otg, usb_now);
        if (got != want) {
            fprintf(stderr, "  FAIL links_ok case %d: got %d want %d\n", k, got, want);
            ++failures;
        }
        CHECK(settings_validate(&next, &before, otg, usb_now) == (want ? SETTINGS_OK : SETTINGS_NO_LINK));
        allowed += want;
        ++n;
    }
    CHECK(n == 32);
    // Spot checks with the meaning spelled out.
    node_settings_t on = good(), off = good();
    off.ap_enabled = 0;
    CHECK(settings_links_ok(&off, &on, true, true));   // USB network runs and stays
    CHECK(!settings_links_ok(&off, &on, true, false)); // serial-once / failed boot: no link now
    CHECK(!settings_links_ok(&off, &on, false, true)); // no OTG: never Wi-Fi off
    off.usb_mode = USB_MODE_SERIAL;
    CHECK(!settings_links_ok(&off, &on, true, true));  // saved serial: no link after boot
    node_settings_t ser = good();
    ser.usb_mode = USB_MODE_SERIAL;
    CHECK(settings_links_ok(&ser, &on, true, true));   // AP keeps the link
    printf("ok   links_ok (32 combinations, %d allowed)\n", allowed);
}

static void test_validate(void)
{
    const node_settings_t b = good();
    node_settings_t s = good();
    CHECK(settings_validate(&s, &b, true, true) == SETTINGS_OK);
    s.ap_enabled = 2;
    CHECK(settings_validate(&s, &b, true, true) == SETTINGS_BAD_RANGE);
    // 1-11 only: the IDF's default country ("01") refuses 12 and 13.
    for (int ch = 0; ch <= 255; ++ch) {
        s = good();
        s.ap_channel = (uint8_t)ch;
        CHECK(settings_validate(&s, &b, true, true) == ((ch >= 1 && ch <= 11) ? SETTINGS_OK : SETTINGS_BAD_RANGE));
    }
    for (int len = 0; len <= 64; ++len) {
        s = good();
        memset(s.ap_pass, 0, sizeof(s.ap_pass));
        memset(s.ap_pass, 'x', (size_t)len);
        const bool ok = len == 0 || (len >= 8 && len <= 63);
        CHECK(settings_validate(&s, &b, true, true) == (ok ? SETTINGS_OK : SETTINGS_BAD_RANGE));
    }
    s = good();
    memset(s.ap_pass, 'x', sizeof(s.ap_pass)); // not terminated
    CHECK(settings_validate(&s, &b, true, true) == SETTINGS_BAD_RANGE);
    // SSID: empty (prefix + MAC) to 32 characters, terminated in the field.
    for (int len = 0; len <= 33; ++len) {
        s = good();
        memset(s.ap_ssid, 0, sizeof(s.ap_ssid));
        memset(s.ap_ssid, 'S', (size_t)len);
        CHECK(settings_validate(&s, &b, true, true) == (len <= 32 ? SETTINGS_OK : SETTINGS_BAD_RANGE));
    }
    // Both strings: printable ASCII (0x20-0x7E) only, at any position; a byte
    // after the terminator does not count.
    int printable = 0;
    for (int c = 1; c <= 255; ++c) {
        const bool ok = c >= 0x20 && c <= 0x7e;
        printable += ok;
        for (int pos = 0; pos < 3; ++pos) {
            static const int SSID_AT[3] = {0, 5, 31}, PASS_AT[3] = {0, 4, 62};
            s = good();
            snprintf(s.ap_ssid, sizeof(s.ap_ssid), "%s", "My-Fox-Node-with-a-32-char-name!");
            CHECK(strlen(s.ap_ssid) == 32);
            s.ap_ssid[SSID_AT[pos]] = (char)c;
            CHECK(settings_validate(&s, &b, true, true) == (ok ? SETTINGS_OK : SETTINGS_BAD_RANGE));
            s = good();
            memset(s.ap_pass, 0, sizeof(s.ap_pass));
            memset(s.ap_pass, 'p', 63);
            s.ap_pass[PASS_AT[pos]] = (char)c;
            CHECK(settings_validate(&s, &b, true, true) == (ok ? SETTINGS_OK : SETTINGS_BAD_RANGE));
        }
    }
    CHECK(printable == 95);
    s = good();
    strcpy(s.ap_ssid, " ~\\\"';:,<>");      // printable punctuation is fine
    strcpy(s.ap_pass, "  spaces ~ ok \\ \";"); // and so are spaces in a passphrase
    CHECK(settings_validate(&s, &b, true, true) == SETTINGS_OK);
    strcpy(s.ap_pass, "sondef\xc3\xb6x"); // UTF-8 (o umlaut): not ASCII
    CHECK(settings_validate(&s, &b, true, true) == SETTINGS_BAD_RANGE);
    s = good();
    strcpy(s.ap_ssid, "Fox\tNode"); // a control character
    CHECK(settings_validate(&s, &b, true, true) == SETTINGS_BAD_RANGE);
    s = good();
    s.ap_ssid[0] = '\0';
    s.ap_ssid[1] = '\x01'; // past the terminator: not part of the name
    s.ap_pass[9] = '\x7f';
    CHECK(settings_validate(&s, &b, true, true) == SETTINGS_OK);
    for (int fe = 0; fe <= 5; ++fe) {
        s = good();
        s.frontend = (uint8_t)fe;
        CHECK(settings_validate(&s, &b, true, true) == (fe <= 3 ? SETTINGS_OK : SETTINGS_BAD_RANGE));
    }
    for (int um = 0; um <= 3; ++um) {
        s = good();
        s.usb_mode = (uint8_t)um;
        CHECK(settings_validate(&s, &b, true, true) == (um <= 1 ? SETTINGS_OK : SETTINGS_BAD_RANGE));
    }
    for (int so = 0; so <= 255; ++so) {
        s = good();
        s.screen_off = (uint8_t)so;
        CHECK(settings_validate(&s, &b, true, true) == SETTINGS_OK);
    }
    // A range error wins over the link rule.
    s = good();
    s.ap_enabled = 0;
    s.usb_mode = USB_MODE_SERIAL;
    s.ap_channel = 0;
    CHECK(settings_validate(&s, &b, true, true) == SETTINGS_BAD_RANGE);
    s.ap_channel = 6;
    CHECK(settings_validate(&s, &b, true, true) == SETTINGS_NO_LINK);
    s.ap_channel = 6;
    s.ap_pass[0] = '\n';
    CHECK(settings_validate(&s, &b, true, true) == SETTINGS_BAD_RANGE);
    printf("ok   validate (channels 1-11 of 0-255; SSID/password lengths; printable ASCII x 255 bytes x 3 places)\n");
}

static v6_settings_t v6_blob(void)
{
    v6_settings_t v;
    memset(&v, 0, sizeof(v));
    v.version = 6;
    v.frontend = FRONTEND_TESTGEN_IQ;
    v.listen_mode = LISTEN_SCAN;
    v.profile = 3;
    v.afc = 1;
    v.invert = 1;
    v.noise = 6;
    v.iq_shift = 255;
    v.ap_channel = 11;
    v.lr_gain_step = 12;
    v.usb_mode = USB_MODE_SERIAL;
    v.fixed_hz = 403000000u;
    v.follow_offset_hz = -12345;
    v.ppm_trim = -7;
    strcpy(v.ap_ssid, "My-Fox-Node");
    strcpy(v.ap_pass, "correct-horse-battery-staple-41");
    return v;
}

static void test_migrate(void)
{
    static const uint8_t PAD[2] = {0x00, 0xA5};
    for (int p = 0; p < 2; ++p) {
        const v6_settings_t v = v6_blob();
        uint8_t raw[128];
        memcpy(raw, &v, sizeof(raw));
        raw[14] = raw[15] = PAD[p];
        node_settings_t s;
        memcpy(&s, raw, sizeof(s));
        CHECK(settings_migrate(&s, sizeof(raw), 6));
        CHECK(s.version == 7 && s.ap_enabled == 1 && s.screen_off == 6);
        CHECK(s.frontend == v.frontend && s.listen_mode == v.listen_mode && s.profile == v.profile);
        CHECK(s.afc == v.afc && s.invert == v.invert && s.noise == v.noise && s.iq_shift == v.iq_shift);
        CHECK(s.ap_channel == v.ap_channel && s.lr_gain_step == v.lr_gain_step && s.usb_mode == v.usb_mode);
        CHECK(s.fixed_hz == v.fixed_hz && s.follow_offset_hz == v.follow_offset_hz && s.ppm_trim == v.ppm_trim);
        CHECK(!memcmp(s.ap_ssid, v.ap_ssid, sizeof(v.ap_ssid)) && !memcmp(s.ap_pass, v.ap_pass, sizeof(v.ap_pass)));
        // Every byte outside 0-3 (version) and 14-15 is unchanged.
        uint8_t after[128];
        memcpy(after, &s, sizeof(after));
        CHECK(!memcmp(after + 4, raw + 4, 10) && !memcmp(after + 16, raw + 16, 112));
    }
    // v6 with a channel the AP cannot use: 12-13 (an older firmware allowed
    // them), 0 or 14 become default_channel; 1-11 stay.
    for (int ch = 0; ch <= 255; ++ch) {
        v6_settings_t v = v6_blob();
        v.ap_channel = (uint8_t)ch;
        node_settings_t s;
        memcpy(&s, &v, sizeof(s));
        CHECK(settings_migrate(&s, sizeof(s), 6) && s.version == 7);
        CHECK(s.ap_channel == ((ch >= 1 && ch <= 11) ? ch : 6));
        CHECK(s.usb_mode == v.usb_mode && s.ap_enabled == 1 && !strcmp(s.ap_pass, v.ap_pass));
    }
    // v7: ap_enabled clamped to 0/1, the channel to 1-11.
    node_settings_t s = good();
    s.ap_enabled = 7;
    CHECK(settings_migrate(&s, 128, 6) && s.ap_enabled == 1 && s.version == 7);
    s = good();
    s.ap_enabled = 0;
    CHECK(settings_migrate(&s, 128, 6) && s.ap_enabled == 0);
    s = good();
    s.ap_channel = 0;
    CHECK(settings_migrate(&s, 128, 1) && s.ap_channel == 1);
    s = good();
    s.ap_channel = 14;
    CHECK(settings_migrate(&s, 128, 6) && s.ap_channel == 6);
    for (int ch = 0; ch <= 255; ++ch) {
        s = good();
        s.ap_channel = (uint8_t)ch;
        s.screen_off = 0;
        CHECK(settings_migrate(&s, 128, 1) && s.screen_off == 0 && s.ap_enabled == 1);
        CHECK(s.ap_channel == ((ch >= 1 && ch <= 11) ? ch : 1));
    }
    s = good();
    s.ap_channel = 13;
    CHECK(settings_migrate(&s, 128, 6) && s.ap_channel == 6);
    s.ap_channel = 12;
    CHECK(settings_migrate(&s, 128, 11) && s.ap_channel == 11);
    s.ap_channel = 11;
    CHECK(settings_migrate(&s, 128, 1) && s.ap_channel == 11);
    // Whatever it returns, a migrated blob with the default ranges validates.
    for (int ch = 0; ch <= 255; ++ch) {
        s = good();
        s.version = (ch & 1) ? 6u : 7u;
        s.ap_channel = (uint8_t)ch;
        const node_settings_t b = good();
        CHECK(settings_migrate(&s, 128, 6) && settings_validate(&s, &b, true, true) == SETTINGS_OK);
    }
    // Wrong length or version: false (use defaults).
    s = good();
    CHECK(!settings_migrate(&s, 127, 6));
    CHECK(!settings_migrate(&s, 129, 6));
    s.version = 5;
    CHECK(!settings_migrate(&s, 128, 6));
    s.version = 8;
    CHECK(!settings_migrate(&s, 128, 6));
    s.version = 0;
    CHECK(!settings_migrate(&s, 128, 6));
    CHECK(!settings_migrate(NULL, 128, 6));
    printf("ok   migrate (v6 with padding 0x00 and 0xA5, v6/v7 channel 0-255 -> 1-11, v7 clamps, bad length/version)\n");
}

static void test_pending(void)
{
    const node_settings_t boot = good();
    node_settings_t cur = good();
    CHECK(settings_pending_mask(&cur, &boot) == 0);
    cur.usb_mode = USB_MODE_SERIAL;
    CHECK(settings_pending_mask(&cur, &boot) == SETTINGS_PENDING_USB_MODE);
    cur.frontend = FRONTEND_TESTGEN_IQ;
    CHECK(settings_pending_mask(&cur, &boot) == (SETTINGS_PENDING_USB_MODE | SETTINGS_PENDING_FRONTEND));
    cur.usb_mode = boot.usb_mode;
    CHECK(settings_pending_mask(&cur, &boot) == SETTINGS_PENDING_FRONTEND);
    // Live settings never count.
    cur = good();
    cur.ap_enabled = 0;
    cur.ap_channel = 11;
    cur.screen_off = 0;
    strcpy(cur.ap_pass, "k7mqx3vd9tfa");
    CHECK(settings_pending_mask(&cur, &boot) == 0);
    printf("ok   pending_mask\n");
}

int main(void)
{
    CHECK(sizeof(node_settings_t) == 128 && offsetof(node_settings_t, ap_enabled) == 14 &&
          offsetof(node_settings_t, screen_off) == 15);
    test_links_ok();
    test_validate();
    test_migrate();
    test_pending();
    if (failures) {
        printf("FAILED (%d)\n", failures);
        return 1;
    }
    printf("PASSED (0 failures)\n");
    return 0;
}
