// SPDX-License-Identifier: Apache-2.0
//
// SondeHub upload for the tracker (sondehub.h): the node's wiring around
// SondeFox's uploader library, libsonde_app. The steps and their order are
// the ones that library documents for a device (its README, "SondeHub
// upload"): every decoded frame is offered to the queue, a bundle goes out
// every 15 s, the station record is ticked every 10 s, and the answers are
// mapped back by the library. Nothing about what is uploaded is decided
// here.
//
// Two services: the library keeps radiosondes and amateur payloads (Horus
// Binary, RTTY) apart and says where each request goes; one flush makes one
// request per service that has frames waiting. Amateur frames are offered
// to it only while the `amateur` setting is on.
//
// Tasks: the decoder hands each frame to a FreeRTOS queue and returns; one
// uploader task owns the library's objects (they are not thread-safe) and
// makes the requests. Settings come in from the web server's task under a
// mutex and are picked up by the uploader at its next step.
#include "sondehub.h"

#include <math.h>
#include <new>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "sonde.h"
#include "sonde_app/gzip.h"
#include "sonde_app/listener.h"
#include "sonde_app/sondehub.h"
#include "sonde_app/sondehub_http.h"
#include "sonde_app/sondehub_queue.h"
#include "sondehub_record.h"
#include "sondehub_version.h" // generated at every build

extern "C" {
#include "board.h"
#include "gnss.h"
#include "net.h"
#include "tracker.h"
}

namespace sh = sonde_app::sondehub;

