// SPDX-License-Identifier: Apache-2.0
//
// Host test of the X1 firmware's network side: the real dhcpd.c, web.c,
// rtltcp_srv.c, iqengine.c, store.c and log.c on the real lwIP, with the
// hardware modules (radio, USB, LEDs) stubbed. DHCP is driven with raw
// Ethernet frames; HTTP and rtl_tcp clients run in the same lwIP stack and
// reach the node's address over loopback. Time is simulated.
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "dhcpd.h"
#include "fox/rtltcp.h"
#include "gps.h"
#include "hw.h"
#include "indicators.h"
#include "iqengine.h"
#include "log.h"
#include "lr20xx.h"
#include "lwip/etharp.h"
#include "lwip/init.h"
#include "lwip/netif.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"
#include "netif/ethernet.h"
#include "radio.h"
#include "rtltcp_srv.h"
#include "store.h"
#include "usbnet.h"
#include "web.h"
#include "web_page.h"

static int failures;
#define CHECK(c)                                                                  \
    do {                                                                          \
        if (!(c)) {                                                               \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);        \
            ++failures;                                                           \
        }                                                                         \
    } while (0)

// ------------------------------------------------------------------ stubs

static uint32_t g_ms = 1;
uint32_t hw_ms(void) { return g_ms; }
uint32_t hw_us(void) { return g_ms * 1000u; }
uint32_t hw_cycles(void) { return g_ms * 64000u; }
void hw_delay_us(uint32_t us) { (void)us; }
void hw_watchdog_feed(void) {}
static hw_boot_info_t s_bi;
const hw_boot_info_t *hw_boot_info(void) { return &s_bi; }
const char *hw_reset_reason(void) { return "power on"; }
void hw_mark_healthy(void) {}
uint64_t hw_device_id(void) { return 0x1122334455667788ull; }
void hw_mac(uint8_t mac[6]) { const uint8_t m[6] = {2, 0x88, 0x77, 0x66, 0x55, 0x44}; memcpy(mac, m, 6); }
uint32_t hw_rand(void) { return (uint32_t)rand(); }
u32_t sys_now(void) { return g_ms; }

static uint32_t g_radio_freq, g_radio_gain, g_radio_starts, g_gain_sets;
int radio_start(uint32_t f, uint8_t g) { g_radio_freq = f; g_radio_gain = g; ++g_radio_starts; return 0; }
void radio_stop(void) {}
void radio_set_gain(uint8_t g) { g_radio_gain = g; ++g_gain_sets; }
void radio_poll(void) {}
void radio_use_testgen(bool on) { (void)on; }
static int g_gps_on = -1;
void gps_set(bool on) { g_gps_on = on; }
void gps_get_status(gps_status_t *st) { memset(st, 0, sizeof(*st)); st->on = g_gps_on == 1; }
size_t radio_debug_tcxo(int v, uint32_t us, uint8_t tune, char *out, size_t cap)
{
    return (size_t)snprintf(out, cap, "{\"variant\":%d,\"start_us\":%u,\"tune\":%u,\"steps\":[]}", v, us, tune);
}
void radio_get_status(radio_status_t *st)
{
    memset(st, 0, sizeof(*st));
    st->chip_ok = true;
    st->running = true;
    st->rom_major = 1;
    st->rom_minor = 0x18;
    st->freq_hz = g_radio_freq;
    st->gain_step = (uint8_t)g_radio_gain;
    st->rate = 250000.0;
    st->level_dbfs = -74.f;
}
void usbnet_get_status(usbnet_status_t *st) { memset(st, 0, sizeof(*st)); st->mounted = true; st->dhcp_leases = 1; }
static int g_restarts;
static uint8_t g_restart_magic;
void app_get_stats(app_stats_t *st) { memset(st, 0, sizeof(*st)); st->uptime_s = g_ms / 1000; }
void app_request_restart(uint8_t m, uint32_t d) { (void)d; g_restart_magic = m; ++g_restarts; }
static int g_power_offs;
void app_request_power_off(uint32_t d) { (void)d; ++g_power_offs; }
const char *app_instance_name(void) { return "SDR-FOX node 5544"; }
void indicators_battery(battery_t *b) { memset(b, 0, sizeof(*b)); b->valid = true; b->mv = 3900; b->pct = 70; }
uint8_t host_flash_page[4096];

