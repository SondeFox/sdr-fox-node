// SPDX-License-Identifier: Apache-2.0
#include "radio.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "board_x1.h"
#include "hw.h"
#include "log.h"
#include "lr20xx.h"

#define SPI_FREQ SPIM_FREQUENCY_FREQUENCY_M16 // datasheet maximum; W12-verified at 250 kS/s
#define WAKE_US 600                           // ~600 B per wake at 1 MB/s, ~400 B of headroom
#define N_FRAMES 32u                          // raw frame ring (power of two)
#define FRAME_BYTES 1024u                     // 2 status bytes + up to 1018 data bytes, padded
#define MAX_DATA 1018u
#define SMALL_MAX 64u

// ------------------------------------------------------------------ SPIM3

// Anomaly 198: SPIM3 TXD must sit in a RAM block nothing else uses (RAM7).
static uint8_t s_tx[SMALL_MAX] __attribute__((section(".spim3_tx"), aligned(4)));
static uint8_t s_fifo_tx[4] __attribute__((section(".spim3_tx"), aligned(4)));
static uint8_t s_rx[SMALL_MAX] __attribute__((aligned(4)));

static void spim_init(void)
{
    gpio_out(LR_PIN_NSS, true);
    gpio_out(LR_PIN_NRESET, true);
    gpio_in(LR_PIN_BUSY, GPIO_PIN_CNF_PULL_Disabled);
    gpio_in(LR_PIN_IRQ, GPIO_PIN_CNF_PULL_Disabled);
    // As nrfx_spim sets them up: SCK output with its input buffer connected,
    // high drive on SCK and MOSI for 16 MHz.
    gpio_set(LR_PIN_SCK, false);
    gpio_port(LR_PIN_SCK)->PIN_CNF[LR_PIN_SCK & 31] =
        (GPIO_PIN_CNF_DIR_Output << GPIO_PIN_CNF_DIR_Pos) | (GPIO_PIN_CNF_INPUT_Connect << GPIO_PIN_CNF_INPUT_Pos) |
        (GPIO_PIN_CNF_DRIVE_H0H1 << GPIO_PIN_CNF_DRIVE_Pos);
    gpio_set(LR_PIN_MOSI, false);
    gpio_port(LR_PIN_MOSI)->PIN_CNF[LR_PIN_MOSI & 31] =
        (GPIO_PIN_CNF_DIR_Output << GPIO_PIN_CNF_DIR_Pos) | (GPIO_PIN_CNF_INPUT_Disconnect << GPIO_PIN_CNF_INPUT_Pos) |
        (GPIO_PIN_CNF_DRIVE_H0H1 << GPIO_PIN_CNF_DRIVE_Pos);
    gpio_in(LR_PIN_MISO, GPIO_PIN_CNF_PULL_Disabled);

    NRF_SPIM3->ENABLE = 0;
    NRF_SPIM3->PSEL.SCK = LR_PIN_SCK;
    NRF_SPIM3->PSEL.MOSI = LR_PIN_MOSI;
    NRF_SPIM3->PSEL.MISO = LR_PIN_MISO;
    NRF_SPIM3->PSEL.CSN = LR_PIN_NSS; // SPIM3 drives NSS for the whole transfer
    NRF_SPIM3->CSNPOL = SPIM_CSNPOL_CSNPOL_LOW;
    NRF_SPIM3->IFTIMING.CSNDUR = 4;   // >= 62 ns NSS high between frames
    NRF_SPIM3->IFTIMING.RXDELAY = 2;
    NRF_SPIM3->FREQUENCY = SPI_FREQ;
    NRF_SPIM3->CONFIG = 0;            // mode 0, MSB first
    NRF_SPIM3->ORC = 0x00;            // MOSI after TXD runs out: zeros
    NRF_SPIM3->SHORTS = 0;
    NRF_SPIM3->INTENCLR = 0xFFFFFFFFu;
    NRF_SPIM3->ENABLE = SPIM_ENABLE_ENABLE_Enabled << SPIM_ENABLE_ENABLE_Pos;
    // Anomaly 198, as nrfx_spim's workaround: mark the RAM block holding the
    // TX buffers (RAM7, nothing else lives there) for SPIM3.
    *(volatile uint32_t *)0x40000E00 = 1u << ((((uint32_t)s_tx) >> 13) & 0x1F);
    s_fifo_tx[0] = 0x00; // READ_RX_FIFO opcode inside the data frame (R2.31)
    s_fifo_tx[1] = 0x01;
    NVIC_SetPriority(SPIM3_IRQn, IRQ_PRIO_READER);
    NVIC_ClearPendingIRQ(SPIM3_IRQn);
    NVIC_EnableIRQ(SPIM3_IRQn);
}