namespace {

const char *TAG = "sondehub";

// What the node calls itself to SondeHub, and which release it is. SondeHub
// admits uploader software by name and version, per sonde type, after
// checking its output, so neither has a default that could reach it:
//   -DFOXNODE_SONDEHUB_NAME=...     the name agreed with SondeHub
//   the version                     decided at every build: the tag of a
//                                   tree that is exactly a release
//                                   (tools/sondehub_version.py)
// A build without both does everything but upload. A build for a stand-in
// server stands in for them.
#ifdef FOXNODE_SONDEHUB_NAME
constexpr const char *kName = FOXNODE_SONDEHUB_NAME;
#else
constexpr const char *kName = "";
#endif
constexpr const char *kVersion = FOXNODE_SONDEHUB_VERSION; // sondehub_version.h: "" unless this is a release
// Optional: the sonde types this build may upload, by the library's names
// ("RS41,DFM,DFM17"); it can only narrow the library's own set. SondeHub
// checks a new uploader type by type.
#ifdef FOXNODE_SONDEHUB_TYPES
constexpr const char *kTypes = FOXNODE_SONDEHUB_TYPES;
#else
constexpr const char *kTypes = "";
#endif

// A build for a stand-in server (-DFOXNODE_SONDEHUB_MOCK=host:port): plain
// HTTP to that host and nowhere else, and the clock may be set by hand.
// Every other build talks HTTPS to SondeHub only.
#ifdef FOXNODE_SONDEHUB_MOCK
constexpr bool kMock = true;
constexpr const char *kMockHostPort = FOXNODE_SONDEHUB_MOCK;
#else
constexpr bool kMock = false;
constexpr const char *kMockHostPort = "";
#endif

// SondeHub's Amateur service came to the uploader library after the first
// node build (CMake looks for it): without it there is one service, and
// amateur payloads are decoded and shown but never offered for upload.
#ifdef FOXNODE_SONDEHUB_AMATEUR
constexpr bool kHaveAmateur = true;
#else
constexpr bool kHaveAmateur = false;
#endif
constexpr int kApis = 2; // SONDEHUB_API_SONDES, SONDEHUB_API_AMATEUR
constexpr const char *const kApiName[kApis] = {"sondes", "amateur"};
const char kReasonAmateurOff[] = "amateur_upload_off";

// Horus v1 and v2 payloads send a number; the callsign SondeHub files them
// under comes from the list their project publishes. As the SondeFox apps do
// it: one pinned revision of that list, fetched only once the upload of
// amateur payloads has been switched on, and taken only if it is byte for
// byte the file expected.
constexpr const char *kNamesUrl = "https://raw.githubusercontent.com/projecthorus/horusdemodlib/"
                                  "8cc43de5567ce82132d46c5e37897f9bcc09a755/payload_id_list.txt";
constexpr size_t kNamesBytes = 11793;
constexpr const char *kNamesSha256 = "b8db0b218bd7dcf255a5eb8698456a18633963c72e24604d86c35af25338b535";
constexpr int64_t kNamesRetryUs = 600ll * 1000000; // after a failed fetch

constexpr uint32_t kCfgVersion = 2;     // 1 did not record which server the switches were set for
constexpr size_t kQueueCap = 256;       // frames waiting for the next bundle
constexpr size_t kHandoff = 128;        // frames between the decoder and this task
// One bundle's JSON: every queued frame may be in it, and an entry with the
// longest texts the settings allow stays under a kilobyte.
constexpr size_t kRawCap = kQueueCap * 1024 + 16;
constexpr size_t kGzCap = kRawCap + 1024; // stored blocks: 5 bytes per 4 KB on top
constexpr size_t kRespCap = sh::kMaxResponseBodyBytes;
constexpr int64_t kFlushMs = sh::kBatchWindowMs; // 15 s, as the apps
constexpr int64_t kListenerMs = 10000;
constexpr uint32_t kStack = 12288; // a TLS handshake leaves about 3.7 KB of 10 KB free
constexpr int kSkipSlots = 24;

using Queue = sh::StaticUploadSync<kQueueCap>;

SemaphoreHandle_t s_mu;
sondehub_config_t s_cfg;              // saved settings (s_mu)
volatile uint32_t s_cfg_gen = 1;
volatile bool s_revoked;              // upload was switched off since the task last looked (s_mu)
volatile bool s_test_req;             // sondehub_link_test() asked for a connection test
uint32_t s_dest;                      // this build's server, as the settings record it
uint32_t s_amateur_mask;              // the amateur types this build may upload (0: none, the switch is not offered)
QueueHandle_t s_handoff;
volatile uint32_t s_handoff_dropped;
TaskHandle_t s_task;

// Owned by the uploader task.
Queue *s_queue;
sh::StationPositionUploader *s_listener;
sh::StaticStoredDeflater<4096> *s_deflater;
char *s_raw[kApis];      // the last bundle to each service as JSON (sondehub_last_batch; s_mu while written)
size_t s_raw_len[kApis]; // s_mu
uint8_t *s_gz;
char *s_resp;
sh::Identity s_id;
sh::UrlParts s_url;
char s_base[96];
char s_ua[96];
const char *s_policy = "ok"; // "ok", or why this build may not upload at all

struct Skip {
    const char *reason;
    uint32_t count;
};

// One of SondeHub's two services, as the status page shows it.
struct Api {
    uint32_t requests = 0; // made
    uint32_t uploaded = 0; // frames in the ones the server took
    int last_http = 0;
    uint32_t last_entries = 0, last_raw = 0, last_gz = 0, last_ms = 0;
    int64_t last_sent_ms = 0;
    bool held = false;     // waiting after a refusal or an error
};

// What the status page shows; written by the uploader task under s_mu.
struct Snap {
    sh::UploadStatus up;
    size_t pending = 0, inflight = 0;
    bool held = false;
    Api api[kApis];
    uint8_t names = 0; // Horus payload names: 0 not fetched, 1 fetching, 2 loaded, 3 failed
    char names_err[64] = {0};
    const char *state = "starting";
    uint32_t offered = 0, replayed = 0;
    Skip skips[kSkipSlots] = {};
    const char *last_reason = nullptr;
    uint32_t too_large = 0;
    uint32_t listener_puts = 0, listener_ok = 0;
    int listener_http = 0;
    uint32_t stack_free = 0;
    uint8_t test = 0; // 0 none, 1 running, 2 ok, 3 failed
    uint32_t test_ms = 0, test_heap_min = 0;
    char test_err[96] = {0};
} s_snap;

void lock() { xSemaphoreTake(s_mu, portMAX_DELAY); }
void unlock() { xSemaphoreGive(s_mu); }

// ------------------------------------------------------------- settings

void defaults(sondehub_config_t *c)
{
    memset(c, 0, sizeof(*c));
    c->version = kCfgVersion;
    c->dest = s_dest;
    c->lat = NAN;
    c->lon = NAN;
    c->alt = 0;
    snprintf(c->radio, sizeof(c->radio), "%s (sdr-fox-node)", BOARD_NAME);
    snprintf(c->antenna, sizeof(c->antenna), "%s", sh::kDefaultAntenna);
}

bool text_ok(const char *s, size_t cap)
{
    const size_t n = strnlen(s, cap);
    if (n >= cap) {
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        if ((unsigned char)s[i] < 0x20 || (unsigned char)s[i] > 0x7e) {
            return false;
        }
    }
    return true;
}

bool has_position(const sondehub_config_t *c) { return isfinite(c->lat) && isfinite(c->lon); }

bool valid(const sondehub_config_t *c)
{
    if (c->version != kCfgVersion || c->upload > 1 || c->listener > 1 || c->gps > 1 || c->amateur > 1 ||
        c->reserved) {
        return false;
    }
    if (!text_ok(c->callsign, sizeof(c->callsign)) || !text_ok(c->radio, sizeof(c->radio)) ||
        !text_ok(c->antenna, sizeof(c->antenna)) || !text_ok(c->email, sizeof(c->email))) {
        return false;
    }
    if (c->callsign[0] && !sh::callsign_valid(c->callsign)) {
        return false;
    }
    if (has_position(c) && (!sh::position_valid(c->lat, c->lon) || !isfinite(c->alt) || c->alt < -500 || c->alt > 9000)) {
        return false;
    }
    // Half a position is no position.
    return isfinite(c->lat) == isfinite(c->lon);
}

void load()
{
    defaults(&s_cfg);
    nvs_handle_t h;
    if (nvs_open("foxnode", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    sondehub_config_t tmp;
    size_t len = sizeof(tmp);
    if (nvs_get_blob(h, "shub", &tmp, &len) == ESP_OK && len == sizeof(tmp)) {
        if (!gnss_built()) {
            tmp.gps = 0; // saved on a board, or by a firmware, that had one
        }
        if (!s_amateur_mask || !tracker_has_amateur()) {
            tmp.amateur = 0; // the same for the amateur lanes and their upload
        }
        if (valid(&tmp)) {
            s_cfg = tmp;
            if (tmp.dest != s_dest) {
                // The switches were set for another server (a build for a
                // stand-in server, then this one, or the other way round).
                // Consent is for one destination: everything that sends, and
                // the position that would be sent, starts off again. The
                // texts stay. Nothing is ever switched on here.
                s_cfg.upload = s_cfg.listener = s_cfg.gps = s_cfg.amateur = 0;
                s_cfg.lat = s_cfg.lon = NAN;
                s_cfg.alt = 0;
                s_cfg.dest = s_dest;
                ESP_LOGW(TAG, "settings were saved for another server: upload (amateur payloads too), station record, "
                              "GPS and position are off");
            }
        }
    }
    nvs_close(h);
}

esp_err_t save(const sondehub_config_t *c)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("foxnode", NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(h, "shub", c, sizeof(*c));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

// The library's settings from the node's. The station's position is the
// GNSS receiver's (the apps' "GPS" source) or the one typed in ("manual").
sh::Station station_of(const sondehub_config_t &c)
{
    sh::Station s = sh::defaults_p4();
    sh::set_text(s.callsign, c.callsign);
    sh::set_text(s.radio, c.radio);
    sh::set_text(s.antenna, c.antenna);
    sh::set_text(s.contact_email, c.email);
    s.listener_source = c.gps ? sh::ListenerSource::Gps : sh::ListenerSource::Manual;
    s.manual_lat = has_position(&c) ? c.lat : NAN;
    s.manual_lon = has_position(&c) ? c.lon : NAN;
    s.manual_alt = has_position(&c) ? c.alt : 0.0;
    s.listener_enabled = c.listener != 0;
    sh::set_upload_enabled(&s, c.upload != 0);
    sh::enforce_callsign_rule(&s);
    return s;
}

// ---------------------------------------------------------------- frames

sh::SondeType type_of(uint8_t t)
{
#ifdef SONDE_DECODERS_AFSK
    // Newer than the library's own table: the iMet and SRS-C50 lanes. An iMet
    // whose model is not decided, and the C50, are never uploadable there.
    switch (t) {
    case SONDE_TYPE_IMET: return sh::SondeType::IMET;
    case SONDE_TYPE_IMET1: return sh::SondeType::IMET1;
    case SONDE_TYPE_SRSC50: return sh::SondeType::C50;
    default: break;
    }
#endif
    return sh::type_from_libsonde(t);
}

// The decoder task: copy and return.
void on_frame(const tracker_frame_t *f, void *user)
{
    (void)user;
    if (!s_handoff || xQueueSend(s_handoff, f, 0) != pdTRUE) {
        s_handoff_dropped = s_handoff_dropped + 1;
    }
}

void count_skip(Snap &sn, const char *reason)
{
    sn.last_reason = reason;
    if (!reason) {
        return;
    }
    for (Skip &k : sn.skips) {
        if (k.reason == reason || (k.reason && !strcmp(k.reason, reason))) {
            ++k.count;
            return;
        }
        if (!k.reason) {
            k.reason = reason; // the library's reasons are string constants
            k.count = 1;
            return;
        }
    }
}

// ------------------------------------------------------------------ HTTP

struct Resp {
    int status = 0;
    int retry_after = -1;
    size_t body_len = 0;
    bool truncated = false;
    uint32_t ms = 0;
    char err[96] = {0};
};

esp_err_t on_http(esp_http_client_event_t *ev)
{
    if (ev->event_id == HTTP_EVENT_ON_HEADER && ev->header_key && ev->header_value &&
        !strcasecmp(ev->header_key, "Retry-After")) {
        Resp *r = static_cast<Resp *>(ev->user_data);
        int v = 0;
        bool ok = ev->header_value[0] != 0;
        for (const char *p = ev->header_value; *p && ok; ++p) {
            if (*p < '0' || *p > '9') {
                ok = false;
            } else if (v < 100000000) {
                v = v * 10 + (*p - '0');
            }
        }
        r->retry_after = ok ? v : -1;
    }
    return ESP_OK;
}

// One request, one connection (as SondeFox's device firmware does it).
// false: no answer (rs->err says why).
bool http_put(const char *path, const void *body, size_t len, bool telemetry, int64_t now_ms, Resp *rs)
{
    const int64_t t0 = esp_timer_get_time();
    *rs = Resp();
    char url[160];
    snprintf(url, sizeof(url), "%s%s", s_base, path);
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.method = HTTP_METHOD_PUT;
    cfg.timeout_ms = (int)sh::kTotalTimeoutMs;
    cfg.event_handler = on_http;
    cfg.user_data = rs;
    cfg.user_agent = s_ua;
    cfg.keep_alive_enable = false;
    cfg.disable_auto_redirect = true;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 1024;
    cfg.addr_type = HTTP_ADDR_TYPE_INET;
    struct ifreq ifr = {};
    if (s_url.https) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach; // the server is always authenticated
        // Out through the uplink and nothing else, whatever the routes say.
        const char *ifn = net_uplink_ifname();
        if (!ifn) {
            snprintf(rs->err, sizeof(rs->err), "no uplink");
            return false;
        }
        snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifn);
        cfg.if_name = &ifr;
    }
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        snprintf(rs->err, sizeof(rs->err), "no memory for the request");
        return false;
    }
    esp_http_client_set_header(c, "Content-Type", "application/json");
    char date[sh::kHttpDateMax];
    if (telemetry) {
        // The apps' telemetry request: a gzip bundle with the time it was sent.
        sh::http_date(now_ms, date, sizeof(date));
        esp_http_client_set_header(c, "Content-Encoding", "gzip");
        esp_http_client_set_header(c, "Date", date);
    }
    bool ok = true;
    esp_err_t e = esp_http_client_open(c, (int)len);
    if (e != ESP_OK) {
        ok = false;
        snprintf(rs->err, sizeof(rs->err), "connect: %s", esp_err_to_name(e));
    }
    for (size_t off = 0; ok && off < len;) {
        const int w = esp_http_client_write(c, static_cast<const char *>(body) + off, (int)(len - off));
        if (w <= 0) {
            ok = false;
            snprintf(rs->err, sizeof(rs->err), "send failed after %u bytes", (unsigned)off);
        } else {
            off += (size_t)w;
        }
    }
    if (ok) {
        if (esp_http_client_fetch_headers(c) < 0) {
            ok = false;
            snprintf(rs->err, sizeof(rs->err), "no answer");
        } else {
            rs->status = esp_http_client_get_status_code(c);
            char spill[256];
            for (;;) {
                const size_t room = kRespCap - rs->body_len;
                const int r = esp_http_client_read(c, room ? s_resp + rs->body_len : spill,
                                                   (int)(room ? room : sizeof(spill)));
                if (r <= 0) {
                    break;
                }
                if (room) {
                    rs->body_len += (size_t)r;
                } else {
                    rs->truncated = true;
                }
            }
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    rs->ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    if (!ok) {
        ESP_LOGW(TAG, "PUT %s failed: %s", path, rs->err);
    }
    return ok;
}

sh::Outcome outcome_of(bool answered, const Resp &rs, int64_t entries)
{
    if (!answered || rs.status <= 0) {
        return sh::map_transport_error(rs.err[0] ? rs.err : "no answer");
    }
    char ra[16];
    const char *retry_after = nullptr;
    if (rs.retry_after >= 0) {
        snprintf(ra, sizeof(ra), "%d", rs.retry_after);
        retry_after = ra;
    }
    return sh::map_http_response(rs.status, retry_after, s_resp, rs.body_len, !rs.truncated, entries);
}

// Somewhere to send to: the stand-in server is on the node's own networks,
// SondeHub is behind the uplink.
bool route_ready() { return kMock || net_uplink_up(); }

// The station's own position right now, as the library takes it: the GNSS
// fix with the time it was observed, or the typed-in one (a setting: reading
// it now is the observation). False: there is none.
bool own_fix(const sondehub_config_t &cfg, int64_t now_ms, sh::ReceiverFix *fix)
{
    if (cfg.gps) {
        double lat, lon, alt;
        int64_t age;
        if (!gnss_fix(&lat, &lon, &alt, &age) || !isfinite(alt)) {
            return false;
        }
        fix->lat_deg = lat;
        fix->lon_deg = lon;
        fix->alt_m = alt;
        fix->observed_ms = now_ms - age;
        return true;
    }
    if (!has_position(&cfg)) {
        return false;
    }
    fix->lat_deg = cfg.lat;
    fix->lon_deg = cfg.lon;
    fix->alt_m = cfg.alt;
    fix->observed_ms = now_ms;
    return true;
}

// The way to the server and nothing more: TCP, the TLS handshake with the
// certificate checked, and away again. Nothing is requested or sent.
void link_test(Snap &sn)
{
    const int64_t t0 = esp_timer_get_time();
    sn.test_err[0] = 0;
    esp_tls_cfg_t cfg = {};
    cfg.timeout_ms = (int)sh::kConnectTimeoutMs;
    cfg.addr_family = ESP_TLS_AF_INET;
    struct ifreq ifr = {};
    bool ok = true;
    if (s_url.https) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        const char *ifn = net_uplink_ifname();
        if (!ifn) {
            snprintf(sn.test_err, sizeof(sn.test_err), "no uplink");
            ok = false;
        } else {
            snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifn);
            cfg.if_name = &ifr;
        }
    } else {
        cfg.is_plain_tcp = true;
    }
    if (ok) {
        esp_tls_t *tls = esp_tls_init();
        const int port = s_url.port ? s_url.port : s_url.https ? 443 : 80;
        ok = tls && esp_tls_conn_new_sync(s_url.host, (int)strlen(s_url.host), port, &cfg, tls) == 1;
        if (!ok) {
            int code = 0, flags = 0;
            esp_tls_error_handle_t h = nullptr;
            esp_err_t e = ESP_FAIL;
            if (tls && esp_tls_get_error_handle(tls, &h) == ESP_OK) {
                e = esp_tls_get_and_clear_last_error(h, &code, &flags);
            }
            // esp-tls keeps mbedTLS's (negative) code as a positive number.
            snprintf(sn.test_err, sizeof(sn.test_err), "%s, tls -0x%04x, cert 0x%x", esp_err_to_name(e),
                     (unsigned)code, (unsigned)flags);
        }
        if (tls) {
            esp_tls_conn_destroy(tls);
        }
    }
    sn.test = ok ? 2 : 3;
    sn.test_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    sn.test_heap_min = (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    ESP_LOGI(TAG, "connection test to %s: %s in %lu ms%s%s", s_url.host, ok ? "ok" : "FAILED", (unsigned long)sn.test_ms,
             ok ? "" : ": ", sn.test_err);
}

// ------------------------------------------------------------ the bundle

// A Sink over a byte buffer (the gzip output).
class ByteSink final : public sh::Sink {
public:
    ByteSink(uint8_t *buf, size_t cap) : buf_(buf), cap_(cap) {}
    void write(const char *data, size_t n) override
    {
        if (n > cap_ - len_) {
            overflow_ = true;
            n = cap_ - len_;
        }
        memcpy(buf_ + len_, data, n);
        len_ += n;
    }
    size_t size() const { return len_; }
    bool overflow() const { return overflow_; }

private:
    uint8_t *buf_;
    size_t cap_;
    size_t len_ = 0;
    bool overflow_ = false;
};

// The service the library wants the next request to go to, where to, and
// whether it is being held back.
int api_in_flight()
{
#ifdef FOXNODE_SONDEHUB_AMATEUR
    return static_cast<int>(s_queue->inflight_endpoint());
#else
    return SONDEHUB_API_SONDES;
#endif
}

const char *api_path(int api)
{
#ifdef FOXNODE_SONDEHUB_AMATEUR
    return sh::telemetry_path(static_cast<sh::Endpoint>(api));
#else
    (void)api;
    return sh::kPathTelemetry;
#endif
}

// Until when a service asked not to be called again (a 429, or the back-off
// after an error): 0 for none.
int64_t api_hold_until(int api)
{
#ifdef FOXNODE_SONDEHUB_AMATEUR
    const sh::Endpoint e = static_cast<sh::Endpoint>(api);
    const int64_t a = s_queue->throttle_until_ms(e), b = s_queue->retry_until_ms(e);
#else
    const int64_t a = api == SONDEHUB_API_SONDES ? s_queue->throttle_until_ms() : 0;
    const int64_t b = api == SONDEHUB_API_SONDES ? s_queue->retry_until_ms() : 0;
#endif
    return a > b ? a : b;
}

// Everything waiting goes (a switch was turned off). The library forgets its
// waits with the frames, but the servers' "not before" still stands: it is
// kept here, and no bundle goes out before it.
int64_t s_hold_until;
void drop_queue()
{
    for (int i = 0; i < kApis; ++i) {
        const int64_t h = api_hold_until(i);
        if (h > s_hold_until) {
            s_hold_until = h;
        }
    }
    s_queue->clear();
}

bool api_held(int api, int64_t now_ms)
{
#ifdef FOXNODE_SONDEHUB_AMATEUR
    return s_queue->held(static_cast<sh::Endpoint>(api), now_ms);
#else
    return api == SONDEHUB_API_SONDES && s_queue->held(now_ms);
#endif
}

// One request: the frames in flight for one service. Always ends in
// complete(), which settles exactly those frames.
void send_request(int api, const sh::Station &st, const sh::ReceiverFix *fix, int64_t now_ms, Snap &sn)
{
    // The JSON first, in the clear (it is also what the status page can
    // show), then the same bytes as a gzip member.
    lock();
    sh::BufferSink raw(s_raw[api], kRawCap);
    const size_t entries = s_queue->write_batch(s_id, st, fix, now_ms, raw);
    const bool fits = !raw.overflow();
    s_raw_len[api] = entries && fits ? raw.size() : 0;
    unlock();
    if (entries == 0) {
        s_queue->complete(sh::outcome_skipped(), now_ms);
        return;
    }
    ByteSink gz(s_gz, kGzCap);
    sh::GzipWriter w(*s_deflater, gz);
    bool gz_ok = fits && w.begin();
    if (gz_ok) {
        w.write(s_raw[api], raw.size());
        gz_ok = w.finish() && !gz.overflow();
    }
    if (!gz_ok) {
        // Not to be tried again: the same frames would not fit the next time
        // either. As a refusal (not a network error) the library drops them.
        ++sn.too_large;
        sh::Outcome o = sh::map_transport_error("bundle larger than the buffer");
        o.code = 413;
        s_queue->complete(o, now_ms);
        return;
    }
    Resp rs;
    const bool answered = http_put(api_path(api), s_gz, gz.size(), true, now_ms, &rs);
    const sh::Outcome o = outcome_of(answered, rs, (int64_t)entries);
    s_queue->complete(o, now_ms);
    Api &a = sn.api[api];
    ++a.requests;
    if (o.kind == sh::Outcome::Kind::Success) {
        a.uploaded += (uint32_t)entries;
    }
    a.last_http = answered ? rs.status : 0;
    a.last_entries = (uint32_t)entries;
    a.last_raw = (uint32_t)raw.size();
    a.last_gz = (uint32_t)gz.size();
    a.last_ms = rs.ms;
    a.last_sent_ms = now_ms;
    if (o.kind != sh::Outcome::Kind::Success) {
        ESP_LOGW(TAG, "bundle of %u to %s: %s", (unsigned)entries, api_path(api), o.message[0] ? o.message : "not stored");
    }
}

void send_bundle(const sh::Station &st, const sondehub_config_t &cfg, uint32_t gen, int64_t now_ms, Snap &sn)
{
    if (now_ms < s_hold_until || s_queue->begin_flush(now_ms) == 0) {
        return;
    }
    sh::ReceiverFix fix;
    const bool pos = own_fix(cfg, now_ms, &fix);
    // One request per service with frames in flight, each stamped with the
    // time it goes out (the first may have taken a while).
    for (int i = 0; s_queue->inflight_count() > 0; ++i) {
        if (i >= kApis) {
            ESP_LOGE(TAG, "%u frames still in flight after %d requests", (unsigned)s_queue->inflight_count(), i);
            break;
        }
        if (s_cfg_gen != gen) {
            // The settings changed while a request was out: nothing more
            // goes out on the old ones. What is still in flight stays there;
            // the task looks at the settings next (a switch turned off drops
            // it), and the next flush sends what is left under the new ones.
            break;
        }
        int64_t t = i ? net_clock_ms() : now_ms;
        if (t <= 0) {
            t = now_ms;
        }
        send_request(api_in_flight(), st, pos ? &fix : nullptr, t, sn);
    }
}

// ----------------------------------------------------- Horus payload names

// Fetch the pinned list and hand it to the tracker. Nothing of the node's
// goes out but the request for a public file.
bool fetch_names(char *err, size_t cap)
{
    err[0] = 0;
    const char *ifn = net_uplink_ifname();
    if (!ifn) {
        snprintf(err, cap, "no uplink");
        return false;
    }
    char *buf = static_cast<char *>(
        heap_caps_malloc_prefer(kNamesBytes + 1, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT));
    if (!buf) {
        snprintf(err, cap, "no memory");
        return false;
    }
    struct ifreq ifr = {};
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifn);
    esp_http_client_config_t cfg = {};
    cfg.url = kNamesUrl;
    cfg.method = HTTP_METHOD_GET;
    cfg.timeout_ms = (int)sh::kTotalTimeoutMs;
    cfg.keep_alive_enable = false;
    cfg.disable_auto_redirect = true;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 1024;
    cfg.addr_type = HTTP_ADDR_TYPE_INET;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.if_name = &ifr;
    size_t got = 0;
    int status = 0;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        snprintf(err, cap, "no memory for the request");
    } else {
        const esp_err_t e = esp_http_client_open(c, 0);
        if (e != ESP_OK) {
            snprintf(err, cap, "connect: %s", esp_err_to_name(e));
        } else if (esp_http_client_fetch_headers(c) < 0) {
            snprintf(err, cap, "no answer");
        } else {
            status = esp_http_client_get_status_code(c);
            // One byte more than expected is read, to tell a longer file.
            while (status == 200 && got < kNamesBytes + 1) {
                const int r = esp_http_client_read(c, buf + got, (int)(kNamesBytes + 1 - got));
                if (r <= 0) {
                    break;
                }
                got += (size_t)r;
            }
        }
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
    }
    bool ok = false;
    if (!err[0]) {
        uint8_t md[32];
        char hex[65] = {0};
        if (status != 200) {
            snprintf(err, cap, "HTTP %d", status);
        } else if (got != kNamesBytes || mbedtls_sha256(reinterpret_cast<const unsigned char *>(buf), got, md, 0) != 0) {
            snprintf(err, cap, "not the expected file (%u bytes)", (unsigned)got);
        } else {
            for (int i = 0; i < 32; ++i) {
                snprintf(hex + 2 * i, 3, "%02x", md[i]);
            }
            if (strcmp(hex, kNamesSha256)) {
                snprintf(err, cap, "not the expected file (checksum)");
            } else if (tracker_set_horus_ids(buf, got) != ESP_OK) {
                snprintf(err, cap, "no memory for the list");
            } else {
                ok = true;
            }
        }
    }
    heap_caps_free(buf);
    if (ok) {
        ESP_LOGI(TAG, "Horus payload names loaded (%u bytes)", (unsigned)got);
    } else {
        ESP_LOGW(TAG, "Horus payload names not loaded: %s", err);
    }
    return ok;
}