static uint32_t test_crc32(const void *data, size_t n)
{
    const uint8_t *p = data;
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

// ------------------------------------------------------------ test netif

static struct netif nif;
#define MAXF 32
static uint8_t frames[MAXF][1600];
static uint16_t frame_len[MAXF];
static int nframes;

static err_t capture(struct netif *n, struct pbuf *p)
{
    (void)n;
    if (nframes < MAXF) {
        frame_len[nframes] = pbuf_copy_partial(p, frames[nframes], sizeof(frames[0]), 0);
        ++nframes;
    }
    return ERR_OK;
}

static err_t nif_init(struct netif *n)
{
    n->mtu = 1500;
    n->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_LINK_UP | NETIF_FLAG_UP | NETIF_FLAG_IGMP;
    n->linkoutput = capture;
    n->output = etharp_output;
    n->name[0] = 't';
    n->name[1] = 'n';
    return ERR_OK;
}

static void step(int ms)
{
    for (int i = 0; i < ms; ++i) {
        ++g_ms;
        for (int k = 0; k < 4; ++k) {
            netif_poll(&nif);
            rtltcp_srv_poll();
        }
        sys_check_timeouts();
        iqengine_poll();
    }
}

// ---------------------------------------------------------------- DHCP

static uint16_t ip_csum(const uint8_t *p, int n)
{
    uint32_t s = 0;
    for (int i = 0; i < n; i += 2) s += (uint32_t)(p[i] << 8 | p[i + 1]);
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)~s;
}

static void send_dhcp(const uint8_t mac[6], uint8_t type, const uint8_t *req_ip, const uint8_t *server)
{
    uint8_t f[600];
    memset(f, 0, sizeof(f));
    memset(f, 0xFF, 6);
    memcpy(f + 6, mac, 6);
    f[12] = 0x08;
    uint8_t *ip = f + 14, *udp = ip + 20, *d = udp + 8;
    d[0] = 1; d[1] = 1; d[2] = 6;
    d[4] = 0xDE; d[5] = 0xAD; d[6] = 0xBE; d[7] = 0xEF;
    memcpy(d + 28, mac, 6);
    d[236] = 0x63; d[237] = 0x82; d[238] = 0x53; d[239] = 0x63;
    uint8_t *o = d + 240;
    *o++ = 53; *o++ = 1; *o++ = type;
    if (req_ip) { *o++ = 50; *o++ = 4; memcpy(o, req_ip, 4); o += 4; }
    if (server) { *o++ = 54; *o++ = 4; memcpy(o, server, 4); o += 4; }
    *o++ = 55; *o++ = 3; *o++ = 1; *o++ = 3; *o++ = 6;
    *o++ = 255;
    const int dlen = (int)(o - d) < 300 ? 300 : (int)(o - d);
    const int ulen = 8 + dlen, iplen = 20 + ulen;
    ip[0] = 0x45; ip[2] = (uint8_t)(iplen >> 8); ip[3] = (uint8_t)iplen; ip[8] = 64; ip[9] = 17;
    memset(ip + 16, 0xFF, 4); // dst 255.255.255.255, src 0.0.0.0
    const uint16_t c = ip_csum(ip, 20);
    ip[10] = (uint8_t)(c >> 8); ip[11] = (uint8_t)c;
    udp[0] = 0; udp[1] = 68; udp[2] = 0; udp[3] = 67; udp[4] = (uint8_t)(ulen >> 8); udp[5] = (uint8_t)ulen;
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)(14 + iplen), PBUF_POOL);
    pbuf_take(p, f, (u16_t)(14 + iplen));
    if (nif.input(p, &nif) != ERR_OK) pbuf_free(p);
}

typedef struct {
    int type;
    uint8_t yiaddr[4];
    bool has_router, has_dns, has_mask, has_lease, has_sid;
    uint8_t mask[4], sid[4];
    uint32_t lease;
    bool bcast_dst;
} dhcp_reply_t;