static void busy_settle(void)
{
    // 2 us by the cycle counter (no TIMER2 capture: also used from interrupts).
    const uint32_t c0 = hw_cycles();
    while (hw_cycles() - c0 < 128u) {
    }
}

static int wait_busy(uint32_t timeout_us)
{
    const uint32_t t0 = hw_us();
    while (gpio_get(LR_PIN_BUSY)) {
        if (hw_us() - t0 > timeout_us) {
            return -1;
        }
    }
    return 0;
}

// Synchronous transfer with the END event polled (interrupt off). Only from
// the context that owns the bus: the reader interrupt during a session, the
// main loop otherwise.
static int hal_xfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len)
{
    (void)ctx;
    if (len > SMALL_MAX) {
        return -1; // FIFO frames go through fifo_start()
    }
    memcpy(s_tx, tx, len);
    NRF_SPIM3->TXD.PTR = (uint32_t)s_tx;
    NRF_SPIM3->TXD.MAXCNT = len;
    NRF_SPIM3->RXD.PTR = (uint32_t)s_rx;
    NRF_SPIM3->RXD.MAXCNT = len;
    NRF_SPIM3->EVENTS_END = 0;
    NRF_SPIM3->TASKS_START = 1;
    const uint32_t t0 = hw_us();
    while (!NRF_SPIM3->EVENTS_END) {
        if (hw_us() - t0 > 1000) {
            NRF_SPIM3->TASKS_STOP = 1;
            return -1;
        }
    }
    NRF_SPIM3->EVENTS_END = 0;
    if (rx) {
        memcpy(rx, s_rx, len);
    }
    // The chip raises BUSY only some hundreds of ns after NSS goes high. The
    // next transfer here can start within ~1 us, before BUSY is up, and the
    // chip then drops that command (RadioLib waits 1 us before polling BUSY;
    // the ESP32 SPI driver's overhead hid this on the W12).
    busy_settle();
    return 0;
}

static int hal_wait_busy(void *ctx, uint32_t timeout_us)
{
    (void)ctx;
    return wait_busy(timeout_us);
}

static void hal_reset(void *ctx, bool asserted)
{
    (void)ctx;
    gpio_set(LR_PIN_NRESET, !asserted);
}

static void hal_delay(void *ctx, uint32_t us)
{
    (void)ctx;
    hw_delay_us(us);
}

static void fifo_start(uint8_t *rx, size_t len)
{
    NRF_SPIM3->TXD.PTR = (uint32_t)s_fifo_tx;
    NRF_SPIM3->TXD.MAXCNT = 2;
    NRF_SPIM3->RXD.PTR = (uint32_t)rx;
    NRF_SPIM3->RXD.MAXCNT = len;
    NRF_SPIM3->EVENTS_END = 0;
    NRF_SPIM3->INTENSET = SPIM_INTENSET_END_Msk;
    NRF_SPIM3->TASKS_START = 1;
}

// ----------------------------------------------------------------- state

static lr20xx_t s_dev;
static lr20xx_raw_reader_t s_rd;

static uint8_t s_frames[N_FRAMES][FRAME_BYTES] __attribute__((section(".ram_lo"), aligned(4)));
static uint8_t s_scratch[FRAME_BYTES] __attribute__((section(".ram_lo"), aligned(4)));
static uint16_t s_frame_len[N_FRAMES];
static uint32_t s_frame_pos[N_FRAMES]; // stream byte offset of the frame's first data byte
static volatile uint32_t s_fhead;      // SPIM3 END
static volatile uint32_t s_ftail;      // SWI0
static uint32_t s_stream_pos;          // reader side