void listener_tick(const sh::Station &st, const sondehub_config_t &cfg, int64_t now_ms, bool may_send, Snap &sn)
{
    if (!st.listener_enabled) {
        return;
    }
    if (!st.upload_enabled) {
        // Paused by the master switch: the state machine sees its toggle off
        // and forgets what it sent, so switching upload back on announces
        // the station again.
        sh::Station off = st;
        off.listener_enabled = false;
        s_listener->tick(off, nullptr, now_ms, nullptr);
        return;
    }
    sh::ReceiverFix fix;
    const bool pos = cfg.gps && own_fix(cfg, now_ms, &fix); // the typed-in one travels in `st`
    sh::StationPositionUploader::Send send;
    if (!s_listener->tick(st, pos ? &fix : nullptr, now_ms, &send)) {
        return;
    }
    if (!may_send || !sh::listener_upload_allowed(st, send.lat, send.lon, send.alt, send.observed_ms, now_ms)) {
        s_listener->on_result(sh::outcome_skipped());
        return;
    }
    char doc[640];
    sh::BufferSink out(doc, sizeof(doc));
    if (!sh::build_listener_entry(s_id, st, send.lat, send.lon, send.alt, send.mobile, out) || out.overflow()) {
        s_listener->on_result(sh::outcome_skipped());
        return;
    }
    Resp rs;
    const bool answered = http_put(sh::kPathListeners, doc, out.size(), false, now_ms, &rs);
    const sh::Outcome o = outcome_of(answered, rs, 1);
    ++sn.listener_puts;
    sn.listener_http = answered ? rs.status : 0;
    if (o.kind == sh::Outcome::Kind::Success) {
        ++sn.listener_ok;
    }
    s_listener->on_result(o);
}