static bool parse_reply(int i, dhcp_reply_t *r)
{
    memset(r, 0, sizeof(*r));
    const uint8_t *f = frames[i];
    if (frame_len[i] < 14 + 20 + 8 + 240 || f[12] != 0x08 || f[23] != 17) return false;
    const uint8_t *udp = f + 14 + 20, *d = udp + 8;
    if (udp[1] != 67 || udp[3] != 68 || d[0] != 2) return false;
    r->bcast_dst = !memcmp(f, "\xff\xff\xff\xff\xff\xff", 6) && !memcmp(f + 30, "\xff\xff\xff\xff", 4);
    memcpy(r->yiaddr, d + 16, 4);
    for (const uint8_t *o = d + 240; o < f + frame_len[i] && *o != 255;) {
        if (*o == 0) { ++o; continue; }
        const uint8_t c = o[0], l = o[1];
        const uint8_t *v = o + 2;
        if (c == 53) r->type = v[0];
        if (c == 3) r->has_router = true;
        if (c == 6) r->has_dns = true;
        if (c == 1) { r->has_mask = true; memcpy(r->mask, v, 4); }
        if (c == 54) { r->has_sid = true; memcpy(r->sid, v, 4); }
        if (c == 51) { r->has_lease = true; r->lease = (uint32_t)(v[0] << 24 | v[1] << 16 | v[2] << 8 | v[3]); }
        o += 2 + l;
    }
    return true;
}

static void test_dhcp(void)
{
    const uint8_t mac1[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55}, mac2[6] = {0x02, 0x66, 0x77, 0x88, 0x99, 0xAA};
    const uint8_t me[4] = {192, 168, 7, 1}, two[4] = {192, 168, 7, 2}, nine[4] = {192, 168, 7, 9};
    dhcp_reply_t r;
    nframes = 0;
    send_dhcp(mac1, 1, NULL, NULL);
    CHECK(nframes == 1 && parse_reply(0, &r));
    CHECK(r.type == 2 && !memcmp(r.yiaddr, two, 4));
    CHECK(r.bcast_dst);
    CHECK(r.has_mask && !memcmp(r.mask, "\xff\xff\xff\x00", 4));
    CHECK(r.has_sid && !memcmp(r.sid, me, 4));
    CHECK(r.has_lease && r.lease == 3600);
    CHECK(!r.has_router && !r.has_dns); // local-only link: no gateway, no DNS
    nframes = 0;
    send_dhcp(mac1, 3, two, me);
    CHECK(nframes == 1 && parse_reply(0, &r) && r.type == 5 && !memcmp(r.yiaddr, two, 4) && !r.has_router);
    nframes = 0;
    send_dhcp(mac1, 3, nine, NULL);
    CHECK(nframes == 1 && parse_reply(0, &r) && r.type == 6);
    nframes = 0;
    send_dhcp(mac2, 1, NULL, NULL);
    CHECK(nframes == 1 && parse_reply(0, &r) && r.type == 2 && r.yiaddr[3] == 3);
    // A request naming another server is ignored.
    nframes = 0;
    const uint8_t other[4] = {192, 168, 7, 77};
    send_dhcp(mac2, 3, two, other);
    CHECK(nframes == 0);
    CHECK(dhcpd_leases() == 2);
}

// ---------------------------------------------------------- TCP clients

typedef struct {
    struct tcp_pcb *pcb;
    uint8_t *rx;
    size_t rx_len, cap;
    bool connected, closed, reset, read;
} client_t;

static err_t c_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    (void)err;
    client_t *c = arg;
    if (!p) {
        c->closed = true;
        tcp_close(pcb);
        c->pcb = NULL;
        return ERR_OK;
    }
    if (!c->read) return ERR_MEM; // refuse: lwIP keeps it and the window stays shut
    const size_t n = p->tot_len;
    if (c->rx_len + n <= c->cap) pbuf_copy_partial(p, c->rx + c->rx_len, (u16_t)n, 0);
    c->rx_len += n;
    tcp_recved(pcb, (u16_t)n);
    pbuf_free(p);
    return ERR_OK;
}

static void c_err(void *arg, err_t err)
{
    client_t *c = arg;
    (void)err;
    c->reset = true;
    c->pcb = NULL;
}

static err_t c_connected(void *arg, struct tcp_pcb *pcb, err_t err)
{
    (void)pcb;
    client_t *c = arg;
    c->connected = err == ERR_OK;
    return ERR_OK;
}

