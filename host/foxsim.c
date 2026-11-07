// SPDX-License-Identifier: MIT OR Apache-2.0
//
// foxsim: run the node's resynthesis path on a desktop.
//
//   foxsim render  ...   recording -> emulated SX127x -> resynth -> file
//   foxsim serve   ...   same, looped in real time behind an rtl_tcp server
//
// The point of `render` is to answer "does a client still decode a sonde
// from what the SX1276 gives us?" offline, against real recordings, with the
// exact resynthesizer and AFC code the firmware runs. `serve` lets a phone or
// desktop client connect to a laptop and exercise the whole UX before any
// hardware is involved.
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "fox/afc.h"
#include "fox/edges.h"
#include "fox/rtltcp.h"
#include "fox/synth.h"
#include "sx_emul.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define TICK_HZ 240000000ull // same clock as the ESP32 CCOUNT timebase
#define RING_SIZE (1u << 16)

typedef enum { FMT_CS16, FMT_CF32, FMT_CU8, FMT_FM_F32, FMT_FM_I16 } in_fmt_t;

typedef struct {
    const char *in_path;
    in_fmt_t fmt;
    double in_rate;
    double tune_offset;   // where the sonde is relative to the recording centre
    double lo_error;      // deliberate SX LO mistuning (models crystal error)
    double rxbw;          // SX RxBw, single-sided
    double jitter_us;
    double fm_scale;      // FM input units -> rad/sample
    uint32_t out_rate;
    uint32_t dev_hz;
    uint32_t shape_us;
    uint8_t noise;
    bool afc;
    float afc_gain;
    float afc_deadband;
    uint32_t afc_period_ms;
    float afc_gate_db;
    bool invert;
    const char *out_path;
    // serve
    int port;
    double rf_center;     // RF frequency of the recording centre (serve mode)
    bool testgen;
    bool verbose;
} opts_t;

typedef struct {
    float *iq; // interleaved complex float
    size_t n;  // complex samples
} signal_t;

// ----------------------------------------------------------------- input