// ------------------------------------------------------------------ task

void upload_task(void *arg)
{
    (void)arg;
    uint32_t seen_gen = 0;
    sondehub_config_t cfg;
    sh::Station st;
    int64_t next_flush = 0, next_listener = 0;
    int64_t names_next = 0; // esp_timer time of the next try for the Horus payload names
    Snap sn;
    for (;;) {
        if (s_cfg_gen != seen_gen) {
            lock();
            seen_gen = s_cfg_gen;
            cfg = s_cfg;
            const bool revoked = s_revoked;
            s_revoked = false;
            unlock();
            st = station_of(cfg);
            gnss_set_enabled(cfg.gps != 0);
            if (revoked) {
                // Upload, or the upload of amateur payloads, was switched off
                // (perhaps on again since): what was waiting was admitted
                // under the old settings and goes.
                drop_queue();
            }
        }
        const int64_t now_ms = net_clock_ms(); // 0: the node does not know the time
        const int64_t mono = esp_timer_get_time();

        // Every frame the tracker decoded since the last step.
        tracker_frame_t tf;
        while (xQueueReceive(s_handoff, &tf, 0) == pdTRUE) {
            sh::Frame f;
            f.type = type_of(tf.type);
            sh::set_text(f.serial, tf.serial);
            sh::set_text(f.subtype, tf.subtype);
            f.crc_ok = true; // the tracker passes on nothing else
            f.serial_confirmed = (tf.flags & TRACKER_FRAME_SERIAL_CONFIRMED) != 0;
            f.position_epoch_complete = (tf.flags & TRACKER_FRAME_EPOCH_COMPLETE) != 0;
            f.synthetic = (tf.flags & TRACKER_FRAME_REPLAY) != 0;
            f.sonde_utc_ms = tf.sonde_utc_ms;
            // Received when it was decoded, on the node's clock; no clock, no
            // receive time, and the gate holds the frame back.
            f.rx_utc_ms = now_ms > 0 ? now_ms - (mono - tf.rx_mono_us) / 1000 : 0;
            const bool amateur = sh::is_amateur(f.type);
            if (f.synthetic && kMock && f.rx_utc_ms > 0 && !amateur) {
                // A recording's frames carry the day they were recorded. For
                // the stand-in server they are given the time they were
                // replayed, or the gate would hold every one of them back.
                // (Not an amateur payload's: its entry is built from the
                // original packet, and must carry that packet's time.)
                f.sonde_utc_ms = f.rx_utc_ms - f.rx_utc_ms % 1000;
            }
            f.lat_deg = tf.lat_deg;
            f.lon_deg = tf.lon_deg;
            f.alt_m = tf.alt_m;
            f.speed_mps = tf.speed_mps;
            f.heading_deg = tf.heading_deg;
            f.climb_mps = tf.climb_mps;
            f.temp_c = tf.temp_c;
            f.humidity_pct = tf.rh_pct;
            f.pressure_hpa = tf.press_hpa;
            f.battery_v = tf.batt_v;
            f.sats = tf.sats;
            f.frame_counter = tf.frame_counter;
            f.freq_hz = tf.freq_hz;
            f.snr_db = NAN; // the node measures no in-band C/N
            f.has_burst_timer = (tf.flags & TRACKER_FRAME_BURST_TIMER) != 0;
            f.burst_timer = tf.burst_timer;
#ifdef FOXNODE_SONDEHUB_AMATEUR
            if (amateur) {
                // The callsign in full and the checksummed original: the
                // library builds the entry from that original, verified again.
                // False (a callsign too long for it, no original): the frame
                // is offered all the same, and its gate holds it back.
                sh::set_amateur_fields(&f, tf.payload_callsign, tf.payload_id, tf.baud_rate, tf.raw_hex);
            }
#endif
            // The record takes every frame, amateur payloads too, as if
            // upload were on (sondehub_record.h).
            foxnode_record::offer(st, f, now_ms);
            ++sn.offered;
            if (f.synthetic) {
                ++sn.replayed;
            }
            if (amateur && !cfg.amateur) {
                count_skip(sn, kReasonAmateurOff); // not asked for: it stays on the node
                continue;
            }
            if (!f.synthetic || kMock) {
                s_listener->on_sonde_seen(f.serial, f.type);
            }
            count_skip(sn, s_queue->on_telemetry(st, f, now_ms).reason);
        }

        if (s_test_req) {
            lock(); // the request and "running" change hands together
            s_test_req = false;
            sn.test = 1;
            s_snap = sn;
            unlock();
            link_test(sn);
            continue; // that took a while: settings and the clock are read again first
        }
        // The names of Horus v1/v2 payload numbers: wanted once amateur
        // payloads are to be uploaded and the Horus lane is listening.
        if (kHaveAmateur && sn.names != 2 && cfg.upload && cfg.amateur && net_uplink_up() && mono >= names_next) {
            tracker_config_t tc;
            tracker_get_config(&tc);
            if (tc.enabled && (tc.amateur & TRACKER_AMATEUR_HORUS)) {
                names_next = mono + kNamesRetryUs;
                lock();
                sn.names = 1;
                s_snap = sn;
                unlock();
                sn.names = fetch_names(sn.names_err, sizeof(sn.names_err)) ? 2 : 3;
                continue; // as after a connection test
            }
        }
        const bool possible = !strcmp(s_policy, "ok");
        const bool want = st.upload_enabled || st.listener_enabled;
        if (possible && want && now_ms > 0) {
            // The apps' flusher: a fixed 15 s cadence.
            if (next_flush == 0 || next_flush > now_ms + kFlushMs) { // also: the clock was set back
                next_flush = now_ms + kFlushMs;
            }
            if (next_listener > now_ms + kListenerMs) {
                next_listener = now_ms + kListenerMs;
            }
            if (now_ms >= next_flush) {
                next_flush += kFlushMs;
                if (next_flush <= now_ms) {
                    next_flush = now_ms + kFlushMs;
                }
                if (st.upload_enabled && route_ready()) {
                    send_bundle(st, cfg, seen_gen, now_ms, sn);
                }
            }
            if (next_listener == 0 || now_ms >= next_listener) {
                next_listener = now_ms + kListenerMs;
                listener_tick(st, cfg, now_ms, route_ready(), sn);
            }
        } else {
            next_flush = 0; // the cadence starts over when it can run again
        }

        {
            sh::ReceiverFix rfix;
            const bool rpos = now_ms > 0 && own_fix(cfg, now_ms, &rfix);
            foxnode_record::tick(st, rpos ? &rfix : nullptr, now_ms);
        }
        sn.up = s_queue->status();
        sn.pending = s_queue->pending_count();
        sn.inflight = s_queue->inflight_count();
        sn.held = now_ms > 0 && (s_queue->held(now_ms) || now_ms < s_hold_until);
        for (int i = 0; i < kApis; ++i) {
            sn.api[i].held = now_ms > 0 && api_held(i, now_ms);
        }
        sn.state = !possible ? s_policy
                   : !sh::callsign_valid(st.callsign) ? "no-callsign"
                   : !st.upload_enabled ? "off"
                   : now_ms <= 0 ? "no-clock"
                   : !route_ready() ? "no-uplink"
                   : sn.held ? "backoff"
                             : "ready";
        sn.stack_free = (uint32_t)uxTaskGetStackHighWaterMark(nullptr);
        lock();
        s_snap = sn;
        unlock();
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

template <typename T, typename... A> T *psram_new(const A &...args)
{
    void *p = heap_caps_calloc_prefer(1, sizeof(T), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                      MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return p ? new (p) T(args...) : nullptr;
}

// Appending printf that never overruns and keeps the string terminated.
struct Out {
    char *p;
    size_t cap;
    size_t len;
    void add(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
    {
        if (len + 1 >= cap) {
            return;
        }
        va_list ap;
        va_start(ap, fmt);
        const int n = vsnprintf(p + len, cap - len, fmt, ap);
        va_end(ap);
        if (n > 0) {
            len = (size_t)n < cap - len ? len + (size_t)n : cap - 1;
        }
    }
    // A JSON string, quotes included.
    void str(const char *s)
    {
        add("\"");
        for (; *s; ++s) {
            const unsigned char c = (unsigned char)*s;
            if (c == '"' || c == '\\') {
                add("\\%c", c);
            } else if (c < 0x20 || c > 0x7e) {
                add("\\u%04x", c);
            } else {
                add("%c", c);
            }
        }
        add("\"");
    }
    void num(double v, int prec)
    {
        if (isfinite(v)) {
            add("%.*f", prec, v);
        } else {
            add("null");
        }
    }
};

bool parse_double(const char *v, double lo, double hi, double *out)
{
    // A decimal comma is what half the world's keypads give.
    char b[32];
    if (strlen(v) >= sizeof(b)) {
        return false;
    }
    strcpy(b, v);
    if (char *comma = strchr(b, ',')) {
        *comma = '.';
    }
    char *end = nullptr;
    const double d = strtod(b, &end);
    if (end == b || *end || !isfinite(d) || d < lo || d > hi) {
        return false;
    }
    *out = d;
    return true;
}

} // namespace

// ------------------------------------------------------------- public API

extern "C" bool sondehub_built(void) { return true; }
extern "C" bool sondehub_running(void) { return s_mu && s_task; }

extern "C" esp_err_t sondehub_start(void)
{
    // Who is speaking, and to where. Any of them can rule uploading out for
    // this build.
    if (kName[0]) {
        sh::set_text(s_id.software_name, kName);
    } else if (kMock) {
        sh::set_text(s_id.software_name, "SondeFox-Node");
    } else {
        s_policy = "no-agreed-name";
    }
    if (sh::semver_valid(kVersion)) {
        sh::set_text(s_id.software_version, kVersion);
    } else if (kMock) {
        sh::set_text(s_id.software_version, "0.0.0");
    } else if (!strcmp(s_policy, "ok")) {
        s_policy = "no-release-version";
    }
    sh::user_agent(s_id, BOARD_NAME, s_ua, sizeof(s_ua));
    char mock_host[sh::kUrlHostMax] = {0};
    if (kMock) {
        snprintf(s_base, sizeof(s_base), "http://%s", kMockHostPort);
        snprintf(mock_host, sizeof(mock_host), "%s", kMockHostPort);
        mock_host[strcspn(mock_host, ":")] = 0;
    } else {
        snprintf(s_base, sizeof(s_base), "%s", sh::kProductionBaseUrl);
    }
    sh::UrlPolicy pol;
    pol.allow_insecure_dev = kMock;
    pol.insecure_host = mock_host;
    const sh::UrlVerdict v = sh::check_base_url(s_base, pol, &s_url);
    if (v != sh::UrlVerdict::Ok) {
        ESP_LOGE(TAG, "upload address refused: %s", sh::url_verdict_name(v));
        s_policy = "bad-address";
    }
    // The settings remember which server they were made for (FNV-1a of its
    // address): load() needs it.
    s_dest = 2166136261u;
    for (const char *p = s_base; *p; ++p) {
        s_dest = (s_dest ^ (uint8_t)*p) * 16777619u;
    }
    s_mu = xSemaphoreCreateMutex();

    // The library's device defaults (retries as SondeHub's API asks). Frames
    // from a recording are refused everywhere but in a build for a stand-in
    // server, which has no other way to be tried without a sonde on the air.
    sh::QueueConfig qc;
    qc.allow_synthetic = kMock;
    if (kTypes[0]) {
        uint32_t mask = 0;
        char names[160];
        snprintf(names, sizeof(names), "%s", kTypes);
        for (char *save = nullptr, *t = strtok_r(names, ", ", &save); t; t = strtok_r(nullptr, ", ", &save)) {
            sh::SondeType ty;
            if (sh::type_from_name(t, &ty)) {
                mask |= sh::type_bit(ty);
            } else {
                ESP_LOGE(TAG, "FOXNODE_SONDEHUB_TYPES: no such type \"%s\"", t);
            }
        }
        qc.transmittable = mask; // an unknown name narrows, never widens
    }
#ifdef FOXNODE_SONDEHUB_AMATEUR
    // This file sends every request to the service the library names for it
    // (send_bundle), which is what the library asks of a caller before it
    // admits amateur payloads. The build's list of types narrows these too.
    qc.transmittable_amateur = kTypes[0] ? qc.transmittable : sh::transmittable_amateur_mask();
    s_amateur_mask = qc.transmittable_amateur & sh::transmittable_amateur_mask();
#endif
    load(); // after the types: a build that may upload no amateur type does not keep that switch
    s_queue = psram_new<Queue>(qc);
    s_listener = psram_new<sh::StationPositionUploader>();
    s_deflater = psram_new<sh::StaticStoredDeflater<4096>>();
    for (char *&raw : s_raw) {
        raw = static_cast<char *>(heap_caps_malloc(kRawCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    s_gz = static_cast<uint8_t *>(heap_caps_malloc(kGzCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    s_resp = static_cast<char *>(heap_caps_malloc(kRespCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    s_handoff = xQueueCreateWithCaps(kHandoff, sizeof(tracker_frame_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_mu || !s_queue || !s_listener || !s_deflater || !s_raw[0] || !s_raw[1] || !s_gz || !s_resp || !s_handoff) {
        ESP_LOGE(TAG, "no memory (needs PSRAM)");
        return ESP_ERR_NO_MEM;
    }
    // Beside the decoder, not on top of it: a TLS handshake is a burst of
    // CPU, and the decoder has a quarter of a second of signal buffered.
    tracker_config_t tc;
    tracker_get_config(&tc);
    const BaseType_t core = tc.core == 0 ? 1 : 0;
    // Its stack from PSRAM (it is there, or nothing above was): 12 KB that
    // internal RAM cannot spare on a board with a display. The task writes
    // nothing to flash, which a stack in PSRAM would forbid.
    if (xTaskCreatePinnedToCoreWithCaps(upload_task, "sondehub", kStack, nullptr, 2, &s_task, core,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    // The record of what would be uploaded: it needs a name and a version to
    // put in its entries even where this build has none to upload with, and
    // says so when it uses stand-ins.
    {
        sh::Identity rid = s_id;
        bool placeholder = false;
        if (!rid.software_name[0]) {
            sh::set_text(rid.software_name, "SondeFox-Node");
            placeholder = true;
        }
        if (!rid.software_version[0]) {
            // Not a release: the tree it was built from ("0.1.0-10-gc5a8423").
            const char *v = FOXNODE_BUILD_DESCRIBE[0] ? FOXNODE_BUILD_DESCRIBE : esp_app_get_description()->version;
            sh::set_text(rid.software_version, v[0] == 'v' ? v + 1 : v);
            placeholder = true;
        }
        if (foxnode_record::init(rid, placeholder, qc, core) != ESP_OK) {
            ESP_LOGE(TAG, "the SondeHub record is not available");
        }
    }
    tracker_set_frame_sink(on_frame, nullptr);
    ESP_LOGI(TAG, "%s %s -> %s%s, upload %s, callsign \"%s\"", s_id.software_name, s_id.software_version, s_base,
             kMock ? " (STAND-IN SERVER BUILD)" : "", s_cfg.upload ? "on" : "off", s_cfg.callsign);
    return ESP_OK;
}

extern "C" void sondehub_get_config(sondehub_config_t *out)
{
    if (!s_mu) {
        defaults(out); // not started (no tracker on this board): nothing saved is in force
        return;
    }
    lock();
    *out = s_cfg;
    unlock();
}

extern "C" esp_err_t sondehub_edit(sondehub_config_t *c, const char *key, const char *value)
{
    struct {
        const char *key;
        char *field;
        size_t cap;
    } const texts[] = {
        {"callsign", c->callsign, sizeof(c->callsign)},
        {"radio", c->radio, sizeof(c->radio)},
        {"antenna", c->antenna, sizeof(c->antenna)},
        {"email", c->email, sizeof(c->email)},
    };
    for (const auto &t : texts) {
        if (!strcmp(key, t.key)) {
            // Leading and trailing spaces are typing accidents.
            while (*value == ' ') {
                ++value;
            }
            size_t n = strlen(value);
            while (n && value[n - 1] == ' ') {
                --n;
            }
            if (n >= t.cap) {
                return ESP_ERR_INVALID_ARG;
            }
            memset(t.field, 0, t.cap);
            memcpy(t.field, value, n);
            return text_ok(t.field, t.cap) ? ESP_OK : ESP_ERR_INVALID_ARG;
        }
    }
    if (!strcmp(key, "upload") || !strcmp(key, "listener") || !strcmp(key, "gps") || !strcmp(key, "amateur")) {
        if ((value[0] != '0' && value[0] != '1') || value[1]) {
            return ESP_ERR_INVALID_ARG;
        }
        if (key[0] == 'g' && value[0] == '1' && !gnss_built()) {
            return ESP_ERR_INVALID_ARG; // no GNSS on this board
        }
        if (key[0] == 'a' && value[0] == '1' && !(s_amateur_mask && tracker_has_amateur())) {
            return ESP_ERR_INVALID_ARG; // nothing in this firmware decodes or uploads them
        }
        (key[0] == 'u' ? c->upload : key[0] == 'l' ? c->listener : key[0] == 'g' ? c->gps : c->amateur) =
            (uint8_t)(value[0] - '0');
        return ESP_OK;
    }
    if (!strcmp(key, "lat") || !strcmp(key, "lon")) {
        double *d = key[1] == 'a' ? &c->lat : &c->lon;
        if (!value[0]) {
            *d = NAN;
            return ESP_OK;
        }
        return parse_double(value, key[1] == 'a' ? -90 : -180, key[1] == 'a' ? 90 : 180, d) ? ESP_OK
                                                                                            : ESP_ERR_INVALID_ARG;
    }
    if (!strcmp(key, "alt")) {
        if (!value[0]) {
            c->alt = 0;
            return ESP_OK;
        }
        return parse_double(value, -500, 9000, &c->alt) ? ESP_OK : ESP_ERR_INVALID_ARG;
    }
    return ESP_ERR_NOT_FOUND;
}

extern "C" esp_err_t sondehub_commit(const sondehub_config_t *in)
{
    if (!sondehub_running()) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    sondehub_config_t c = *in;
    c.dest = s_dest; // the switches are being set for this build's server
    if (isfinite(c.lat) != isfinite(c.lon)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!has_position(&c)) {
        c.lat = c.lon = NAN;
        c.alt = 0;
    }
    if (!valid(&c)) {
        return ESP_ERR_INVALID_ARG;
    }
    // The owner's rule in the apps: no upload of any kind without a callsign.
    if ((c.upload || c.listener) && !sh::callsign_valid(c.callsign)) {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    const bool changed = memcmp(&s_cfg, &c, sizeof(c)) != 0;
    unlock();
    if (!changed) {
        return ESP_OK;
    }
    const esp_err_t err = save(&c);
    if (err != ESP_OK) {
        return err;
    }
    lock();
    if ((s_cfg.upload && !c.upload) || (s_cfg.amateur && !c.amateur)) {
        s_revoked = true;
    }
    s_cfg = c;
    s_cfg_gen = s_cfg_gen + 1;
    unlock();
    ESP_LOGI(TAG, "upload %s, amateur payloads %s, station record %s, callsign \"%s\", position %s",
             c.upload ? "on" : "off", c.amateur ? "on" : "off", c.listener ? "on" : "off", c.callsign,
             c.gps ? "from GNSS" : has_position(&c) ? "set" : "not set");
    return ESP_OK;
}

extern "C" size_t sondehub_json(char *out, size_t cap)
{
    Out o = {out, cap, 0};
    if (cap) {
        out[0] = 0;
    }
    if (!s_mu || !s_task) {
        o.add("{\"built\":true,\"running\":false}");
        return o.len;
    }
    lock();
    const sondehub_config_t c = s_cfg;
    const Snap sn = s_snap;
    const bool test_pending = s_test_req; // asked for, not yet begun (the task may be mid-request)
    unlock();
    const int64_t now_ms = net_clock_ms();
    o.add("{\"built\":true,\"running\":true,\"state\":\"%s\",\"upload\":%d,\"listener\":%d,\"gps\":%d,"
          "\"amateur\":%d,\"has_gps\":%s,\"has_amateur\":%s,\"callsign\":",
          sn.state, c.upload, c.listener, c.gps, c.amateur, gnss_built() ? "true" : "false",
          s_amateur_mask && tracker_has_amateur() ? "true" : "false");
    o.str(c.callsign);
    o.add(",\"radio\":");
    o.str(c.radio);
    o.add(",\"antenna\":");
    o.str(c.antenna);
    o.add(",\"email\":");
    o.str(c.email);
    o.add(",\"lat\":");
    o.num(c.lat, 6);
    o.add(",\"lon\":");
    o.num(c.lon, 6);
    o.add(",\"alt\":");
    o.num(has_position(&c) ? c.alt : NAN, 1);
    o.add(",\"server\":");
    o.str(s_base);
    o.add(",\"mock\":%s,\"software_name\":", kMock ? "true" : "false");
    o.str(s_id.software_name);
    o.add(",\"software_version\":");
    o.str(s_id.software_version);
    o.add(",\"user_agent\":");
    o.str(s_ua);
    static const char *const clock_src[] = {"none", "sntp", "gps", "test"};
    o.add(",\"clock_ms\":%lld,\"clock\":\"%s\",\"uplink_up\":%s,", (long long)now_ms,
          clock_src[net_clock_source() & 3], net_uplink_up() ? "true" : "false");
    if (gnss_built()) {
        gnss_status_t g;
        gnss_status(&g);
        o.add("\"gnss\":{\"enabled\":%s,\"seen\":%s,\"fix\":%s,\"sats\":%d,\"fix_age_s\":", g.enabled ? "true" : "false",
              g.seen ? "true" : "false", g.valid ? "true" : "false", g.sats);
        o.num(g.fix_age_ms >= 0 ? (double)g.fix_age_ms / 1000.0 : NAN, 0);
        o.add(",\"lat\":");
        o.num(g.fix_age_ms >= 0 ? g.lat : NAN, 6);
        o.add(",\"lon\":");
        o.num(g.fix_age_ms >= 0 ? g.lon : NAN, 6);
        o.add(",\"alt\":");
        o.num(g.fix_age_ms >= 0 ? g.alt_msl : NAN, 1);
        o.add(",\"sentences\":%lu,\"checksum_errors\":%lu},", (unsigned long)g.sentences,
              (unsigned long)g.checksum_errors);
    }
    o.add("\"queue\":{\"pending\":%u,\"in_flight\":%u,\"capacity\":%u,\"handoff_dropped\":%lu},", (unsigned)sn.pending,
          (unsigned)sn.inflight, (unsigned)kQueueCap, (unsigned long)s_handoff_dropped);
    const sh::UploadStatus &u = sn.up;
    o.add("\"stats\":{\"offered\":%lu,\"from_recordings\":%lu,\"admitted\":%lu,\"skipped\":%lu,\"uploaded\":%lld,"
          "\"requests\":%lu,\"accepted_with_issues\":%lu,\"rejected\":%lu,\"expired\":%lu,\"retry_exhausted\":%lu,"
          "\"queue_overflow\":%lu,\"too_large\":%lu,\"throttled\":%s,\"held\":%s,",
          (unsigned long)sn.offered, (unsigned long)sn.replayed, (unsigned long)u.admitted, (unsigned long)u.skipped,
          (long long)u.telemetry_uploaded, (unsigned long)u.requests, (unsigned long)u.accepted_with_issues,
          (unsigned long)u.rejected, (unsigned long)u.expired, (unsigned long)u.retry_exhausted,
          (unsigned long)u.queue_overflow, (unsigned long)sn.too_large, u.throttled ? "true" : "false",
          sn.held ? "true" : "false");
    o.add("\"last_success_s\":");
    o.num(u.last_success_ms > 0 && now_ms > 0 ? (double)(now_ms - u.last_success_ms) / 1000.0 : NAN, 0);
    o.add(",\"last_attempt_s\":");
    o.num(u.last_attempt_ms > 0 && now_ms > 0 ? (double)(now_ms - u.last_attempt_ms) / 1000.0 : NAN, 0);
    o.add(",\"stack_free\":%lu},", (unsigned long)sn.stack_free);
    o.add("\"apis\":{");
    for (int i = 0; i < kApis; ++i) {
        const Api &a = sn.api[i];
        o.add("%s\"%s\":{\"requests\":%lu,\"uploaded\":%lu,\"http\":%d,\"entries\":%lu,\"json_bytes\":%lu,"
              "\"sent_bytes\":%lu,\"ms\":%lu,\"held\":%s,\"last_s\":",
              i ? "," : "", kApiName[i], (unsigned long)a.requests, (unsigned long)a.uploaded, a.last_http,
              (unsigned long)a.last_entries, (unsigned long)a.last_raw, (unsigned long)a.last_gz,
              (unsigned long)a.last_ms, a.held ? "true" : "false");
        o.num(a.last_sent_ms > 0 && now_ms > 0 ? (double)(now_ms - a.last_sent_ms) / 1000.0 : NAN, 0);
        o.add("}");
    }
    static const char *const names_state[] = {"none", "fetching", "loaded", "failed"};
    o.add("},\"horus_names\":{\"state\":\"%s\",\"error\":", names_state[sn.names & 3]);
    o.str(sn.names_err);
    o.add("},\"last\":{\"error\":");
    if (u.has_error) {
        o.str(u.last_error);
    } else {
        o.add("null");
    }
    o.add(",\"skip\":");
    if (sn.last_reason) {
        o.str(sn.last_reason);
    } else {
        o.add("null");
    }
    static const char *const test_state[] = {"none", "running", "ok", "failed"};
    o.add("},\"link_test\":{\"state\":\"%s\",\"ms\":%lu,\"internal_ram_low\":%lu,\"error\":",
          test_pending ? "running" : test_state[sn.test & 3],
          (unsigned long)sn.test_ms, (unsigned long)sn.test_heap_min);
    o.str(sn.test_err);
    o.add("},\"station\":{\"puts\":%lu,\"ok\":%lu,\"http\":%d},\"skips\":{", (unsigned long)sn.listener_puts,
          (unsigned long)sn.listener_ok, sn.listener_http);
    bool first = true;
    for (const Skip &k : sn.skips) {
        if (k.reason) {
            o.add("%s", first ? "" : ",");
            o.str(k.reason);
            o.add(":%lu", (unsigned long)k.count);
            first = false;
        }
    }
    o.add("}}");
    return o.len;
}

extern "C" size_t sondehub_last_batch(int api, char *out, size_t cap)
{
    if (cap) {
        out[0] = 0;
    }
    if (!s_mu || api < 0 || api >= kApis || !s_raw[api]) {
        return 0;
    }
    lock();
    const size_t n = s_raw_len[api];
    if (cap) {
        const size_t k = n < cap - 1 ? n : cap - 1;
        memcpy(out, s_raw[api], k);
        out[k] = 0;
    }
    unlock();
    return n;
}

extern "C" void sondehub_status(sondehub_status_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_mu || !s_task) {
        return;
    }
    lock();
    out->running = true;
    const char *st = s_snap.state;
    out->state = !s_cfg.upload ? SONDEHUB_ST_OFF
                 : !strcmp(st, "ready") ? SONDEHUB_ST_READY
                 : !strcmp(st, "backoff") ? SONDEHUB_ST_WAITING
                 : !strcmp(st, "no-uplink") ? SONDEHUB_ST_NO_UPLINK
                 : !strcmp(st, "no-clock") || !strcmp(st, "starting") ? SONDEHUB_ST_NO_CLOCK
                 : !strcmp(st, "no-callsign") ? SONDEHUB_ST_NO_CALLSIGN
                 : !strcmp(st, "off") ? SONDEHUB_ST_OFF
                                      : SONDEHUB_ST_BLOCKED; // the build's own reasons
    out->uploaded = (uint32_t)s_snap.up.telemetry_uploaded;
    out->waiting = (uint32_t)(s_snap.pending + s_snap.inflight);
    unlock();
}

extern "C" esp_err_t sondehub_link_test(void)
{
    if (!sondehub_running()) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_test_req = true;
    return ESP_OK;
}

extern "C" esp_err_t sondehub_test_clock(int64_t utc_ms)
{
    if (!kMock || utc_ms < 1704067200000ll) { // 2024-01-01: nothing earlier is a real "now"
        return kMock ? ESP_ERR_INVALID_ARG : ESP_ERR_NOT_SUPPORTED;
    }
    net_clock_set_for_test(utc_ms);
    return ESP_OK;
}

#ifndef FOXNODE_SONDEHUB_MOCK
extern "C" esp_err_t sondehub_selftest(char *tsv, size_t len, char *report, size_t cap)
{
    (void)tsv;
    (void)len;
    (void)report;
    (void)cap;
    return ESP_ERR_NOT_SUPPORTED; // sondehub_selftest.cpp is in test builds only
}
#endif