static void c_open(client_t *c, uint16_t port, size_t cap)
{
    memset(c, 0, sizeof(*c));
    c->cap = cap;
    c->rx = malloc(cap);
    c->read = true;
    c->pcb = tcp_new();
    tcp_nagle_disable(c->pcb); // rtl_tcp clients set TCP_NODELAY (rtltcp_probe.py, SondeFox)
    tcp_arg(c->pcb, c);
    tcp_recv(c->pcb, c_recv);
    tcp_err(c->pcb, c_err);
    ip_addr_t a;
    IP_ADDR4(&a, 192, 168, 7, 1);
    tcp_connect(c->pcb, &a, port, c_connected);
    step(5);
}

static void c_send(client_t *c, const void *data, size_t n)
{
    if (!c->pcb) return;
    tcp_write(c->pcb, data, (u16_t)n, TCP_WRITE_FLAG_COPY);
    tcp_output(c->pcb);
    step(2);
}

static void c_free(client_t *c)
{
    if (c->pcb) {
        tcp_arg(c->pcb, NULL);
        tcp_abort(c->pcb);
        c->pcb = NULL;
    }
    free(c->rx);
}

// One HTTP exchange; returns the status code and points *body at the body.
static int http(client_t *c, const char *method, const char *path, const char *extra_hdrs, const char *body,
                bool split)
{
    c_open(c, 80, 65536);
    if (!c->connected) return -1;
    char req[1024];
    const size_t bl = body ? strlen(body) : 0;
    const int n = snprintf(req, sizeof(req), "%s %s HTTP/1.1\r\nHost: 192.168.7.1\r\n%sContent-Length: %zu\r\n\r\n%s",
                           method, path, extra_hdrs ? extra_hdrs : "", bl, body ? body : "");
    if (split) { // headers and body in separate segments, and the header split too
        c_send(c, req, 10);
        c_send(c, req + 10, (size_t)n - 10 - bl);
        c_send(c, req + n - bl, bl);
    } else {
        c_send(c, req, (size_t)n);
    }
    for (int i = 0; i < 2000 && !c->closed && !c->reset; ++i) step(1);
    if (c->rx_len < c->cap) c->rx[c->rx_len] = 0;
    int code = -1;
    sscanf((const char *)c->rx, "HTTP/1.1 %d", &code);
    return code;
}

static const char *body_of(client_t *c, size_t *len)
{
    const char *b = strstr((const char *)c->rx, "\r\n\r\n");
    if (!b) return NULL;
    b += 4;
    *len = c->rx_len - (size_t)(b - (const char *)c->rx);
    return b;
}

static void save_file(const char *path, const char *data, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (f) {
        fwrite(data, 1, n, f);
        fclose(f);
    }
}

