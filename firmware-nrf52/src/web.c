// SPDX-License-Identifier: Apache-2.0
//
// Small HTTP/1.0-style server on lwIP's raw API: one request per connection,
// then close. The subset of the ESP32 http_ui.c API this board needs:
//   GET  /               status and settings page
//   GET  /api/status     JSON
//   GET  /api/config     JSON
//   POST /api/config     form fields: frontend, lr_gain_step, iq_shift, ppm_trim,
//                        gps (0 = GPS module fully off, the default; 1 = on)
//   GET  /api/log        the last 8 KB of log lines
//   POST /api/reboot     restart
//   POST /api/bootloader restart into the UF2 bootloader (body mode=serial:
//                        serial DFU for adafruit-nrfutil instead)
//   POST /api/debug/tcxo diagnostic: TCXO start-up variants step by step
//                        (variant=0-4, us=start time, tune=voltage code)
// Same request checks as the ESP32 build: the Host header must name the node
// (192.168.7.1 or sdrfox.local) and a POST's Origin, if any, must too. That
// blocks DNS rebinding and cross-site form posts.
#include "web.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "app.h"
#include "board_x1.h"
#include "gps.h"
#include "hw.h"
#include "indicators.h"
#include "iqengine.h"
#include "log.h"
#include "lr20xx.h"
#include "lwip/tcp.h"
#include "radio.h"
#include "rtltcp_srv.h"
#include "settings_rules.h"
#include "store.h"
#include "usbnet.h"
#include "web_page.h"

#define N_CONN 4
#define REQ_MAX 1536
#define BODY_MAX 1024
#define OUT_MAX 2560
#define IDLE_MS 10000u

typedef struct {
    struct tcp_pcb *pcb;
    bool used;
    uint16_t req_len;
    char req[REQ_MAX + 1];
    // response: header + body, body either in flash (no copy) or in out[]
    char out[OUT_MAX];
    size_t out_len;
    const char *body;
    size_t body_len;
    bool body_rom;
    size_t off; // bytes of (out + body) handed to TCP
    uint32_t t0;
    bool done_writing;
    bool peer_fin; // the client half-closed; close once the response is out
} conn_t;

static conn_t s_conn[N_CONN];
static char s_logbuf[8192 + 64] RAM_LO_SECTION;
static bool s_logbuf_busy;
static conn_t *s_log_owner;

// ------------------------------------------------------------ responses

static void conn_free(conn_t *c)
{
    if (c == s_log_owner) {
        s_logbuf_busy = false;
        s_log_owner = NULL;
    }
    c->used = false;
    c->pcb = NULL;
}

static void close_conn(conn_t *c, bool abort)
{
    struct tcp_pcb *pcb = c->pcb;
    conn_free(c);
    if (!pcb) return;
    tcp_arg(pcb, NULL);
    tcp_recv(pcb, NULL);
    tcp_sent(pcb, NULL);
    tcp_err(pcb, NULL);
    tcp_poll(pcb, NULL, 0);
    if (abort || tcp_close(pcb) != ERR_OK) {
        tcp_abort(pcb);
    }
}

static void pump(conn_t *c)
{
    const size_t total = c->out_len + c->body_len;
    while (c->off < total) {
        size_t room = tcp_sndbuf(c->pcb);
        if (room == 0 || tcp_sndqueuelen(c->pcb) >= TCP_SND_QUEUELEN - 2) break;
        const char *p;
        size_t n;
        u8_t flags = TCP_WRITE_FLAG_COPY;
        if (c->off < c->out_len) {
            p = c->out + c->off;
            n = c->out_len - c->off;
        } else {
            const size_t bo = c->off - c->out_len;
            p = c->body + bo;
            n = c->body_len - bo;
            if (c->body_rom) flags = 0; // const data in flash stays valid
        }
        if (n > room) n = room;
        if (n > 2 * TCP_MSS) n = 2 * TCP_MSS;
        if (c->off + n < total) flags |= TCP_WRITE_FLAG_MORE;
        if (tcp_write(c->pcb, p, (u16_t)n, flags) != ERR_OK) break;
        c->off += n;
    }
    tcp_output(c->pcb);
    c->done_writing = c->off >= total;
    if (c->done_writing && c == s_log_owner) {
        s_logbuf_busy = false; // every byte is copied into TCP by now
        s_log_owner = NULL;
    }
}

