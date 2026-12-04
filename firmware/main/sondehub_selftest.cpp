// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Builds for a stand-in server only (FOXNODE_SONDEHUB_MOCK): run SondeFox's
// golden vectors through this build of its uploader library, on the device.
// The vectors are exported from the phone apps' own code
// (testdata/golden/sondehub in a SondeFox or libsonde_app checkout, format
// described in libsonde_app's tests/sondehub_vectors.h, whose reader this
// uses); the library's host tests replay them on a desktop, and this replays
// them with the node's compiler, C library and floating point:
//   format.tsv   every number, timestamp and date as the apps print them
//   payload.tsv  whole telemetry entries and station records, byte for byte
//   gates.tsv    which frames are held back, and why
//   amateur.tsv  the same three questions for amateur payloads (Horus Binary,
//                RTTY): the callsign that may be sent, the entry, the gate
// The files are sent to POST /api/sondehub/vectors uncompressed. The node
// takes up to 3 MB at a time and amateur.tsv is 14 MB: it goes in pieces,
// each beginning with the file's V line, and the counts are added up.
#include "sondehub.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

#include "esp_heap_caps.h"
#include "sonde_app/sondehub.h"
#include "sondehub_vectors.h"

namespace sh = sonde_app::sondehub;
namespace vec = sondehub_vec;

namespace {

struct Tally {
    unsigned rows = 0, bad = 0;
};

// A frame of `cols` columns starting at `at`: amateur.tsv's rows carry six
// more than the others' (the payload fields and the original packet).
bool parse_any_frame(const std::vector<std::string> &c, size_t at, size_t cols, sh::Frame *f)
{
#ifdef FOXNODE_SONDEHUB_AMATEUR
    if (cols == vec::kFrameXCols) {
        return vec::parse_frame_x(c, at, f);
    }
#endif
    return cols == vec::kFrameCols && vec::parse_frame(c, at, f);
}

struct Report {
    char *p;
    size_t cap, len;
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
};

} // namespace