static void test_http(void)
{
    client_t c;
    size_t bl;
    const char *b;

    CHECK(http(&c, "GET", "/", NULL, NULL, false) == 200);
    b = body_of(&c, &bl);
    CHECK(b && bl == sizeof(INDEX_HTML) - 1 && !memcmp(b, INDEX_HTML, bl));
    CHECK(strstr((char *)c.rx, "Content-Type: text/html"));
    c_free(&c);

    CHECK(http(&c, "GET", "/api/status", NULL, NULL, false) == 200);
    b = body_of(&c, &bl);
    CHECK(b && b[0] == '{' && b[bl - 1] == '}');
    if (b) save_file("build/status.json", b, bl);
    c_free(&c);

    CHECK(http(&c, "GET", "/api/config", NULL, NULL, false) == 200);
    b = body_of(&c, &bl);
    if (b) save_file("build/config.json", b, bl);
    CHECK(b && strstr(b, "\"lr_gain_step\":12"));
    c_free(&c);

    // DNS rebinding / cross-site posts.
    c_open(&c, 80, 4096);
    const char *evil = "GET /api/status HTTP/1.1\r\nHost: evil.example\r\n\r\n";
    c_send(&c, evil, strlen(evil));
    for (int i = 0; i < 500 && !c.closed; ++i) step(1);
    c.rx[c.rx_len < c.cap ? c.rx_len : c.cap - 1] = 0;
    CHECK(strstr((char *)c.rx, "403"));
    c_free(&c);
    CHECK(http(&c, "POST", "/api/config", "Origin: http://evil.example\r\n", "lr_gain_step=3", false) == 403);
    c_free(&c);
    CHECK(http(&c, "POST", "/api/config", "Origin: http://sdrfox.local\r\n", "lr_gain_step=9", false) == 200);
    c_free(&c);
    node_settings_t s;
    store_get(&s);
    CHECK(s.lr_gain_step == 9);
    // "auto" gain follows the configured step at once.
    CHECK(g_radio_gain == 9);

    // Body split across segments, with an escape.
    CHECK(http(&c, "POST", "/api/config", NULL, "ppm_trim=%2D3&iq_shift=255", true) == 200);
    c_free(&c);
    store_get(&s);
    CHECK(s.ppm_trim == -3);
    CHECK(g_radio_starts >= 2); // ppm change retunes

    // Refusals.
    CHECK(http(&c, "POST", "/api/config", NULL, "usb_mode=1", false) == 409);
    c_free(&c);
    CHECK(http(&c, "POST", "/api/config", NULL, "iq_shift=13", false) == 400);
    c_free(&c);
    CHECK(http(&c, "POST", "/api/config", NULL, "ap_enabled=1", false) == 400);
    c_free(&c);
    CHECK(http(&c, "POST", "/api/config", NULL, "frontend=0", false) == 400);
    c_free(&c);
    CHECK(http(&c, "POST", "/api/config", NULL, "lr_gain_step=%zz", false) == 400);
    c_free(&c);
    CHECK(http(&c, "GET", "/nope", NULL, NULL, false) == 404);
    c_free(&c);

    // GPS switch: an X1-only field, saved and applied at once.
    x1_settings_t xs;
    store_get_x1(&xs);
    CHECK(xs.gps == 0);
    CHECK(http(&c, "POST", "/api/config", NULL, "gps=1", false) == 200);
    c_free(&c);
    store_get_x1(&xs);
    CHECK(xs.gps == 1 && g_gps_on == 1);
    CHECK(http(&c, "GET", "/api/config", NULL, NULL, false) == 200);
    CHECK(strstr((char *)c.rx, "\"gps\":1"));
    c_free(&c);
    CHECK(http(&c, "GET", "/api/status", NULL, NULL, false) == 200);
    CHECK(strstr((char *)c.rx, "\"gps\":{\"on\":true"));
    c_free(&c);
    CHECK(http(&c, "POST", "/api/config", NULL, "gps=2", false) == 400);
    c_free(&c);
    store_init();
    store_get_x1(&xs);
    CHECK(xs.gps == 1); // survives a restart
    CHECK(http(&c, "POST", "/api/config", NULL, "gps=0", false) == 200);
    c_free(&c);
    store_get_x1(&xs);
    CHECK(xs.gps == 0 && g_gps_on == 0);

    // Front end change: saved, pending restart.
    CHECK(http(&c, "POST", "/api/config", NULL, "frontend=2", false) == 200);
    CHECK(strstr((char *)c.rx, "\"restart\":[\"frontend\"]"));
    c_free(&c);
    CHECK(http(&c, "GET", "/api/status", NULL, NULL, false) == 200);
    CHECK(strstr((char *)c.rx, "\"pending_restart\":[\"frontend\"]"));
    c_free(&c);

    CHECK(http(&c, "GET", "/api/log", NULL, NULL, false) == 200);
    CHECK(strstr((char *)c.rx, "settings: saved"));
    c_free(&c);

    g_restarts = 0;
    CHECK(http(&c, "POST", "/api/bootloader", NULL, "", false) == 200);
    CHECK(g_restarts == 1 && g_restart_magic == BOOT_MAGIC_UF2);
    c_free(&c);
    CHECK(http(&c, "POST", "/api/reboot", NULL, "", false) == 200);
    CHECK(g_restarts == 2 && g_restart_magic == 0);
    CHECK(http(&c, "POST", "/api/poweroff", NULL, "", false) == 200);
    CHECK(g_power_offs == 1 && g_restarts == 2);
    c_free(&c);

    // Settings survive a restart (store re-reads the page).
    store_init();
    store_get(&s);
    CHECK(s.lr_gain_step == 9 && s.ppm_trim == -3 && s.frontend == FRONTEND_TESTGEN_IQ);
    // Many saves wrap the page (erase + append) and keep the latest.
    for (int i = 0; i < 40; ++i) {
        s.lr_gain_step = (uint8_t)(1 + i % 13);
        CHECK(store_put(&s) == 0);
    }
    store_init();
    node_settings_t t;
    store_get(&t);
    CHECK(t.lr_gain_step == (uint8_t)(1 + 39 % 13));

    // A page written by the firmware before x1_settings_t ("SFX1" records
    // of node_settings_t only) still loads, and the next save rewrites it.
    {
        struct {
            uint32_t magic, seq, crc, len;
            node_settings_t s;
        } v1[2];
        memset(v1, 0, sizeof(v1));
        for (int i = 0; i < 2; ++i) {
            v1[i].magic = 0x31584653u;
            v1[i].seq = (uint32_t)(5 + i);
            v1[i].len = sizeof(node_settings_t);
            v1[i].s = t;
            v1[i].s.lr_gain_step = (uint8_t)(4 + i);
            v1[i].crc = test_crc32(&v1[i].s, sizeof(node_settings_t));
        }
        memset(host_flash_page, 0xFF, sizeof(host_flash_page));
        memcpy(host_flash_page, v1, sizeof(v1));
        store_init();
        store_get(&t);
        x1_settings_t xv;
        store_get_x1(&xv);
        CHECK(t.lr_gain_step == 5 && xv.gps == 0);
        xv.gps = 1;
        CHECK(store_put_x1(&xv) == 0);
        CHECK(*(uint32_t *)host_flash_page == 0x32584653u); // "SFX2"
        store_init();
        store_get(&t);
        store_get_x1(&xv);
        CHECK(t.lr_gain_step == 5 && xv.gps == 1);
        xv.gps = 0;
        CHECK(store_put_x1(&xv) == 0);
        s = t;
    }

    s.frontend = FRONTEND_LR2021;
    s.lr_gain_step = 12;
    s.ppm_trim = 0;
    CHECK(store_put(&s) == 0);
    iqengine_apply_settings(&s);
    step(5);
}