static volatile bool s_running;
static volatile bool s_testgen;
static volatile bool s_need_restart;
static volatile bool s_inflight;
static uint8_t *s_inflight_dst;
static uint32_t s_inflight_slot;
static size_t s_inflight_n;
static volatile int s_want_gain = -1;
static volatile bool s_flush_req;

static volatile uint32_t s_losses, s_errors, s_stalls, s_frame_drops;
static volatile int s_isr_err;
static volatile uint32_t s_reader_cycles, s_convert_cycles;
static uint32_t s_sessions;
static int s_last_err;
static uint16_t s_last_failed_op;
static uint32_t s_freq = 403000000u;
static uint8_t s_gain = 12;
static uint32_t s_session_ms;
static bool s_chip_ok;
static uint32_t s_retry_ms;   // next retry of a failed session start
static uint32_t s_fail_logs;

// Converter side (SWI0).
static lr20xx_cs16_unpacker_t s_up;
static uint32_t s_expect_pos;
static bool s_fresh = true;
static float s_pow_acc;
static uint32_t s_pow_n;

// Main-loop side measurements.
static uint64_t s_bytes_total;
static double s_rate = RADIO_NOMINAL_RATE;
static float s_level_dbfs = -120.f;
static float s_reader_load, s_convert_load;
static uint32_t s_load_t0_us, s_load_last_ms;

// Session clock for the rate fit.
static uint32_t s_sess_us_last;
static uint64_t s_sess_us;
static double fit_t, fit_n, fit_tt, fit_tn;
static uint32_t fit_k;
static uint32_t s_last_fit_ms;
static uint64_t s_last_bytes;
static uint32_t s_last_data_ms;

// ------------------------------------------------------------- test signal

// Two tones (+20 kHz strong, -55 kHz weak) plus a little noise, CS16.
static uint32_t s_tg_ph1, s_tg_ph2, s_tg_lcg = 1;
static int16_t s_sin[256];

static void testgen_init(void)
{
    for (int i = 0; i < 256; ++i) {
        s_sin[i] = (int16_t)lrintf(8000.f * sinf(6.2831853f * (float)i / 256.f));
    }
}

static size_t testgen_fill(uint8_t *dst)
{
    // WAKE_US at 250 kS/s = 150 pairs per wake.
    const uint32_t step1 = (uint32_t)(20000.0 / RADIO_NOMINAL_RATE * 4294967296.0);
    const uint32_t step2 = (uint32_t)((RADIO_NOMINAL_RATE - 55000.0) / RADIO_NOMINAL_RATE * 4294967296.0);
    int16_t *p = (int16_t *)dst;
    for (int k = 0; k < 150; ++k) {
        s_tg_lcg = s_tg_lcg * 1664525u + 1013904223u;
        const int ni = (int)((s_tg_lcg >> 24) & 0x3F) - 32;
        const int nq = (int)((s_tg_lcg >> 16) & 0x3F) - 32;
        const uint8_t a1 = (uint8_t)(s_tg_ph1 >> 24), a2 = (uint8_t)(s_tg_ph2 >> 24);
        p[2 * k] = (int16_t)(s_sin[(uint8_t)(a1 + 64)] + s_sin[(uint8_t)(a2 + 64)] / 64 + ni);
        p[2 * k + 1] = (int16_t)(s_sin[a1] + s_sin[a2] / 64 + nq);
        s_tg_ph1 += step1;
        s_tg_ph2 += step2;
    }
    return 600;
}

// ---------------------------------------------------------------- reader

static void push_frame(uint32_t slot, size_t n)
{
    s_frame_len[slot] = (uint16_t)n;
    s_frame_pos[slot] = s_stream_pos;
    __DMB();
    s_fhead = s_fhead + 1;
    NVIC_SetPendingIRQ(EGU0_SWI0_IRQn);
}