static int load_signal(const opts_t *o, signal_t *sig)
{
    FILE *f = fopen(o->in_path, "rb");
    if (!f) {
        perror(o->in_path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long bytes = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *raw = malloc((size_t)bytes);
    if (!raw || fread(raw, 1, (size_t)bytes, f) != (size_t)bytes) {
        fclose(f);
        return -1;
    }
    fclose(f);

    switch (o->fmt) {
    case FMT_CS16: {
        size_t n = (size_t)bytes / 4;
        sig->iq = malloc(n * 2 * sizeof(float));
        const int16_t *p = (const int16_t *)raw;
        for (size_t i = 0; i < 2 * n; ++i) sig->iq[i] = p[i] / 32768.f;
        sig->n = n;
        break;
    }
    case FMT_CF32: {
        size_t n = (size_t)bytes / 8;
        sig->iq = malloc(n * 2 * sizeof(float));
        memcpy(sig->iq, raw, n * 8);
        sig->n = n;
        break;
    }
    case FMT_CU8: {
        size_t n = (size_t)bytes / 2;
        sig->iq = malloc(n * 2 * sizeof(float));
        for (size_t i = 0; i < 2 * n; ++i) sig->iq[i] = (raw[i] - 127.5f) / 127.5f;
        sig->n = n;
        break;
    }
    case FMT_FM_F32:
    case FMT_FM_I16: {
        // FM discriminator audio (rad/sample after fm_scale): integrate the
        // phase back into a unit-amplitude complex signal.
        size_t n = o->fmt == FMT_FM_F32 ? (size_t)bytes / 4 : (size_t)bytes / 2;
        sig->iq = malloc(n * 2 * sizeof(float));
        double ph = 0;
        for (size_t i = 0; i < n; ++i) {
            double a = o->fmt == FMT_FM_F32 ? ((const float *)raw)[i]
                                            : ((const int16_t *)raw)[i] / 1e4;
            ph += a * o->fm_scale;
            if (ph > M_PI) ph -= 2 * M_PI;
            if (ph < -M_PI) ph += 2 * M_PI;
            sig->iq[2 * i] = (float)(0.5 * cos(ph));
            sig->iq[2 * i + 1] = (float)(0.5 * sin(ph));
        }
        sig->n = n;
        break;
    }
    }
    free(raw);
    return 0;
}

// --------------------------------------------------------------- pipeline

typedef struct {
    opts_t o;
    sx_emul_t sx;
    fox_edge_ring_t ring;
    uint32_t ring_buf[RING_SIZE];
    fox_synth_t synth;
    fox_afc_t afc;
    fox_snr_t snr;
    double lo_nominal;
    uint64_t next_rssi_t, next_afc_t;
    float last_snr;
    // testgen
    uint32_t tg_rng;
    uint64_t tg_next_bit_q16;
    uint64_t tg_bit_q16;
    uint64_t tg_now;
} pipe_t;

static void pipe_retune(pipe_t *p)
{
    sx_emul_set_lo(&p->sx, p->lo_nominal + p->o.lo_error + p->afc.correction_hz);
}

static int pipe_init(pipe_t *p, const opts_t *o)
{
    memset(p, 0, sizeof(*p));
    p->o = *o;
    fox_edge_ring_init(&p->ring, p->ring_buf, RING_SIZE);
    if (!o->testgen) {
        sx_emul_config_t sc = {
            .in_rate_hz = o->in_rate,
            .lo_hz = o->tune_offset + o->lo_error,
            .rxbw_ssb_hz = o->rxbw,
            .tick_hz = TICK_HZ,
            .jitter_us = o->jitter_us,
            .rssi_ref_dbm = -40.0,
        };
        if (sx_emul_init(&p->sx, &sc) != 0) return -1;
    }
    p->lo_nominal = o->tune_offset;
    fox_synth_config_t c = {
        .out_rate_hz = o->out_rate,
        .tick_hz = TICK_HZ,
        .offset_hz = 0,
        .deviation_hz = o->dev_hz,
        .shape_us = o->shape_us,
        .invert = o->invert,
        .amplitude = 100,
        .noise_sigma = o->noise,
        .seed = 1,
    };
    fox_synth_init(&p->synth, &c, 0);
    fox_afc_init(&p->afc, o->afc_gain, o->afc_deadband, 8000);
    fox_snr_init(&p->snr, 0.2f);
    p->next_rssi_t = TICK_HZ / 1000;
    p->next_afc_t = TICK_HZ / 1000 * o->afc_period_ms;
    p->tg_rng = 0xC0FFEEu;
    p->tg_bit_q16 = ((uint64_t)TICK_HZ << 16) / 4800;
    return 0;
}

// Feed `n` input samples (or, for testgen, n "virtual" samples at out_rate)
// and render everything up to the input's clock into `out` (cu8).
static size_t pipe_step(pipe_t *p, const float *iq, size_t n, uint8_t *out, size_t max_out)
{
    uint64_t now;
    if (p->o.testgen) {
        p->tg_now += (uint64_t)n * TICK_HZ / p->o.out_rate;
        now = p->tg_now;
        while ((p->tg_next_bit_q16 >> 16) < now) {
            uint32_t r = p->tg_rng;
            r ^= r << 13; r ^= r >> 17; r ^= r << 5;
            p->tg_rng = r;
            fox_edge_push(&p->ring, (uint32_t)(p->tg_next_bit_q16 >> 16), r & 1u);
            p->tg_next_bit_q16 += p->tg_bit_q16;
        }
        fox_synth_set_amplitude(&p->synth, 90);
    } else {
        if (!sx_emul_process(&p->sx, iq, n, &p->ring) && p->o.verbose) {
            fprintf(stderr, "edge ring overflow\n");
        }
        now = sx_emul_now(&p->sx);
        if (now >= p->next_rssi_t) {
            p->last_snr = fox_snr_update(&p->snr, sx_emul_rssi(&p->sx), 0.001f);
            fox_synth_set_amplitude(&p->synth, fox_amplitude_for_snr(p->last_snr, 24, 100));
            p->next_rssi_t += TICK_HZ / 1000;
        }
        if (now >= p->next_afc_t) {
            float duty;
            bool have = fox_synth_take_duty(&p->synth, p->o.out_rate / 1000 * p->o.afc_period_ms / 2, &duty);
            if (p->o.afc && have && p->last_snr >= p->o.afc_gate_db) {
                if (fox_afc_update(&p->afc, duty, p->o.dev_hz)) {
                    pipe_retune(p);
                }
                if (p->o.verbose) {
                    fprintf(stderr, "t=%.2fs snr=%.1fdB duty=%.3f afc=%+d Hz (lo err %+.0f)\n",
                            (double)now / TICK_HZ, p->last_snr, duty, p->afc.correction_hz,
                            p->o.lo_error);
                }
            }
            p->next_afc_t += TICK_HZ / 1000 * p->o.afc_period_ms;
        }
    }
    return fox_synth_render(&p->synth, &p->ring, now, out, max_out);
}

// ----------------------------------------------------------------- render

static int cmd_render(const opts_t *o)
{
    signal_t sig = {0};
    if (load_signal(o, &sig) != 0) return 1;
    pipe_t *p = calloc(1, sizeof(*p));
    if (pipe_init(p, o) != 0) return 1;

    FILE *out = fopen(o->out_path, "wb");
    if (!out) {
        perror(o->out_path);
        return 1;
    }
    const bool as_cf32 = strstr(o->out_path, ".cf32") != NULL;
    const size_t chunk = (size_t)(o->in_rate / 1000.0); // 1 ms
    const size_t max_out = (size_t)o->out_rate / 100 + 16;
    uint8_t *buf = malloc(max_out * 2);
    float *fbuf = malloc(max_out * 2 * sizeof(float));
    uint64_t total = 0;
    for (size_t off = 0; off < sig.n; off += chunk) {
        size_t n = sig.n - off < chunk ? sig.n - off : chunk;
        size_t got = pipe_step(p, sig.iq + 2 * off, n, buf, max_out);
        if (as_cf32) {
            for (size_t i = 0; i < 2 * got; ++i) fbuf[i] = (buf[i] - 127.5f) / 127.5f;
            fwrite(fbuf, sizeof(float), 2 * got, out);
        } else {
            fwrite(buf, 1, 2 * got, out);
        }
        total += got;
    }
    fclose(out);
    fprintf(stderr,
            "rendered %llu samples @ %u Hz (%.2f s), edges=%llu (%.0f/s), afc=%+d Hz, ring overflows=%u\n",
            (unsigned long long)total, o->out_rate, (double)total / o->out_rate,
            (unsigned long long)p->synth.st.edges, p->synth.st.edges / ((double)sig.n / o->in_rate),
            p->afc.correction_hz, p->ring.overflows);
    return 0;
}

// ------------------------------------------------------------------ serve

typedef struct {
    pthread_mutex_t mu;
    int sock;
    bool alive;
    bool have_rate, have_freq;
    uint32_t rate;
    uint32_t freq;
    int32_t ppm;
} client_t;

static void on_cmd(const fox_rtltcp_cmd_t *cmd, void *ctx)
{
    client_t *c = ctx;
    pthread_mutex_lock(&c->mu);
    switch (cmd->id) {
    case FOX_RTLTCP_SET_SAMPLE_RATE: c->rate = cmd->param; c->have_rate = true; break;
    case FOX_RTLTCP_SET_FREQ: c->freq = cmd->param; c->have_freq = true; break;
    case FOX_RTLTCP_SET_FREQ_CORRECTION: c->ppm = (int32_t)cmd->param; break;
    default: break;
    }
    pthread_mutex_unlock(&c->mu);
    fprintf(stderr, "  cmd %-20s %d\n", fox_rtltcp_cmd_name(cmd->id), (int)cmd->param);
}

static void *reader_main(void *arg)
{
    client_t *c = arg;
    fox_rtltcp_parser_t parser;
    fox_rtltcp_parser_reset(&parser);
    uint8_t buf[256];
    for (;;) {
        ssize_t r = recv(c->sock, buf, sizeof(buf), 0);
        if (r <= 0) break;
        fox_rtltcp_feed(&parser, buf, (size_t)r, on_cmd, c);
    }
    pthread_mutex_lock(&c->mu);
    c->alive = false;
    pthread_mutex_unlock(&c->mu);
    return NULL;
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static int cmd_serve(const opts_t *o)
{
    signal(SIGPIPE, SIG_IGN);
    signal_t sig = {0};
    if (!o->testgen && load_signal(o, &sig) != 0) return 1;

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)o->port),
                            .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(ls, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(ls, 1) != 0) {
        perror("bind/listen");
        return 1;
    }
    fprintf(stderr, "foxsim: rtl_tcp server on port %d (%s)\n", o->port,
            o->testgen ? "test generator" : o->in_path);

    for (;;) {
        int cs = accept(ls, NULL, NULL);
        if (cs < 0) continue;
        setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        fprintf(stderr, "client connected\n");
        uint8_t greet[FOX_RTLTCP_GREETING_LEN];
        fox_rtltcp_greeting(greet, FOX_RTLTCP_TUNER_UNKNOWN, 6);
        send(cs, greet, sizeof(greet), 0);

        client_t c = {.sock = cs, .alive = true, .rate = o->out_rate,
                      .freq = (uint32_t)(o->rf_center + o->tune_offset)};
        pthread_mutex_init(&c.mu, NULL);
        pthread_t th;
        pthread_create(&th, NULL, reader_main, &c);

        opts_t po = *o;
        pipe_t *p = calloc(1, sizeof(*p));
        pipe_init(p, &po);
        uint32_t cur_rate = po.out_rate;
        size_t pos = 0;
        const size_t chunk = o->testgen ? cur_rate / 100 : (size_t)(o->in_rate / 100.0); // 10 ms
        size_t max_out = 3200000 / 100 + 64;
        uint8_t *buf = malloc(max_out * 2);
        double t0 = now_s();
        double fed_s = 0;
        uint64_t sent = 0;
        double last_report = t0;

        for (;;) {
            pthread_mutex_lock(&c.mu);
            bool alive = c.alive;
            bool rate_changed = c.have_rate;
            uint32_t want_rate = c.rate;
            bool freq_changed = c.have_freq;
            uint32_t freq = c.freq;
            c.have_rate = c.have_freq = false;
            pthread_mutex_unlock(&c.mu);
            if (!alive) break;
            if (rate_changed && want_rate >= 8000 && want_rate <= 3200000 && want_rate != cur_rate) {
                cur_rate = want_rate;
                p->o.out_rate = cur_rate;
                fox_synth_set_rate(&p->synth, cur_rate, fox_synth_next_time(&p->synth));
                fprintf(stderr, "rate -> %u\n", cur_rate);
            }
            if (freq_changed && !o->testgen) {
                // Follow mode: the SX LO goes to the client's centre.
                p->lo_nominal = (double)freq - o->rf_center;
                fox_snr_reset(&p->snr);
                pipe_retune(p);
                fprintf(stderr, "listen -> %u Hz (LO %+.0f Hz into the recording)\n", freq,
                        p->lo_nominal);
            }

            size_t got;
            if (o->testgen) {
                got = pipe_step(p, NULL, cur_rate / 100, buf, max_out);
            } else {
                size_t n = sig.n - pos < chunk ? sig.n - pos : chunk;
                got = pipe_step(p, sig.iq + 2 * pos, n, buf, max_out);
                pos += n;
                if (pos >= sig.n) pos = 0; // loop the recording
            }
            fed_s += 0.01;
            if (got && send(cs, buf, got * 2, 0) < 0) break;
            sent += got * 2;

            double ahead = fed_s - (now_s() - t0);
            if (ahead > 0) usleep((useconds_t)(ahead * 1e6));
            double t = now_s();
            if (t - last_report > 5) {
                fprintf(stderr, "  %.1f s, %.2f Mbit/s, snr %.1f dB, afc %+d Hz\n", t - t0,
                        sent * 8 / (t - t0) / 1e6, p->last_snr, p->afc.correction_hz);
                last_report = t;
            }
        }
        close(cs);
        pthread_join(th, NULL);
        free(buf);
        if (!o->testgen) sx_emul_free(&p->sx);
        free(p);
        fprintf(stderr, "client disconnected\n");
    }
}

// ------------------------------------------------------------------- main

static void usage(void)
{
    fprintf(stderr,
            "usage:\n"
            "  foxsim render --in FILE --fmt cs16|cf32|cu8|fm-f32|fm-i16 --in-rate HZ --out FILE[.cf32|.cu8]\n"
            "  foxsim serve  --in FILE ... [--port 1234] [--rf-center HZ]   |   foxsim serve --testgen\n"
            "options:\n"
            "  --tune HZ        sonde offset from the recording centre (SX LO target)\n"
            "  --lo-error HZ    deliberate LO error (models SX crystal error)\n"
            "  --rxbw HZ        SX RxBw single-sided (default 12500)\n"
            "  --out-rate HZ    resynth output rate (default 250000)\n"
            "  --dev HZ         resynth deviation (default 2400)\n"
            "  --shape-us US    frequency smoothing (default 20)\n"
            "  --noise LSB      synthetic noise sigma (default 6)\n"
            "  --jitter-us US   ISR timestamp jitter (default 1)\n"
            "  --fm-scale K     FM input -> rad/sample (default 1)\n"
            "  --afc            enable duty-cycle AFC\n"
            "  --afc-gain G / --afc-deadband D / --afc-period-ms MS / --afc-gate-db DB\n"
            "  --invert         swap mark/space\n"
            "  -v               verbose\n");
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage();
        return 2;
    }
    opts_t o = {.fmt = FMT_CS16, .in_rate = 250000, .rxbw = 12500, .jitter_us = 1.0,
                .fm_scale = 1.0, .out_rate = 250000, .dev_hz = 2400, .shape_us = 20,
                .noise = 6, .port = 1234, .rf_center = 403000000,
                .afc_gain = 0.5f, .afc_deadband = 0.015f, .afc_period_ms = 100, .afc_gate_db = -100.f};
    const char *mode = argv[1];
    for (int i = 2; i < argc; ++i) {
        const char *k = argv[i];
#define NEXT() (i + 1 < argc ? argv[++i] : (usage(), exit(2), ""))
        if (!strcmp(k, "--in")) o.in_path = NEXT();
        else if (!strcmp(k, "--fmt")) {
            const char *f = NEXT();
            o.fmt = !strcmp(f, "cf32") ? FMT_CF32 : !strcmp(f, "cu8") ? FMT_CU8
                  : !strcmp(f, "fm-f32") ? FMT_FM_F32 : !strcmp(f, "fm-i16") ? FMT_FM_I16 : FMT_CS16;
        } else if (!strcmp(k, "--in-rate")) o.in_rate = atof(NEXT());
        else if (!strcmp(k, "--tune")) o.tune_offset = atof(NEXT());
        else if (!strcmp(k, "--lo-error")) o.lo_error = atof(NEXT());
        else if (!strcmp(k, "--rxbw")) o.rxbw = atof(NEXT());
        else if (!strcmp(k, "--out-rate")) o.out_rate = (uint32_t)atol(NEXT());
        else if (!strcmp(k, "--dev")) o.dev_hz = (uint32_t)atol(NEXT());
        else if (!strcmp(k, "--shape-us")) o.shape_us = (uint32_t)atol(NEXT());
        else if (!strcmp(k, "--noise")) o.noise = (uint8_t)atoi(NEXT());
        else if (!strcmp(k, "--jitter-us")) o.jitter_us = atof(NEXT());
        else if (!strcmp(k, "--fm-scale")) o.fm_scale = atof(NEXT());
        else if (!strcmp(k, "--afc")) o.afc = true;
        else if (!strcmp(k, "--afc-gain")) o.afc_gain = (float)atof(NEXT());
        else if (!strcmp(k, "--afc-deadband")) o.afc_deadband = (float)atof(NEXT());
        else if (!strcmp(k, "--afc-period-ms")) o.afc_period_ms = (uint32_t)atol(NEXT());
        else if (!strcmp(k, "--afc-gate-db")) o.afc_gate_db = (float)atof(NEXT());
        else if (!strcmp(k, "--invert")) o.invert = true;
        else if (!strcmp(k, "--out")) o.out_path = NEXT();
        else if (!strcmp(k, "--port")) o.port = atoi(NEXT());
        else if (!strcmp(k, "--rf-center")) o.rf_center = atof(NEXT());
        else if (!strcmp(k, "--testgen")) o.testgen = true;
        else if (!strcmp(k, "-v")) o.verbose = true;
        else {
            fprintf(stderr, "unknown option %s\n", k);
            usage();
            return 2;
        }
    }
    if (!strcmp(mode, "render")) {
        if (!o.in_path || !o.out_path) {
            usage();
            return 2;
        }
        return cmd_render(&o);
    }
    if (!strcmp(mode, "serve")) {
        if (!o.in_path && !o.testgen) {
            usage();
            return 2;
        }
        return cmd_serve(&o);
    }
    usage();
    return 2;
}