// --------------------------------------------------------------- rtl_tcp

static void feed_samples(int pairs)
{
    static int16_t buf[2 * 1000];
    for (int i = 0; i < 1000; ++i) {
        buf[2 * i] = (int16_t)(300 * cos(i * 0.3));
        buf[2 * i + 1] = (int16_t)(300 * sin(i * 0.3));
    }
    while (pairs > 0) {
        const int k = pairs > 150 ? 150 : pairs;
        radio_frame_cb(buf, (size_t)k, false);
        pairs -= k;
        step(1);
    }
}

static void cmd(client_t *c, uint8_t id, uint32_t v)
{
    uint8_t b[5];
    fox_rtltcp_encode(b, id, v);
    c_send(c, b, 5);
}

static void test_rtltcp(void)
{
    client_t c;
    c_open(&c, 1234, 4 << 20);
    CHECK(c.connected);
    step(5);
    CHECK(c.rx_len >= 12 && !memcmp(c.rx, "RTL0", 4));
    CHECK(c.rx[4] == 0 && c.rx[7] == 0 && c.rx[11] == 13); // tuner unknown, 13 gains
    const size_t g = 12;
    iqengine_status_t st;
    iqengine_get_status(&st);
    CHECK(st.client);

    // 250 kS/s from the client: pass-through, one cu8 pair per input pair.
    cmd(&c, FOX_RTLTCP_SET_SAMPLE_RATE, 250000);
    cmd(&c, FOX_RTLTCP_SET_FREQ, 868000000);
    step(5);
    if (g_radio_freq != 868000000) {
        char lb[8192];
        size_t n = log_snapshot(lb, sizeof(lb));
        fprintf(stderr, "radio freq %u starts %u, pcb %p reset %d closed %d\n--- log ---\n%.*s\n", g_radio_freq, g_radio_starts, (void *)c.pcb, c.reset, c.closed, (int)n, lb);
    }
    CHECK(g_radio_freq == 868000000);
    const size_t before = c.rx_len;
    feed_samples(50000);
    step(50);
    CHECK(c.rx_len - before == 100000);
    iqengine_get_status(&st);
    CHECK(!st.resampling && !st.rate_too_high && st.dropped_bytes == 0);

    // ppm moves the tuned frequency.
    cmd(&c, FOX_RTLTCP_SET_FREQ_CORRECTION, 10);
    step(5);
    CHECK(g_radio_freq == (uint32_t)llround(868000000.0 / (1.0 + 10e-6)));
    cmd(&c, FOX_RTLTCP_SET_FREQ_CORRECTION, 0);

    // 240 kS/s: resampled; 2.4 MS/s: refused with the warning.
    cmd(&c, FOX_RTLTCP_SET_SAMPLE_RATE, 240000);
    step(5);
    iqengine_get_status(&st);
    CHECK(st.resampling);
    size_t b2 = c.rx_len;
    feed_samples(25000);
    step(50);
    const double ratio = (double)(c.rx_len - b2) / 2.0 / 25000.0;
    CHECK(fabs(ratio - 0.96) < 0.01);
    cmd(&c, FOX_RTLTCP_SET_SAMPLE_RATE, 2400000);
    step(5);
    iqengine_get_status(&st);
    CHECK(st.rate_too_high && !st.resampling);

    // Manual gain picks the nearest step; auto goes back to the setting.
    cmd(&c, FOX_RTLTCP_SET_GAIN_MODE, 1);
    cmd(&c, FOX_RTLTCP_SET_GAIN, 280);
    step(3);
    CHECK(g_radio_gain == 8);
    cmd(&c, FOX_RTLTCP_SET_GAIN_MODE, 0);
    step(3);
    CHECK(g_radio_gain == 12);

    // A second client is refused while the first streams.
    client_t d;
    c_open(&d, 1234, 4096);
    step(10);
    CHECK(d.reset || d.closed || d.rx_len == 0);
    CHECK(d.rx_len == 0);
    c_free(&d);

    // A client that stops reading is dropped after 15 s, and the rate resets.
    cmd(&c, FOX_RTLTCP_SET_SAMPLE_RATE, 250000);
    step(5);
    c.read = false;
    for (int s = 0; s < 17 && !c.reset; ++s) {
        feed_samples(1000);
        step(1000);
    }
    CHECK(c.reset);
    iqengine_get_status(&st);
    CHECK(!st.client && st.rate_hz == 250000);
    (void)g;
    c_free(&c);

    // The slot is free again; a client that closes is cleaned up.
    c_open(&c, 1234, 65536);
    step(5);
    CHECK(c.rx_len >= 12);
    tcp_close(c.pcb);
    c.pcb = NULL;
    step(20);
    iqengine_get_status(&st);
    CHECK(!st.client);
    c_free(&c);
}