void TIMER1_IRQHandler(void)
{
    NRF_TIMER1->EVENTS_COMPARE[0] = 0;
    const uint32_t c0 = hw_cycles();
    const bool slot_free = s_fhead - s_ftail < N_FRAMES;
    if (s_testgen) {
        if (slot_free) {
            const uint32_t slot = s_fhead & (N_FRAMES - 1);
            const size_t n = testgen_fill(s_frames[slot] + 2);
            push_frame(slot, n);
            s_stream_pos += n;
        } else {
            testgen_fill(s_scratch + 2);
            s_stream_pos += 600;
            ++s_frame_drops;
        }
        s_reader_cycles += hw_cycles() - c0;
        return;
    }
    if (!s_running || s_need_restart || s_inflight) {
        s_reader_cycles += hw_cycles() - c0;
        return;
    }
    if (s_want_gain >= 0) {
        const uint8_t g = (uint8_t)s_want_gain;
        s_want_gain = -1;
        if (lr20xx_raw_set_gain(&s_dev, g) == LR20XX_OK) {
            s_gain = g;
        }
    }
    size_t n = 0;
    bool lost = false;
    const int err = lr20xx_raw_plan(&s_dev, &s_rd, MAX_DATA, MAX_DATA, &n, &lost);
    if (err || lost) {
        if (err) {
            ++s_errors;
            s_isr_err = err;
        } else {
            ++s_losses;
        }
        s_need_restart = true; // a gap of unknown length: new session (R2.15)
    } else if (n) {
        if (wait_busy(200) != 0) {
            ++s_errors;
            s_isr_err = LR20XX_ERR_BUSY;
            s_need_restart = true;
        } else {
            if (slot_free) {
                s_inflight_slot = s_fhead & (N_FRAMES - 1);
                s_inflight_dst = s_frames[s_inflight_slot];
            } else {
                s_inflight_dst = s_scratch; // converter behind: read anyway, drop
            }
            s_inflight_n = n;
            s_inflight = true;
            fifo_start(s_inflight_dst, n + 2);
        }
    }
    s_reader_cycles += hw_cycles() - c0;
}

void SPIM3_IRQHandler(void)
{
    const uint32_t c0 = hw_cycles();
    NRF_SPIM3->INTENCLR = SPIM_INTENCLR_END_Msk;
    NRF_SPIM3->EVENTS_END = 0;
    if (s_inflight) {
        lr20xx_raw_done(&s_rd, s_inflight_n);
        if (s_inflight_dst != s_scratch) {
            push_frame(s_inflight_slot, s_inflight_n);
        } else {
            ++s_frame_drops;
        }
        s_stream_pos += (uint32_t)s_inflight_n;
        s_inflight = false;
    }
    s_reader_cycles += hw_cycles() - c0;
}

// ------------------------------------------------------------- converter

static void feed(const uint8_t *p, size_t n)
{
    // p is 2-byte aligned (frames are 4-aligned, data starts at +2, and every
    // frame length and gap skip is even), so whole samples are read in place.
    if (s_up.have) {
        while (s_up.have < 4 && n) {
            s_up.carry[s_up.have++] = *p++;
            --n;
        }
        if (s_up.have < 4) {
            return;
        }
        int16_t pr[2];
        pr[0] = (int16_t)(s_up.carry[0] | (s_up.carry[1] << 8));
        pr[1] = (int16_t)(s_up.carry[2] | (s_up.carry[3] << 8));
        s_up.have = 0;
        radio_frame_cb(pr, 1, s_fresh);
        s_fresh = false;
    }
    const size_t pairs = n / 4;
    if (pairs) {
        const int16_t *iq = (const int16_t *)(const void *)p;
        for (size_t i = 0; i < pairs; i += 8) { // decimated power estimate
            const float a = iq[2 * i], b = iq[2 * i + 1];
            s_pow_acc += a * a + b * b;
            ++s_pow_n;
        }
        radio_frame_cb(iq, pairs, s_fresh);
        s_fresh = false;
    }
    p += pairs * 4;
    n -= pairs * 4;
    while (n--) {
        s_up.carry[s_up.have++] = *p++;
    }
}