static void respond(conn_t *c, int code, const char *type, const char *body, size_t body_len, bool rom)
{
    const char *reason = code == 200 ? "OK" : code == 400 ? "Bad Request" : code == 403 ? "Forbidden"
                       : code == 404 ? "Not Found" : code == 409 ? "Conflict" : code == 503 ? "Service Unavailable"
                       : "Internal Server Error";
    // Header first in out[]; a body built in out[] is moved behind it.
    char hdr[192];
    const int h = snprintf(hdr, sizeof(hdr),
                           "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n"
                           "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                           code, reason, type, (unsigned)body_len);
    if (!rom && body == c->out) {
        if ((size_t)h + body_len > OUT_MAX) body_len = OUT_MAX - (size_t)h;
        memmove(c->out + h, c->out, body_len);
        memcpy(c->out, hdr, (size_t)h);
        c->out_len = (size_t)h + body_len;
        c->body = NULL;
        c->body_len = 0;
    } else {
        memcpy(c->out, hdr, (size_t)h);
        c->out_len = (size_t)h;
        c->body = body;
        c->body_len = body_len;
        c->body_rom = rom;
    }
    c->off = 0;
    pump(c);
}

// JSON into c->out (the header is put in front by respond()).
typedef struct {
    char *p;
    size_t n, cap;
} jbuf_t;

static void jp(jbuf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void jp(jbuf_t *b, const char *fmt, ...)
{
    if (b->n >= b->cap) return;
    va_list ap;
    va_start(ap, fmt);
    const int k = vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
    va_end(ap);
    if (k > 0) b->n += (size_t)k;
    if (b->n > b->cap) b->n = b->cap;
}

static void json_reply(conn_t *c, int code, const char *body)
{
    const size_t n = strlen(body);
    memcpy(c->out, body, n);
    respond(c, code, "application/json", c->out, n, false);
}

static const char *err_text(int e)
{
    switch (e) {
    case LR20XX_OK: return "ok";
    case LR20XX_ERR_BUSY: return "BUSY stuck high";
    case LR20XX_ERR_SPI: return "SPI error";
    case LR20XX_ERR_STATUS: return "command failed";
    case LR20XX_ERR_NO_CHIP: return "no chip";
    case LR20XX_ERR_VERSION: return "ROM is not 1.24";
    case LR20XX_ERR_PATCHED: return "PRAM patch active";
    case LR20XX_ERR_XOSC: return "TCXO did not start";
    default: return "error";
    }
}

static void send_status(conn_t *c)
{
    radio_status_t r;
    iqengine_status_t e;
    usbnet_status_t u;
    app_stats_t a;
    battery_t bat;
    node_settings_t cur, boot;
    radio_get_status(&r);
    iqengine_get_status(&e);
    usbnet_get_status(&u);
    app_get_stats(&a);
    indicators_battery(&bat);
    store_get(&cur);
    store_boot(&boot);
    char peer[16] = "";
    rtltcp_srv_client(peer, sizeof(peer), NULL);
    const hw_boot_info_t *bi = hw_boot_info();
    const bool testgen = boot.frontend == FRONTEND_TESTGEN_IQ;

    jbuf_t b = {c->out, 0, OUT_MAX - 200};
    jp(&b, "{\"version\":\"%s\",\"board\":\"%s\",\"frontend\":\"%s\",\"frontend_ok\":%s,\"frontend_error\":\"%s\","
           "\"native_iq\":true,",
       FW_VERSION, BOARD_NAME, testgen ? "testgen-iq" : "lr2021", r.chip_ok ? "true" : "false",
       r.chip_ok ? "" : err_text(r.last_err));
    jp(&b, "\"client\":%s,\"peer\":\"%s\",\"client_link\":\"%s\",", e.client ? "true" : "false", peer,
       e.client ? "usb" : "none");
    jp(&b, "\"rate_hz\":%lu,\"max_rate_hz\":%lu,\"rate_too_high\":%s,\"resampling\":%s,", (unsigned long)e.rate_hz,
       (unsigned long)e.max_rate_hz, e.rate_too_high ? "true" : "false", e.resampling ? "true" : "false");
    jp(&b, "\"center_hz\":%lu,\"listen_hz\":%lu,\"tuned_hz\":%lu,\"ppm\":%ld,\"agc\":%s,\"gain_tenth_db\":%d,",
       (unsigned long)e.center_hz, (unsigned long)e.center_hz, (unsigned long)e.tuned_hz, (long)e.ppm,
       e.agc ? "true" : "false", e.gain_tenth_db);
    jp(&b, "\"level_dbfs\":%.1f,\"rssi_dbm\":%.1f,\"iq_in_rate\":%.1f,\"iq_scale\":%.4f,\"iq_clipped\":%lu,",
       (double)r.level_dbfs, (double)r.level_dbfs, r.rate, (double)e.iq_scale, (unsigned long)e.iq_clipped);
    char n1[21], n2[21], n3[21];
    jp(&b, "\"mbit_s\":%.3f,\"samples_out\":%s,\"dropped_bytes\":%s,\"queued_bytes\":%lu,", (double)a.mbit_s,
       u64s(e.samples_out, n1), u64s(e.dropped_bytes, n2), (unsigned long)e.queued_bytes);
    jp(&b, "\"lr2021\":{\"rom\":\"%u.%u\",\"tcxo\":\"1.6 V\",\"gain_step\":%u,\"sessions\":%lu,\"losses\":%lu,"
           "\"errors\":%lu,\"stalls\":%lu,\"frame_drops\":%lu,\"peak_fifo\":%u,\"chip_errors\":%u,"
           "\"last_error\":\"%s\",\"failed_op\":\"0x%04x\",\"route_stat\":\"0x%02x\",\"session_ms\":%lu,"
           "\"bytes\":%s},",
       r.rom_major, r.rom_minor, r.gain_step, (unsigned long)r.sessions, (unsigned long)r.losses,
       (unsigned long)r.errors, (unsigned long)r.stalls, (unsigned long)r.frame_drops, r.peak_fifo, r.chip_errors,
       err_text(r.last_err), r.last_failed_op, r.route_stat, (unsigned long)r.session_ms, u64s(r.bytes, n3));
    jp(&b, "\"cpu\":{\"total\":%.3f,\"reader\":%.3f,\"convert\":%.3f,\"usb\":%.3f,\"tx_wait\":%.3f},",
       (double)a.cpu_total, (double)r.reader_load, (double)r.convert_load, (double)a.cpu_usb,
       (double)a.cpu_tx_wait);
    jp(&b, "\"usb\":{\"mode\":\"ncm\",\"mounted\":%s,\"suspended\":%s,\"ip\":\"%s\",\"leases\":%lu,"
           "\"rx_frames\":%lu,\"tx_frames\":%lu,\"rx_drops\":%lu,\"tx_drops\":%lu,\"tx_retries\":%lu},",
       u.mounted ? "true" : "false", u.suspended ? "true" : "false", USBNET_IP, (unsigned long)u.dhcp_leases,
       (unsigned long)u.rx_frames, (unsigned long)u.tx_frames, (unsigned long)u.rx_drops,
       (unsigned long)u.tx_drops, (unsigned long)u.tx_retries);
    jp(&b, "\"battery\":{\"valid\":%s,\"mv\":%u,\"pct\":%d,\"usb_power\":%s,\"charging\":%s},",
       bat.valid ? "true" : "false", bat.mv, bat.pct, bat.usb_power ? "true" : "false",
       bat.charging ? "true" : "false");
    gps_status_t g;
    gps_get_status(&g);
    jp(&b, "\"gps\":{\"on\":%s,\"on_s\":%lu,\"rx_bytes\":%lu,\"sentences\":%lu,\"bad\":%lu,"
           "\"uart_errors\":%lu,\"last\":\"%s\"},",
       g.on ? "true" : "false", (unsigned long)(g.on_ms / 1000u), (unsigned long)g.rx_bytes,
       (unsigned long)g.sentences, (unsigned long)g.bad, (unsigned long)g.uart_errors, g.last);
    jp(&b, "\"uptime_s\":%lu,\"reset_reason\":\"%s\"", (unsigned long)a.uptime_s, hw_reset_reason());
    if (bi->fault_valid) {
        jp(&b, ",\"fault\":{\"kind\":%lu,\"pc\":\"0x%08lx\",\"lr\":\"0x%08lx\",\"cfsr\":\"0x%08lx\"}",
           (unsigned long)bi->fault_kind, (unsigned long)bi->fault_pc, (unsigned long)bi->fault_lr,
           (unsigned long)bi->fault_cfsr);
    }
    jp(&b, ",\"pending_restart\":[%s]}", settings_pending_mask(&cur, &boot) & SETTINGS_PENDING_FRONTEND ? "\"frontend\"" : "");
    respond(c, 200, "application/json", c->out, b.n, false);
}

static void send_config(conn_t *c)
{
    node_settings_t s;
    x1_settings_t x;
    store_get(&s);
    store_get_x1(&x);
    jbuf_t b = {c->out, 0, OUT_MAX - 200};
    jp(&b, "{\"frontend\":%u,\"lr_gain_step\":%u,\"iq_shift\":%u,\"ppm_trim\":%ld,\"gps\":%u,"
           "\"fe_choices\":[2,3],\"caps\":{\"usb_otg\":true,\"wifi\":false,\"ui\":false},\"board\":\"%s\"}",
       s.frontend, s.lr_gain_step, s.iq_shift, (long)s.ppm_trim, x.gps, BOARD_NAME);
    respond(c, 200, "application/json", c->out, b.n, false);
}

static void send_log(conn_t *c)
{
    if (s_logbuf_busy) {
        json_reply(c, 503, "{\"ok\":false,\"note\":\"busy\"}");
        return;
    }
    s_logbuf_busy = true;
    s_log_owner = c;
    const size_t n = log_snapshot(s_logbuf, sizeof(s_logbuf));
    // Copied into TCP: a closed connection's queue may outlive this buffer.
    respond(c, 200, "text/plain; charset=utf-8", s_logbuf, n, false);
}

// ---------------------------------------------------------- form fields

static int hexval(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

// Decodes application/x-www-form-urlencoded in place; false on a bad escape.
static bool urldecode(char *s)
{
    char *o = s;
    for (char *p = s; *p; ++p) {
        if (*p == '+') {
            *o++ = ' ';
        } else if (*p == '%') {
            const int h = hexval(p[1]), l = h >= 0 ? hexval(p[2]) : -1;
            if (h < 0 || l < 0) return false;
            *o++ = (char)(h * 16 + l);
            p += 2;
        } else {
            *o++ = *p;
        }
    }
    *o = 0;
    return true;
}

static bool parse_long(const char *v, long lo, long hi, long *out)
{
    char *end;
    const long x = strtol(v, &end, 10);
    if (!*v || *end || x < lo || x > hi) return false;
    *out = x;
    return true;
}

static void post_config(conn_t *c, char *body)
{
    node_settings_t s, before;
    x1_settings_t x, x_before;
    store_get(&s);
    store_get_x1(&x);
    before = s;
    x_before = x;
    for (char *tok = strtok(body, "&"); tok; tok = strtok(NULL, "&")) {
        char *eq = strchr(tok, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = tok, *v = eq + 1;
        if (!urldecode(k) || !urldecode(v)) {
            json_reply(c, 400, "{\"ok\":false,\"note\":\"bad escape\"}");
            return;
        }
        long n;
        bool ok = true;
        if (!strcmp(k, "frontend")) {
            ok = parse_long(v, 0, 255, &n);
            if (ok) s.frontend = (uint8_t)n;
        } else if (!strcmp(k, "lr_gain_step")) {
            ok = parse_long(v, 0, 13, &n);
            if (ok) s.lr_gain_step = (uint8_t)n;
        } else if (!strcmp(k, "iq_shift")) {
            ok = parse_long(v, 0, 255, &n) && (n <= 12 || n == 255);
            if (ok) s.iq_shift = (uint8_t)n;
        } else if (!strcmp(k, "ppm_trim")) {
            ok = parse_long(v, -200, 200, &n);
            if (ok) s.ppm_trim = (int32_t)n;
        } else if (!strcmp(k, "usb_mode")) {
            ok = parse_long(v, 0, 1, &n);
            if (ok) s.usb_mode = (uint8_t)n;
        } else if (!strcmp(k, "ap_enabled")) {
            ok = parse_long(v, 0, 1, &n);
            if (ok) s.ap_enabled = (uint8_t)n;
        } else if (!strcmp(k, "gps")) {
            ok = parse_long(v, 0, 1, &n);
            if (ok) x.gps = (uint8_t)n;
        }
        if (!ok) {
            char msg[96];
            snprintf(msg, sizeof(msg), "{\"ok\":false,\"note\":\"bad value for %.32s\"}", k);
            json_reply(c, 400, msg);
            return;
        }
    }
    int rc = store_put(&s);
    if (!rc) rc = store_put_x1(&x);
    if (rc == 409) {
        json_reply(c, 409, "{\"ok\":false,\"note\":\"refused: USB is this node's only link\"}");
        return;
    }
    if (rc) {
        json_reply(c, rc, rc == 400 ? "{\"ok\":false,\"note\":\"value out of range for this board\"}"
                                    : "{\"ok\":false,\"note\":\"flash write failed\"}");
        return;
    }
    node_settings_t now, boot;
    store_get(&now);
    store_boot(&boot);
    x1_settings_t xnow;
    store_get_x1(&xnow);
    iqengine_apply_settings(&now);
    gps_set(xnow.gps);
    if (memcmp(&now, &before, sizeof(now)) || memcmp(&xnow, &x_before, sizeof(xnow))) {
        log_printf("settings: saved (gain step %u, iq_shift %u, ppm %ld, front end %u, gps %s)", now.lr_gain_step,
                   now.iq_shift, (long)now.ppm_trim, now.frontend, xnow.gps ? "on" : "off");
    }
    json_reply(c, 200, settings_pending_mask(&now, &boot) & SETTINGS_PENDING_FRONTEND
                           ? "{\"ok\":true,\"restart\":[\"frontend\"]}"
                           : "{\"ok\":true,\"restart\":[]}");
}

// --------------------------------------------------------------- routing

static bool host_allowed(const char *h, size_t n)
{
    static const char *names[] = {USBNET_IP, USBNET_HOSTNAME ".local"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (strlen(names[i]) == n && !strncasecmp(h, names[i], n)) return true;
    }
    return false;
}

// Value of header `name` (case-insensitive) in the header block, or NULL.
static const char *header(const char *hdrs, const char *name, size_t *len)
{
    const size_t nl = strlen(name);
    for (const char *p = hdrs; p && *p;) {
        const char *eol = strstr(p, "\r\n");
        if (!eol || eol == p) break;
        if ((size_t)(eol - p) > nl && !strncasecmp(p, name, nl) && p[nl] == ':') {
            const char *v = p + nl + 1;
            while (*v == ' ' || *v == '\t') ++v;
            *len = (size_t)(eol - v);
            return v;
        }
        p = eol + 2;
    }
    return NULL;
}

static bool request_ok(const char *hdrs, bool post)
{
    size_t n;
    const char *h = header(hdrs, "Host", &n);
    if (h) {
        const char *colon = memchr(h, ':', n);
        if (!host_allowed(h, colon ? (size_t)(colon - h) : n)) return false;
    }
    if (post) {
        const char *o = header(hdrs, "Origin", &n);
        if (o) {
            if (n < 7 || strncmp(o, "http://", 7)) return false; // includes "null"
            const char *oh = o + 7;
            size_t on = n - 7;
            for (size_t i = 0; i < on; ++i) {
                if (oh[i] == ':' || oh[i] == '/') {
                    on = i;
                    break;
                }
            }
            if (!host_allowed(oh, on)) return false;
        }
    }
    return true;
}

static void handle(conn_t *c, char *method, char *path, char *hdrs, char *body)
{
    const bool post = !strcmp(method, "POST");
    if (!post && strcmp(method, "GET")) {
        json_reply(c, 400, "{\"ok\":false}");
        return;
    }
    char *q = strchr(path, '?');
    if (q) *q = 0;
    if (!request_ok(hdrs, post)) {
        json_reply(c, 403, "{\"ok\":false,\"note\":\"use the node's own address\"}");
        return;
    }
    if (!post && !strcmp(path, "/")) {
        respond(c, 200, "text/html; charset=utf-8", INDEX_HTML, sizeof(INDEX_HTML) - 1, true);
    } else if (!post && !strcmp(path, "/api/status")) {
        send_status(c);
    } else if (!post && !strcmp(path, "/api/config")) {
        send_config(c);
    } else if (!post && !strcmp(path, "/api/log")) {
        send_log(c);
    } else if (post && !strcmp(path, "/api/config")) {
        post_config(c, body);
    } else if (post && !strcmp(path, "/api/debug/tcxo")) {
        // Diagnostic: see radio_debug_tcxo().
        long variant = 0, us = 5000, tune = 0;
        const char *v = strstr(body, "variant=");
        if (v) variant = strtol(v + 8, NULL, 10);
        v = strstr(body, "us=");
        if (v) us = strtol(v + 3, NULL, 10);
        v = strstr(body, "tune=");
        if (v) tune = strtol(v + 5, NULL, 10);
        if (us < 0 || us > 2000000 || tune < 0 || tune > 7) {
            json_reply(c, 400, "{\"ok\":false}");
            return;
        }
        const size_t n = radio_debug_tcxo((int)variant, (uint32_t)us, (uint8_t)tune, c->out, OUT_MAX - 200);
        respond(c, 200, "application/json", c->out, n, false);
    } else if (post && !strcmp(path, "/api/reboot")) {
        json_reply(c, 200, "{\"ok\":true}");
        log_printf("web: restart requested");
        app_request_restart(0, 300);
    } else if (post && !strcmp(path, "/api/poweroff")) {
        json_reply(c, 200, "{\"ok\":true}");
        log_printf("web: power off requested");
        app_request_power_off(300);
    } else if (post && !strcmp(path, "/api/bootloader")) {
        const bool serial = strstr(body, "mode=serial") != NULL;
        json_reply(c, 200, serial ? "{\"ok\":true,\"bootloader\":\"serial\"}" : "{\"ok\":true,\"bootloader\":\"uf2\"}");
        log_printf("web: restart into the bootloader (%s)", serial ? "serial DFU" : "UF2");
        app_request_restart(serial ? BOOT_MAGIC_SERIAL : BOOT_MAGIC_UF2, 300);
    } else {
        json_reply(c, 404, "{\"ok\":false,\"note\":\"not found\"}");
    }
}

// Parse once the header block (and a POST body) is complete.
static void try_request(conn_t *c)
{
    char *end = strstr(c->req, "\r\n\r\n");
    if (!end) {
        if (c->req_len >= REQ_MAX) {
            c->req_len = REQ_MAX + 1; // handled: ignore the rest
            json_reply(c, 400, "{\"ok\":false,\"note\":\"request too large\"}");
        }
        return;
    }
    char *body = end + 4;
    end[2] = 0; // header block ends with its last CRLF
    char *line_end = strstr(c->req, "\r\n");
    *line_end = 0;
    char *hdrs = line_end + 2;
    size_t clen = 0;
    size_t n;
    const char *cl = header(hdrs, "Content-Length", &n);
    if (cl) clen = (size_t)strtoul(cl, NULL, 10);
    if (clen > BODY_MAX || body + clen > c->req + REQ_MAX) {
        c->req_len = REQ_MAX + 1;
        json_reply(c, 400, "{\"ok\":false,\"note\":\"body too large\"}");
        return;
    }
    if ((size_t)(c->req + c->req_len - body) < clen) {
        // Wait for the rest of the body: undo the terminators we placed.
        *line_end = '\r';
        end[2] = '\r';
        return;
    }
    body[clen] = 0;
    char *method = c->req;
    char *sp = strchr(method, ' ');
    c->req_len = REQ_MAX + 1; // handled: ignore anything after
    if (!sp) {
        json_reply(c, 400, "{\"ok\":false}");
        return;
    }
    *sp = 0;
    char *path = sp + 1;
    sp = strchr(path, ' ');
    if (sp) *sp = 0;
    handle(c, method, path, hdrs, body);
}

// --------------------------------------------------------------- lwIP glue

static err_t on_sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
    (void)len;
    conn_t *c = arg;
    if (!c) return ERR_OK;
    pump(c);
    if (c->done_writing && tcp_sndbuf(pcb) >= TCP_SND_BUF && tcp_sndqueuelen(pcb) == 0) {
        close_conn(c, false);
    }
    return ERR_OK;
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    (void)err;
    conn_t *c = arg;
    if (!c) {
        if (p) pbuf_free(p);
        return ERR_OK;
    }
    if (!p) {
        // A client may half-close right after its request: finish sending
        // the response first (on_sent closes once it is acknowledged).
        if (c->req_len > REQ_MAX && !(c->done_writing && tcp_sndqueuelen(pcb) == 0)) {
            c->peer_fin = true;
            return ERR_OK;
        }
        close_conn(c, false);
        return ERR_OK;
    }
    if (c->req_len <= REQ_MAX) {
        const size_t room = REQ_MAX - c->req_len;
        const size_t n = p->tot_len < room ? p->tot_len : room;
        pbuf_copy_partial(p, c->req + c->req_len, (u16_t)n, 0);
        c->req_len += (uint16_t)n;
        c->req[c->req_len] = 0;
        try_request(c);
    }
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

static void on_err(void *arg, err_t err)
{
    (void)err;
    conn_t *c = arg;
    if (c) {
        c->pcb = NULL; // already freed by lwIP
        conn_free(c);
    }
}

static err_t on_poll(void *arg, struct tcp_pcb *pcb)
{
    conn_t *c = arg;
    if (!c) {
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    if (hw_ms() - c->t0 > IDLE_MS) {
        close_conn(c, true);
        return ERR_ABRT;
    }
    pump(c);
    return ERR_OK;
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    (void)arg;
    if (err != ERR_OK || !pcb) return ERR_VAL;
    conn_t *c = NULL;
    for (int i = 0; i < N_CONN; ++i) {
        if (!s_conn[i].used) {
            c = &s_conn[i];
            break;
        }
    }
    if (!c) {
        // All busy (a browser holding idle connections): drop the oldest.
        c = &s_conn[0];
        for (int i = 1; i < N_CONN; ++i) {
            if (s_conn[i].t0 - s_conn[0].t0 > 0x80000000u) c = &s_conn[i];
        }
        close_conn(c, true);
    }
    memset(c, 0, sizeof(*c));
    c->used = true;
    c->pcb = pcb;
    c->t0 = hw_ms();
    tcp_setprio(pcb, TCP_PRIO_MIN);
    tcp_arg(pcb, c);
    tcp_recv(pcb, on_recv);
    tcp_sent(pcb, on_sent);
    tcp_err(pcb, on_err);
    tcp_poll(pcb, on_poll, 2);
    return ERR_OK;
}

void web_init(void)
{
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (!pcb) return;
    if (tcp_bind(pcb, IP4_ADDR_ANY, 80) != ERR_OK) {
        tcp_close(pcb);
        return;
    }
    pcb = tcp_listen_with_backlog(pcb, 4);
    tcp_accept(pcb, on_accept);
}