int main(void)
{
    srand(1);
    memset(host_flash_page, 0xA5, sizeof(host_flash_page)); // what a previous firmware left
    lwip_init();
    ip4_addr_t ip, mask, gw;
    IP4_ADDR(&ip, 192, 168, 7, 1);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    IP4_ADDR(&gw, 0, 0, 0, 0);
    const uint8_t m[6] = {2, 0x88, 0x77, 0x66, 0x55, 0x45};
    memcpy(nif.hwaddr, m, 6);
    nif.hwaddr_len = 6;
    netif_add(&nif, &ip, &mask, &gw, NULL, nif_init, ethernet_input);
    netif_set_default(&nif);
    netif_set_up(&nif);
    store_init();
    node_settings_t cfg;
    store_get(&cfg);
    CHECK(cfg.frontend == FRONTEND_LR2021 && cfg.lr_gain_step == 12 && cfg.iq_shift == 255);
    iqengine_init(&cfg);
    dhcpd_init(&nif);
    web_init();
    rtltcp_srv_init();
    step(10);
    CHECK(g_radio_starts == 1 && g_radio_freq == 403000000u); // first session

    struct { const char *name; void (*fn)(void); } tests[] = {
        {"dhcp", test_dhcp},
        {"http", test_http},
        {"rtltcp", test_rtltcp},
    };
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        const int before = failures;
        tests[i].fn();
        fprintf(stderr, "%s %s\n", failures == before ? "ok  " : "FAIL", tests[i].name);
    }
    fprintf(stderr, "%s (%d failure%s)\n", failures ? "FAILED" : "PASSED", failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