void EGU0_SWI0_IRQHandler(void)
{
    const uint32_t c0 = hw_cycles();
    if (s_flush_req) {
        s_ftail = s_fhead;
        lr20xx_cs16_reset(&s_up);
        s_expect_pos = 0;
        s_fresh = true;
        s_flush_req = false;
    }
    while (s_ftail != s_fhead) {
        __DMB();
        const uint32_t slot = s_ftail & (N_FRAMES - 1);
        const uint32_t pos = s_frame_pos[slot];
        size_t n = s_frame_len[slot];
        const uint8_t *data = s_frames[slot] + 2;
        if (pos != s_expect_pos) {
            // Frames were dropped: realign to the next sample boundary.
            lr20xx_cs16_reset(&s_up);
            const size_t skip = (4u - (pos & 3u)) & 3u;
            data += skip;
            n = n > skip ? n - skip : 0;
            s_fresh = true;
        }
        s_expect_pos = pos + s_frame_len[slot];
        feed(data, n);
        s_ftail = s_ftail + 1;
    }
    s_convert_cycles += hw_cycles() - c0;
}

// --------------------------------------------------------------- control

static void timer_start(void)
{
    NRF_TIMER1->TASKS_STOP = 1;
    NRF_TIMER1->TASKS_CLEAR = 1;
    NRF_TIMER1->EVENTS_COMPARE[0] = 0;
    NVIC_ClearPendingIRQ(TIMER1_IRQn);
    NVIC_EnableIRQ(TIMER1_IRQn);
    NRF_TIMER1->TASKS_START = 1;
}

static void timer_stop(void)
{
    // Masked first: a compare landing as the timer stops must not start a
    // FIFO read after the in-flight check below.
    NVIC_DisableIRQ(TIMER1_IRQn);
    NRF_TIMER1->TASKS_STOP = 1;
    NRF_TIMER1->EVENTS_COMPARE[0] = 0;
    NVIC_ClearPendingIRQ(TIMER1_IRQn);
    // Let a FIFO read already on the bus finish.
    const uint32_t t0 = hw_us();
    while (s_inflight && hw_us() - t0 < 2000) {
    }
    s_inflight = false;
    NRF_SPIM3->INTENCLR = SPIM_INTENCLR_END_Msk;
}

static void flush_frames(void)
{
    s_flush_req = true;
    NVIC_SetPendingIRQ(EGU0_SWI0_IRQn); // higher priority than the main loop: runs now
    while (s_flush_req) {
    }
}

void radio_init(void)
{
    spim_init();
    testgen_init();
    lr20xx_hal_t hal = {.ctx = NULL, .xfer = hal_xfer, .wait_busy = hal_wait_busy,
                        .set_reset = hal_reset, .delay_us = hal_delay};
    lr20xx_init(&s_dev, &hal);

    NRF_TIMER1->TASKS_STOP = 1;
    NRF_TIMER1->MODE = TIMER_MODE_MODE_Timer;
    NRF_TIMER1->BITMODE = TIMER_BITMODE_BITMODE_32Bit;
    NRF_TIMER1->PRESCALER = 4; // 1 MHz
    NRF_TIMER1->CC[0] = WAKE_US;
    NRF_TIMER1->SHORTS = TIMER_SHORTS_COMPARE0_CLEAR_Msk;
    NRF_TIMER1->INTENSET = TIMER_INTENSET_COMPARE0_Msk;
    NVIC_SetPriority(TIMER1_IRQn, IRQ_PRIO_READER);
    NVIC_ClearPendingIRQ(TIMER1_IRQn);
    NVIC_EnableIRQ(TIMER1_IRQn);

    NVIC_SetPriority(EGU0_SWI0_IRQn, IRQ_PRIO_CONVERT);
    NVIC_ClearPendingIRQ(EGU0_SWI0_IRQn);
    NVIC_EnableIRQ(EGU0_SWI0_IRQn);

    s_load_t0_us = hw_us();
    s_load_last_ms = hw_ms();
}

static const char *err_name(int e)
{
    switch (e) {
    case LR20XX_OK: return "ok";
    case LR20XX_ERR_BUSY: return "BUSY stuck high";
    case LR20XX_ERR_SPI: return "SPI error";
    case LR20XX_ERR_STATUS: return "command failed";
    case LR20XX_ERR_NO_CHIP: return "no chip (status 00/FF)";
    case LR20XX_ERR_VERSION: return "ROM is not 1.24 (raw route unverified)";
    case LR20XX_ERR_PATCHED: return "a Semtech PRAM patch is active";
    case LR20XX_ERR_XOSC: return "TCXO did not start";
    default: return "error";
    }
}