extern "C" esp_err_t sondehub_selftest(char *tsv, size_t len, char *report, size_t cap)
{
    const size_t buf_cap = 16384; // one entry
    char *buf = static_cast<char *>(heap_caps_malloc(buf_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) {
        return ESP_ERR_NO_MEM;
    }
    Tally fmt7, iso, date, gps, entry, listener, gate, callsign, unknown;
    unsigned first_bad = 0, line_no = 0;
    char first_kind = 0;
    sh::Identity id;
    for (size_t at = 0; at < len;) {
        char *nl = static_cast<char *>(memchr(tsv + at, '\n', len - at));
        const size_t n = nl ? (size_t)(nl - (tsv + at)) : len - at;
        const std::string line(tsv + at, n);
        at += n + 1;
        ++line_no;
        if (line.empty() || line[0] == '#') {
            continue;
        }
        const std::vector<std::string> c = vec::split_tabs(line);
        const std::string &k = c[0];
        bool ok = true;
        Tally *t = &unknown;
        if (c.size() == 3 && (k == "F" || k == "I" || k == "H" || k == "S")) {
            char got[sh::kFmt7Max];
            if (k == "F") {
                t = &fmt7;
                sh::fmt7(vec::f64(c[1]), got, sizeof(got));
            } else if (k == "I") {
                t = &iso;
                sh::iso_utc(vec::i64(c[1]), got, sizeof(got));
            } else if (k == "H") {
                t = &date;
                sh::http_date(vec::i64(c[1]), got, sizeof(got));
            } else {
                t = &gps;
                snprintf(got, sizeof(got), "%lld", (long long)sh::gps_frame_seconds(vec::i64(c[1])));
            }
            ok = c[2] == got;
        } else if (k == "V" && c.size() >= 3) {
            sh::set_text(id.software_name, c[1].c_str());
            sh::set_text(id.software_version, c[2].c_str());
            continue;
#ifdef FOXNODE_SONDEHUB_AMATEUR
        } else if (k == "A" && c.size() == 1 + vec::kFrameXCols + 2) {
            t = &callsign;
            sh::Frame f;
            ok = vec::parse_frame_x(c, 1, &f);
            if (ok) {
                char got[sh::kSerialMax];
                const bool has = sh::amateur_payload_callsign(f, got, sizeof(got));
                ok = has == (c[1 + vec::kFrameXCols] == "1") && (!has || vec::text(c[2 + vec::kFrameXCols]) == got);
            }
#endif
        } else if (k == "P" && c.size() >= 1 + vec::kStationCols + 5 + vec::kFrameCols + 1) {
            t = &entry;
            sh::Station s;
            sh::Frame f;
            const size_t rx_at = 1 + vec::kStationCols;
            const size_t cols = c.size() - (rx_at + 5) - 1; // of the frame: the entry is the last column
            ok = vec::parse_station(c, 1, &s) && parse_any_frame(c, rx_at + 5, cols, &f);
            if (ok) {
                const double rx[3] = {vec::f64(c[rx_at + 1]), vec::f64(c[rx_at + 2]), vec::f64(c[rx_at + 3])};
                sh::BufferSink out(buf, buf_cap);
                ok = sh::build_telemetry_entry(id, s, f, c[rx_at] == "1" ? rx : nullptr, vec::i64(c[rx_at + 4]), out) &&
                     !out.overflow() && vec::text(c[rx_at + 5 + cols]) == out.c_str();
            }
        } else if (k == "L" && c.size() >= 1 + vec::kStationCols + 5) {
            t = &listener;
            sh::Station s;
            const size_t a = 1 + vec::kStationCols;
            ok = vec::parse_station(c, 1, &s);
            if (ok) {
                sh::BufferSink out(buf, buf_cap);
                ok = sh::build_listener_entry(id, s, vec::f64(c[a]), vec::f64(c[a + 1]), vec::f64(c[a + 2]),
                                              c[a + 3] == "1", out) &&
                     vec::text(c[a + 4]) == out.c_str();
            }
        } else if (k == "G" && c.size() >= 1 + vec::kStationCols + 1 + vec::kFrameCols + 1) {
            t = &gate;
            sh::Station s;
            sh::Frame f;
            const size_t a = 1 + vec::kStationCols;
            const size_t cols = c.size() - (a + 1) - 1; // of the frame: the reason is the last column
            ok = vec::parse_station(c, 1, &s) && parse_any_frame(c, a + 1, cols, &f);
            if (ok) {
                const char *r = sh::skip_reason(s, f, vec::i64(c[a]));
                ok = c[a + 1 + cols] == (r ? r : "-");
            }
        }
        ++t->rows;
        if (t != &unknown && !ok) {
            ++t->bad;
            if (!first_bad) {
                first_bad = line_no;
                first_kind = k[0];
            }
        }
    }
    heap_caps_free(buf);
    Report r = {report, cap, 0};
    const unsigned bad = fmt7.bad + iso.bad + date.bad + gps.bad + entry.bad + listener.bad + gate.bad + callsign.bad;
    r.add("{\"ok\":%s,\"lines\":%u,\"mismatches\":%u,", bad ? "false" : "true", line_no, bad);
    const struct {
        const char *name;
        const Tally *t;
    } all[] = {{"numbers", &fmt7}, {"timestamps", &iso},     {"http_dates", &date}, {"gps_seconds", &gps},
               {"entries", &entry}, {"station_records", &listener}, {"gates", &gate},     {"amateur_callsigns", &callsign},
               {"not_checked", &unknown}};
    for (const auto &a : all) {
        r.add("\"%s\":{\"rows\":%u,\"mismatches\":%u},", a.name, a.t->rows, a.t->bad);
    }
    r.add("\"first_mismatch_line\":%u,\"first_mismatch_kind\":\"%c\"}", first_bad, first_kind ? first_kind : '-');
    return ESP_OK;
}