static void session_clock_reset(void)
{
    s_sess_us = 0;
    s_sess_us_last = hw_us();
    fit_t = fit_n = fit_tt = fit_tn = 0;
    fit_k = 0;
    s_last_fit_ms = hw_ms();
    s_last_data_ms = hw_ms();
}

int radio_start(uint32_t freq_hz, uint8_t gain_step)
{
    timer_stop();
    if (s_running) {
        lr20xx_raw_stop(&s_dev);
        s_running = false;
    }
    flush_frames();
    s_need_restart = false;
    s_freq = freq_hz;
    s_gain = gain_step <= 13 ? gain_step : 12;
    s_want_gain = -1;
    s_stream_pos = 0;
    if (s_testgen) {
        s_chip_ok = true;
        session_clock_reset();
        timer_start();
        return LR20XX_OK;
    }
    const lr20xx_raw_cfg_t cfg = {
        .freq_hz = freq_hz,
        .bw_code = LR20XX_LORA_BW_62K5,
        .gain_step = s_gain,
        .tcxo_start_us = LR_TCXO_START_US,
        .tcxo_tune = LR_TCXO_TUNE,
    };
    const uint32_t t0 = hw_us();
    const int err = lr20xx_raw_start(&s_dev, &cfg, &s_rd);
    s_session_ms = (hw_us() - t0) / 1000u;
    s_last_err = err;
    if (err) {
        s_chip_ok = false;
        s_last_failed_op = s_dev.failed_op;
        // A one-off failure (seen once in ~300 retunes: CalibFE, chip error
        // 0x4000) retries at once; a chip that keeps failing every 5 s.
        s_retry_ms = hw_ms() + (s_fail_logs == 0 ? 100u : 5000u);
        uint16_t chip_err = 0;
        lr20xx_get_errors(&s_dev, &chip_err);
        if (++s_fail_logs <= 3 || s_fail_logs % 60 == 0)
        log_printf("radio: session at %lu Hz failed: %s at opcode 0x%04x (stat %02x %02x, ROM %u.%u, "
                   "chip errors 0x%04x)",
                   (unsigned long)freq_hz, err_name(err), s_dev.failed_op, s_dev.last_stat[0],
                   s_dev.last_stat[1], s_dev.rom_major, s_dev.rom_minor, chip_err);
        return err;
    }
    s_chip_ok = true;
    s_fail_logs = 0;
    ++s_sessions;
    session_clock_reset();
    s_running = true;
    timer_start();
    if (s_sessions <= 3) {
        log_printf("radio: session %lu at %lu Hz in %lu ms: ROM %u.%u, route stat1 0x%02x, ClearRxFifo stat1 "
                   "0x%02x, errors 0x%04x, step %u",
                   (unsigned long)s_sessions, (unsigned long)freq_hz, (unsigned long)s_session_ms,
                   s_dev.rom_major, s_dev.rom_minor, s_dev.route_stat, s_dev.clear_fifo_stat,
                   s_dev.errors_after_setup, s_gain);
    }
    return LR20XX_OK;
}

void radio_stop(void)
{
    timer_stop();
    if (s_running) {
        lr20xx_raw_stop(&s_dev);
        s_running = false;
    }
    flush_frames();
}

void radio_power_off(void)
{
    radio_stop();
    NVIC_DisableIRQ(SPIM3_IRQn);
    NRF_SPIM3->ENABLE = 0;
    static const uint32_t pins[] = {LR_PIN_SCK, LR_PIN_MOSI, LR_PIN_MISO, LR_PIN_NSS,
                                    LR_PIN_NRESET, LR_PIN_BUSY, LR_PIN_IRQ};
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); ++i) {
        gpio_off(pins[i]);
    }
}

// ------------------------------------------------------------- diagnostic

typedef struct {
    char *out;
    size_t n, cap;
    bool first;
} trace_t;

static void tr_step(trace_t *t, const char *name, int err)
{
    uint16_t errs = 0xFFFF;
    const uint8_t s0 = s_dev.last_stat[0], s1 = s_dev.last_stat[1];
    lr20xx_get_errors(&s_dev, &errs);
    if (t->n < t->cap) {
        const int k = snprintf(t->out + t->n, t->cap - t->n,
                               "%s{\"step\":\"%s\",\"err\":%d,\"stat\":\"%02x %02x\",\"errors\":\"0x%04x\",\"us\":%lu}",
                               t->first ? "" : ",", name, err, s0, s1, errs, (unsigned long)hw_us());
        if (k > 0) t->n += (size_t)k;
        if (t->n > t->cap) t->n = t->cap;
    }
    t->first = false;
}

size_t radio_debug_tcxo(int variant, uint32_t start_us, uint8_t tune, char *out, size_t cap)
{
    radio_stop();
    s_chip_ok = false;
    trace_t t = {out, 0, cap, true};
    int n = snprintf(out, cap, "{\"variant\":%d,\"start_us\":%lu,\"tune\":%u,\"steps\":[", variant,
                     (unsigned long)start_us, tune);
    t.n = n > 0 ? (size_t)n : 0;
    lr20xx_reset(&s_dev);
    uint8_t maj = 0, min = 0;
    tr_step(&t, "reset+version", lr20xx_get_version(&s_dev, &maj, &min));
    tr_step(&t, "standby_rc", lr20xx_set_standby(&s_dev, false));
    tr_step(&t, "clear_errors", lr20xx_clear_errors(&s_dev));
    tr_step(&t, "set_tcxo_mode", lr20xx_set_tcxo_mode(&s_dev, tune, lr20xx_tcxo_ticks(start_us)));
    if (variant == 1) {
        const uint8_t ldo = 0x00;
        tr_step(&t, "set_reg_mode_ldo", lr20xx_write(&s_dev, LR20XX_OP_SET_REG_MODE, &ldo, 1));
    } else if (variant == 2) {
        tr_step(&t, "standby_xosc", lr20xx_set_standby(&s_dev, true));
    } else if (variant == 3) {
        hw_delay_us(start_us + 2000);
        tr_step(&t, "waited", 0);
    }
    const uint8_t all = 0x6F;
    tr_step(&t, "calibrate", lr20xx_write(&s_dev, LR20XX_OP_CALIBRATE, &all, 1));
    if (variant == 4) {
        tr_step(&t, "clear_errors_2", lr20xx_clear_errors(&s_dev));
        tr_step(&t, "calibrate_2", lr20xx_write(&s_dev, LR20XX_OP_CALIBRATE, &all, 1));
    }
    tr_step(&t, "standby_xosc_end", lr20xx_set_standby(&s_dev, true));
    if (t.n + 3 < cap) {
        out[t.n++] = ']';
        out[t.n++] = '}';
        out[t.n] = 0;
    }
    s_retry_ms = hw_ms() + 5000;
    return t.n;
}

void radio_set_gain(uint8_t gain_step)
{
    if (gain_step <= 13) {
        s_want_gain = gain_step;
    }
}

void radio_use_testgen(bool on)
{
    s_testgen = on;
}

static uint64_t bytes_now(void)
{
    __disable_irq();
    const uint64_t b = s_rd.bytes;
    __enable_irq();
    return b;
}

void radio_poll(void)
{
    const uint32_t now = hw_ms();
    // CPU accounting for the two interrupt paths, once a second.
    if (now - s_load_last_ms >= 1000) {
        // Wall-clock denominator: the cycle counter stops while the core sleeps.
        const uint32_t us = hw_us();
        const float span = (float)(us - s_load_t0_us) * 64.f;
        __disable_irq();
        const uint32_t rc = s_reader_cycles, cc = s_convert_cycles;
        s_reader_cycles = s_convert_cycles = 0;
        __enable_irq();
        s_reader_load = (float)rc / span;
        s_convert_load = (float)cc / span;
        s_load_t0_us = us;
        s_load_last_ms = now;
        if (s_pow_n) {
            __disable_irq();
            const float p = s_pow_acc / (float)s_pow_n;
            s_pow_acc = 0;
            s_pow_n = 0;
            __enable_irq();
            s_level_dbfs = 10.f * log10f(p / (32768.f * 32768.f) + 1e-15f);
        }
    }
    if (s_testgen) {
        return;
    }
    if (!s_running && !s_need_restart) {
        // A failed start (no chip answering, TCXO not up...): try again
        // after 100 ms, then every 5 s, as the W12 reader retries a sick chip.
        if (!s_chip_ok && s_sessions + s_fail_logs > 0 && (int32_t)(now - s_retry_ms) >= 0) {
            radio_start(s_freq, s_gain);
        }
        return;
    }
    if (s_need_restart) {
        if (s_isr_err) {
            log_printf("radio: read error %s (stat %02x %02x): new session", err_name(s_isr_err),
                       s_dev.last_stat[0], s_dev.last_stat[1]);
            s_last_err = s_isr_err;
            s_isr_err = 0;
        } else {
            char n64[21];
            log_printf("radio: FIFO loss after %s B (level %u, rx flags 0x%02x): new session",
                       u64s(s_rd.bytes, n64), s_rd.last_level, s_rd.last_rx_flags);
        }
        s_bytes_total += bytes_now();
        s_last_bytes = 0;
        if (radio_start(s_freq, s_gain) != LR20XX_OK) {
            ++s_errors;
        }
        return;
    }
    const uint64_t b = bytes_now();
    if (b != s_last_bytes) {
        s_last_bytes = b;
        s_last_data_ms = now;
    } else if (now - s_last_data_ms > 100) {
        // The chip stopped filling the FIFO (left RX, lost the route...): no
        // loss flag fires on an empty FIFO, so restart.
        ++s_stalls;
        log_printf("radio: no samples for 100 ms (level %u, stat %02x %02x): new session", s_rd.last_level,
                   s_dev.last_stat[0], s_dev.last_stat[1]);
        s_bytes_total += b;
        s_last_bytes = 0;
        radio_start(s_freq, s_gain);
        return;
    }
    // Rate against the nRF52840's crystal: least squares of cumulative pairs
    // against time, one point per second (the slope is the rate; set-up and
    // the first FIFO level land in the intercept).
    const uint32_t us = hw_us();
    s_sess_us += us - s_sess_us_last;
    s_sess_us_last = us;
    if (now - s_last_fit_ms >= 1000) {
        s_last_fit_ms = now;
        const double t = (double)s_sess_us * 1e-6;
        const double nn = (double)b / 4.0 + s_rd.residual / 4.0;
        fit_t += t;
        fit_n += nn;
        fit_tt += t * t;
        fit_tn += t * nn;
        ++fit_k;
        const double den = fit_k * fit_tt - fit_t * fit_t;
        if (fit_k >= 4 && den > 0) {
            const double r = (fit_k * fit_tn - fit_t * fit_n) / den;
            if (r > RADIO_NOMINAL_RATE * 0.9 && r < RADIO_NOMINAL_RATE * 1.1) {
                s_rate = r;
            }
        }
    }
}

void radio_get_status(radio_status_t *st)
{
    memset(st, 0, sizeof(*st));
    st->chip_ok = s_chip_ok;
    st->running = s_running || s_testgen;
    st->rom_major = s_dev.rom_major;
    st->rom_minor = s_dev.rom_minor;
    st->last_err = s_last_err;
    st->last_failed_op = s_last_failed_op;
    st->chip_errors = s_dev.errors_after_setup;
    st->route_stat = s_dev.route_stat;
    st->clear_fifo_stat = s_dev.clear_fifo_stat;
    st->freq_hz = s_freq;
    st->gain_step = s_gain;
    st->sessions = s_sessions;
    st->losses = s_losses;
    st->errors = s_errors;
    st->stalls = s_stalls;
    st->frame_drops = s_frame_drops;
    st->peak_fifo = s_rd.peak_level;
    st->bytes = s_bytes_total + bytes_now();
    st->rate = s_testgen ? RADIO_NOMINAL_RATE : s_rate;
    st->level_dbfs = s_level_dbfs;
    st->reader_load = s_reader_load;
    st->convert_load = s_convert_load;
    st->session_ms = s_session_ms;
}
