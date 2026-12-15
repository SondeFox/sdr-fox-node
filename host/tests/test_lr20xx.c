// SPDX-License-Identifier: Apache-2.0
//
// LR20xx command layer against a mock chip. The mock decodes every SPI
// frame, keeps the state the raw-capture rules depend on, and flags any frame
// that breaks them (documented constraints from the datasheet, lr2021-sdr and
// SoapyLR20xx). Its FIFO fills in virtual time with a CS16 tone, so the drain
// loop's framing, carry-over, flag checks and loss detection are exercised.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lr20xx.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int failures;
#define CHECK(c)                                                                \
    do {                                                                        \
        if (!(c)) {                                                             \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);      \
            ++failures;                                                         \
        }                                                                       \
    } while (0)

// ------------------------------------------------------------------ mock chip

enum { M_STBY_RC, M_STBY_XOSC, M_RX };

typedef struct {
    // configuration of the mock
    uint8_t rom_major, rom_minor;
    uint32_t patch_marker;
    double rate;         // complex samples/s once in RX
    double tone_hz;
    double spi_hz;
    // state
    int mode;
    double t_us;         // virtual time
    double rx_t0_us;     // time the FIFO started filling
    double fifo_read_pairs_bytes; // bytes consumed from the stream
    uint32_t regs_base, regs_size;
    bool routed;
    bool route_reports_error;
    bool calib_after_fifo_map;
    bool fifo_mapped;
    int gain;            // -1 = not set
    bool gain_before_rx;
    bool overflow;
    bool pending_read;
    uint16_t pending_op;
    uint8_t pending_params[16];
    uint8_t last_result; // status bits for the next frame
    // observations
    int violations;
    char last_violation[128];
    int frames;
    int fifo_frames;
    int bad_fifo_frame_len;
    int flag_reads;
    double max_bytes_between_flag_checks;
    double bytes_since_flag_check;
    uint16_t op_log[256];
    int n_ops;
    uint8_t dio_func[12];
    // reference oscillator
    bool has_tcxo;       // board clocks the chip from a TCXO the chip must power
    bool tcxo_dead;      // ... and that TCXO never starts
    bool tcxo_on;
    uint8_t tcxo_tune;
    uint32_t tcxo_ticks;
    uint16_t errors;     // GetErrors
    uint16_t bad_cal_cell; // CalibFE fails on this 4 MHz cell (0 = none)
    uint16_t cal_cells[4];
    int n_cal;
} mock_t;

static void violate(mock_t *m, const char *why)
{
    m->violations++;
    snprintf(m->last_violation, sizeof(m->last_violation), "%s", why);
}

static double produced_bytes(mock_t *m)
{
    if (m->mode != M_RX || !m->routed) return 0;
    return floor((m->t_us - m->rx_t0_us) * 1e-6 * m->rate) * 4.0;
}

static uint32_t fifo_level(mock_t *m)
{
    double lvl = produced_bytes(m) - m->fifo_read_pairs_bytes;
    if (lvl >= 1024) {
        if (!m->overflow && getenv("LRDBG")) fprintf(stderr, "    OVERFLOW at t=%.0f produced=%.0f consumed=%.0f\n", m->t_us - m->rx_t0_us, produced_bytes(m), m->fifo_read_pairs_bytes);
        m->overflow = true;
        return 1024;
    }
    return lvl < 0 ? 0 : (uint32_t)lvl;
}

static uint8_t stream_byte(mock_t *m, uint64_t idx)
{
    // CS16 little-endian, I then Q, tone at tone_hz, amplitude 3000.
    uint64_t pair = idx / 4;
    double ph = 2 * M_PI * m->tone_hz * (double)pair / m->rate;
    int16_t v = (int16_t)lrint(3000 * ((idx % 4) < 2 ? cos(ph) : sin(ph)));
    return (idx % 2) == 0 ? (uint8_t)(v & 0xFF) : (uint8_t)((uint16_t)v >> 8);
}

static void exec_cmd(mock_t *m, uint16_t op, const uint8_t *p, size_t n, uint8_t *resp, size_t *resp_len)
{
    if (m->n_ops < 256) m->op_log[m->n_ops++] = op;
    m->last_result = LR20XX_STAT1_CMD_OK;
    *resp_len = 0;
    switch (op) {
    case LR20XX_OP_GET_VERSION:
        resp[0] = m->rom_major; resp[1] = m->rom_minor; *resp_len = 2; break;
    case LR20XX_OP_SET_STANDBY:
        m->mode = p[0] ? M_STBY_XOSC : M_STBY_RC; break;
    case LR20XX_OP_SET_REG_MODE:
        if (m->mode == M_RX) violate(m, "SetRegMode in RX");
        break;
    case LR20XX_OP_CALIBRATE:
        // Calibration runs on the HF clock: on a TCXO board it only starts
        // once the chip powers the TCXO.
        if (m->has_tcxo && (!m->tcxo_on || m->tcxo_dead)) m->errors |= LR20XX_ERROR_HF_XOSC_START;
        m->t_us += 3000; break;
    case LR20XX_OP_SET_TCXO_MODE:
        if (m->mode != M_STBY_RC) violate(m, "SetTcxoMode outside standby RC");
        if (n != 5) violate(m, "SetTcxoMode payload length");
        m->tcxo_on = true;
        m->tcxo_tune = p[0];
        m->tcxo_ticks = ((uint32_t)p[1] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 8) | p[4];
        break;
    case LR20XX_OP_GET_ERRORS:
        resp[0] = (uint8_t)(m->errors >> 8); resp[1] = (uint8_t)m->errors; *resp_len = 2; break;
    case LR20XX_OP_CLEAR_ERRORS:
        m->errors = 0; break;
    case LR20XX_OP_SET_DIO_FUNCTION:
        if (m->mode != M_STBY_RC) violate(m, "SetDioFunction outside standby RC");
        if (p[0] >= 5 && p[0] <= 11) m->dio_func[p[0]] = p[1];
        break;
    case LR20XX_OP_CALIB_FE: {
        if (m->fifo_mapped) m->calib_after_fifo_map = true;
        const uint16_t cell = (uint16_t)((p[0] << 8) | p[1]);
        if (m->n_cal < 4) m->cal_cells[m->n_cal++] = cell;
        if (m->bad_cal_cell && cell == m->bad_cal_cell) {
            // As an X1 did at 404 MHz with a sonde on it: fails, GetErrors 0x4000.
            m->last_result = LR20XX_STAT1_CMD_FAIL;
            m->errors |= 0x4000;
            break;
        }
        m->t_us += 10600; break;
    }
    case LR20XX_OP_SET_RX_PATH:
        if (m->mode == M_RX) violate(m, "SetRxPath in RX (ROM 1.24 takes it in standby only)");
        break;
    case LR20XX_OP_RAW_ROUTE:
        if (m->mode == M_RX) violate(m, "route command in RX");
        if (n != 11 || p[5] != 0x0A) violate(m, "unexpected route payload");
        m->routed = true;
        if (m->route_reports_error) m->last_result = LR20XX_STAT1_CMD_FAIL;
        break;
    case LR20XX_OP_WRITE_REG_MEM32: {
        uint32_t a = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
        uint32_t v = ((uint32_t)p[3] << 24) | ((uint32_t)p[4] << 16) | ((uint32_t)p[5] << 8) | p[6];
        if (a == LR20XX_RXFIFO_BASE_REG) { m->regs_base = v; m->fifo_mapped = true; }
        if (a == LR20XX_RXFIFO_SIZE_REG) m->regs_size = v;
        break;
    }
    case LR20XX_OP_READ_REG_MEM32: {
        uint32_t a = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
        uint32_t v = 0xEFDC5BC3u; // R1.5: RAM is random after reset
        if (a == LR20XX_RAW_PATCH_MARKER_ADDR) v = m->patch_marker;
        if (a == LR20XX_RXFIFO_BASE_REG) v = m->regs_base & 0xFFFF; // alias bit dropped
        if (a == LR20XX_RXFIFO_SIZE_REG) v = m->regs_size;
        resp[0] = v >> 24; resp[1] = v >> 16; resp[2] = v >> 8; resp[3] = v; *resp_len = 4;
        break;
    }
    case LR20XX_OP_SET_RX:
        m->mode = M_RX; m->rx_t0_us = m->t_us; m->fifo_read_pairs_bytes = 0; m->overflow = false; break;
    case LR20XX_OP_SET_AGC_GAIN_MANUAL:
        if (m->mode != M_RX) m->gain_before_rx = true;
        m->gain = p[0]; break;
    case LR20XX_OP_CLEAR_RX_FIFO:
        // Discard everything produced so far (whole pairs).
        m->fifo_read_pairs_bytes = produced_bytes(m); m->overflow = false; break;
    case LR20XX_OP_CLEAR_FIFO_IRQ_FLAGS:
        if (p[0] & 0x30) m->overflow = false; break;
    case LR20XX_OP_GET_RX_FIFO_LEVEL: {
        uint32_t l = fifo_level(m);
        resp[0] = l >> 8; resp[1] = l; *resp_len = 2; break;
    }
    case LR20XX_OP_GET_FIFO_IRQ_FLAGS:
        fifo_level(m);
        resp[0] = m->overflow ? 0x18 : 0x00; resp[1] = 0; *resp_len = 2;
        m->flag_reads++;
        if (m->bytes_since_flag_check > m->max_bytes_between_flag_checks)
            m->max_bytes_between_flag_checks = m->bytes_since_flag_check;
        m->bytes_since_flag_check = 0;
        break;
    default:
        break;
    }
}

static bool is_read_op(uint16_t op)
{
    switch (op) {
    case LR20XX_OP_GET_VERSION: case LR20XX_OP_READ_REG_MEM32: case LR20XX_OP_GET_RX_FIFO_LEVEL:
    case LR20XX_OP_GET_FIFO_IRQ_FLAGS: case LR20XX_OP_GET_ERRORS: case LR20XX_OP_GET_RSSI_INST:
        return true;
    default:
        return false;
    }
}

static int mock_xfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len)
{
    mock_t *m = ctx;
    m->frames++;
    const bool fifo_frame = len >= 2 && tx[0] == 0x00 && tx[1] == 0x01;
    const double dt = (fifo_frame ? 40.0 : 17.0) + len * 8.0 / m->spi_hz * 1e6; // overhead (R2.34) + bits
    const bool is_fifo = len >= 2 && !m->pending_read && tx[0] == 0x00 && tx[1] == 0x01;
    // A FIFO read drains while it clocks; check the level at frame start.
    if (!is_fifo) m->t_us += dt;
    uint8_t dummy[2048];
    if (!rx) rx = dummy;
    memset(rx, 0, len);
    rx[0] = (uint8_t)(m->last_result | 0x01);
    if (len > 1) rx[1] = 0x00;

    if (m->pending_read) {
        // Response frame: stat1 stat2 then response bytes.
        uint8_t resp[16];
        size_t rl;
        exec_cmd(m, m->pending_op, m->pending_params, sizeof(m->pending_params), resp, &rl);
        m->pending_read = false;
        rx[0] = (uint8_t)(LR20XX_STAT1_CMD_DAT | 0x01);
        for (size_t i = 0; i + 2 < len && i < rl; ++i) rx[2 + i] = resp[i];
        return 0;
    }
    if (len < 2) return 0;
    const uint16_t op = (uint16_t)((tx[0] << 8) | tx[1]);
    if (op == LR20XX_OP_NOP) {
        return 0; // status of the previous write is in rx[0]
    }
    if (op == LR20XX_OP_READ_RX_FIFO) {
        m->fifo_frames++;
        if (len % 4) m->bad_fifo_frame_len++;
        uint32_t lvl = fifo_level(m);
        size_t n = len - 2;
        if (n > lvl) violate(m, "FIFO read beyond level");
        for (size_t i = 0; i < n; ++i) rx[2 + i] = stream_byte(m, (uint64_t)(m->fifo_read_pairs_bytes + i));
        m->fifo_read_pairs_bytes += (double)n;
        m->bytes_since_flag_check += (double)n;
        m->t_us += dt;
        return 0;
    }
    if (is_read_op(op)) {
        m->pending_read = true;
        m->pending_op = op;
        memset(m->pending_params, 0, sizeof(m->pending_params));
        memcpy(m->pending_params, tx + 2, len - 2 < 16 ? len - 2 : 16);
        return 0;
    }
    uint8_t resp[16];
    size_t rl;
    exec_cmd(m, op, tx + 2, len - 2, resp, &rl);
    return 0;
}

static int mock_wait_busy(void *ctx, uint32_t t) { (void)ctx; (void)t; return 0; }
static void mock_reset(void *ctx, bool a)
{
    mock_t *m = ctx;
    if (!a) {
        m->mode = M_STBY_RC; m->routed = false; m->fifo_mapped = false; m->gain = -1;
        m->regs_base = 0x804000; m->regs_size = 0xFC; m->pending_read = false;
        m->tcxo_on = false; m->errors = 0; // a reset turns the TCXO supply off
    }
}
static void mock_delay(void *ctx, uint32_t us) { ((mock_t *)ctx)->t_us += us; }
// Reset that leaves a start error latched (as if the chip tried its HF clock
// at boot before the TCXO supply was on).
static void mock_delay_reset_keep_errors(void *ctx, bool a)
{
    mock_t *m = ctx;
    uint16_t e = m->errors;
    mock_reset(ctx, a);
    if (!a) m->errors = e;
}

static void mock_init(mock_t *m)
{
    memset(m, 0, sizeof(*m));
    m->rom_major = 0x01; m->rom_minor = 0x18;
    m->patch_marker = 0xEFDC5BC3u;
    m->rate = 250000; m->tone_hz = 10000; m->spi_hz = 16e6;
    m->gain = -1;
    m->last_result = LR20XX_STAT1_CMD_OK;
}

static lr20xx_hal_t hal_for(mock_t *m)
{
    lr20xx_hal_t h = {.ctx = m, .xfer = mock_xfer, .wait_busy = mock_wait_busy,
                      .set_reset = mock_reset, .delay_us = mock_delay};
    return h;
}

static const uint8_t W12_HIGH[] = {11};
static const uint8_t W12_LOW[] = {5, 6, 9, 10};

static lr20xx_raw_cfg_t w12_cfg(void)
{
    lr20xx_raw_cfg_t c = {.freq_hz = 403000000u, .bw_code = LR20XX_LORA_BW_62K5, .gain_step = 12,
                          .dio_high = W12_HIGH, .n_dio_high = 1, .dio_low = W12_LOW, .n_dio_low = 4};
    return c;
}

// Seeed MeshTracker X1: no RF-switch DIOs, TCXO at 1.6 V.
static lr20xx_raw_cfg_t x1_cfg(void)
{
    lr20xx_raw_cfg_t c = {.freq_hz = 928000000u, .bw_code = LR20XX_LORA_BW_62K5, .gain_step = 12,
                          .tcxo_start_us = 1000, .tcxo_tune = LR20XX_TCXO_1V6};
    return c;
}

// ----------------------------------------------------------------- tests

static int op_index(const mock_t *m, uint16_t op, int from)
{
    for (int i = from; i < m->n_ops; ++i) if (m->op_log[i] == op) return i;
    return -1;
}

static void test_session_start(void)
{
    static mock_t m;
    mock_init(&m);
    lr20xx_t d;
    lr20xx_hal_t h = hal_for(&m);
    lr20xx_init(&d, &h);
    lr20xx_raw_cfg_t c = w12_cfg();
    lr20xx_raw_reader_t r;
    int err = lr20xx_raw_start(&d, &c, &r);
    CHECK(err == LR20XX_OK);
    CHECK(m.violations == 0);
    if (m.violations) fprintf(stderr, "  violation: %s\n", m.last_violation);
    CHECK(!m.calib_after_fifo_map);
    CHECK(!m.gain_before_rx);
    CHECK(m.gain == 12);
    CHECK(m.mode == M_RX && m.routed);
    CHECK(m.regs_base == LR20XX_RXFIFO_EXT_BASE && m.regs_size == LR20XX_RXFIFO_EXT_SIZE);
    CHECK((m.dio_func[11] & 0xF0) == LR20XX_DIO_FUNC_GPIO_HIGH);
    CHECK((m.dio_func[9] & 0xF0) == LR20XX_DIO_FUNC_GPIO_LOW && (m.dio_func[10] & 0xF0) == LR20XX_DIO_FUNC_GPIO_LOW);
    CHECK((m.dio_func[5] & 0x0F) == LR20XX_DIO_PULL_UP); // DIO5 only accepts pull-up
    // Order: version first; CalibFE before the FIFO remap; route before SetRx;
    // gain after SetRx; ClearRxFifo last-ish.
    int iv = op_index(&m, LR20XX_OP_GET_VERSION, 0);
    int ical = op_index(&m, LR20XX_OP_CALIB_FE, 0);
    int iroute = op_index(&m, LR20XX_OP_RAW_ROUTE, 0);
    int irx = op_index(&m, LR20XX_OP_SET_RX, 0);
    int igain = op_index(&m, LR20XX_OP_SET_AGC_GAIN_MANUAL, 0);
    int iclr = op_index(&m, LR20XX_OP_CLEAR_RX_FIFO, 0);
    CHECK(iv == 0);
    CHECK(ical > iv && iroute > ical && irx > iroute && igain > irx && iclr > igain);
    // A crystal board never sees SetTcxoMode (the W12 sequence is unchanged).
    CHECK(op_index(&m, LR20XX_OP_SET_TCXO_MODE, 0) < 0);
}

static void test_tcxo_session(void)
{
    static mock_t m;
    lr20xx_t d;
    lr20xx_raw_reader_t r;
    lr20xx_raw_cfg_t c = x1_cfg();
    mock_init(&m);
    m.has_tcxo = true;
    lr20xx_hal_t h = hal_for(&m);
    lr20xx_init(&d, &h);
    CHECK(lr20xx_raw_start(&d, &c, &r) == LR20XX_OK);
    CHECK(m.violations == 0);
    if (m.violations) fprintf(stderr, "  violation: %s\n", m.last_violation);
    CHECK(m.tcxo_on && m.tcxo_tune == LR20XX_TCXO_1V6);
    CHECK(m.tcxo_ticks == 32000); // 1 ms in 32 MHz cycles (measured unit on the X1)
    CHECK(m.errors == 0);
    CHECK(m.mode == M_RX && m.routed && m.gain == 12);
    int itcxo = op_index(&m, LR20XX_OP_SET_TCXO_MODE, 0);
    int ical = op_index(&m, LR20XX_OP_CALIBRATE, 0);
    CHECK(itcxo > 0 && ical > itcxo);
    // A stale start error from before the TCXO was powered is cleared first.
    mock_init(&m);
    m.has_tcxo = true;
    h = hal_for(&m);
    lr20xx_init(&d, &h);
    lr20xx_reset(&d);
    m.errors = LR20XX_ERROR_HF_XOSC_START;
    lr20xx_hal_t h2 = h;
    h2.set_reset = mock_delay_reset_keep_errors;
    lr20xx_init(&d, &h2);
    CHECK(lr20xx_raw_start(&d, &c, &r) == LR20XX_OK);
    CHECK(op_index(&m, LR20XX_OP_CLEAR_ERRORS, 0) >= 0);
    CHECK(m.errors == 0);
    // A TCXO that never starts fails the session before the route.
    mock_init(&m);
    m.has_tcxo = true;
    m.tcxo_dead = true;
    h = hal_for(&m);
    lr20xx_init(&d, &h);
    CHECK(lr20xx_raw_start(&d, &c, &r) == LR20XX_ERR_XOSC);
    CHECK(!m.routed);
    CHECK(d.errors_after_setup & LR20XX_ERROR_HF_XOSC_START);
    CHECK(d.failed_op == LR20XX_OP_CALIBRATE);
}

static void test_calib_fe_fallback(void)
{
    static mock_t m;
    lr20xx_t d;
    lr20xx_raw_reader_t r;
    lr20xx_raw_cfg_t c = x1_cfg();
    // 404.0 MHz is on cell 101; the next-nearest is tried first, above on a
    // tie: 408 MHz (cell 102).
    mock_init(&m);
    m.has_tcxo = true;
    m.bad_cal_cell = 101;
    lr20xx_hal_t h = hal_for(&m);
    lr20xx_init(&d, &h);
    c.freq_hz = 404000000u;
    CHECK(lr20xx_raw_start(&d, &c, &r) == LR20XX_OK);
    CHECK(m.n_cal == 2 && m.cal_cells[0] == 101 && m.cal_cells[1] == 102);
    CHECK(d.cal_freq_hz == 408000000u);
    CHECK(m.errors == 0);
    CHECK(m.mode == M_RX && m.routed);
    // 402.1 MHz: also cell 101, the nearer neighbour is 400 MHz (cell 100).
    mock_init(&m);
    m.has_tcxo = true;
    m.bad_cal_cell = 101;
    h = hal_for(&m);
    lr20xx_init(&d, &h);
    c.freq_hz = 402100000u;
    CHECK(lr20xx_raw_start(&d, &c, &r) == LR20XX_OK);
    CHECK(m.n_cal == 2 && m.cal_cells[1] == 100 && d.cal_freq_hz == 400000000u);
    // A good cell calibrates once, at the frequency itself.
    mock_init(&m);
    m.has_tcxo = true;
    h = hal_for(&m);
    lr20xx_init(&d, &h);
    c.freq_hz = 404000000u;
    CHECK(lr20xx_raw_start(&d, &c, &r) == LR20XX_OK);
    CHECK(m.n_cal == 1 && m.cal_cells[0] == 101 && d.cal_freq_hz == 404000000u);
}

static void test_rom_and_patch_gates(void)
{
    static mock_t m;
    lr20xx_t d;
    lr20xx_raw_reader_t r;
    lr20xx_raw_cfg_t c = w12_cfg();
    mock_init(&m);
    m.rom_minor = 0x17;
    lr20xx_hal_t h = hal_for(&m);
    lr20xx_init(&d, &h);
    CHECK(lr20xx_raw_start(&d, &c, &r) == LR20XX_ERR_VERSION);
    CHECK(!m.routed);
    // A stale marker in uncleared RAM must not block a freshly reset chip.
    mock_init(&m);
    m.patch_marker = LR20XX_RAW_PATCH_MARKER;
    h = hal_for(&m);
    lr20xx_init(&d, &h);
    CHECK(lr20xx_raw_start(&d, &c, &r) == LR20XX_OK);
    CHECK(d.patch_marker == LR20XX_RAW_PATCH_MARKER);
    // A failing route command is fatal (both hardware-tested drivers).
    mock_init(&m);
    m.route_reports_error = true;
    h = hal_for(&m);
    lr20xx_init(&d, &h);
    CHECK(lr20xx_raw_start(&d, &c, &r) == LR20XX_ERR_STATUS);
    CHECK(d.failed_op == LR20XX_OP_RAW_ROUTE);
}

static double pair_phase_step_err(const int16_t *iq, size_t n, double rate, double tone)
{
    // Max deviation of the per-sample phase step from the expected one.
    double want = 2 * M_PI * tone / rate, worst = 0;
    for (size_t k = 1; k < n; ++k) {
        double re = (double)iq[2 * k] * iq[2 * k - 2] + (double)iq[2 * k + 1] * iq[2 * k - 1];
        double im = (double)iq[2 * k + 1] * iq[2 * k - 2] - (double)iq[2 * k] * iq[2 * k - 1];
        double e = fabs(atan2(im, re) - want);
        if (e > worst) worst = e;
    }
    return worst;
}

static void drain_run(double wake_us, double spi_hz);

static void test_drain_continuous(void)
{
    drain_run(600, 16e6); // firmware cadence
    drain_run(800, 16e6); // slow wakes: still no loss
    drain_run(300, 16e6); // fast wakes: smaller reads, still continuous
}

static void drain_run(double wake_us, double spi_hz)
{
    static mock_t m;
    mock_init(&m);
    m.spi_hz = spi_hz;
    lr20xx_t d;
    lr20xx_hal_t h = hal_for(&m);
    lr20xx_init(&d, &h);
    lr20xx_raw_cfg_t c = w12_cfg();
    lr20xx_raw_reader_t r;
    CHECK(lr20xx_raw_start(&d, &c, &r) == LR20XX_OK);

    static uint8_t buf[2 + 1024];
    static int16_t out[2 * 300000];
    size_t total = 0;
    bool lost_any = false;
    const double t_end = m.t_us + 1e6; // one second
    double next_wake = m.t_us;
    while (m.t_us < t_end) {
        // Periodic timer, like the firmware's esp_timer: wake at fixed
        // intervals; if a drain overran, the next wake is immediate.
        if (m.t_us < next_wake) m.t_us = next_wake;
        next_wake += wake_us;
        size_t got = 0;
        bool lost = false;
        int err = lr20xx_raw_drain(&d, &r, buf, sizeof(buf), out + 2 * total, 300000 - total, &got, &lost);
        CHECK(err == LR20XX_OK);
        total += got;
        lost_any |= lost;
        if (getenv("LRDBG") && r.reads < 12) fprintf(stderr, "    t=%.0f got=%zu lost=%d level=%u reads=%u produced=%.0f consumed=%.0f\n", m.t_us - m.rx_t0_us, got, lost, r.last_level, r.reads, produced_bytes(&m), m.fifo_read_pairs_bytes);
    }
    CHECK(!lost_any);
    CHECK(m.violations == 0);
    if (m.violations) fprintf(stderr, "  violation: %s\n", m.last_violation);
    CHECK(m.bad_fifo_frame_len == 0);
    CHECK(m.max_bytes_between_flag_checks <= 1024);
    CHECK(total > 245000 && total < 255000);
    double err = pair_phase_step_err(out, total, m.rate, m.tone_hz);
    fprintf(stderr, "  wake %.0f us: %zu pairs, %d FIFO frames, %d flag reads, peak level %u, max phase-step error %.2e rad\n",
            wake_us, total, m.fifo_frames, m.flag_reads, r.peak_level, err);
    CHECK(err < 1e-3); // no lost or duplicated byte anywhere (carry-over works)
}

static void test_drain_detects_overflow(void)
{
    static mock_t m;
    mock_init(&m);
    lr20xx_t d;
    lr20xx_hal_t h = hal_for(&m);
    lr20xx_init(&d, &h);
    lr20xx_raw_cfg_t c = w12_cfg();
    lr20xx_raw_reader_t r;
    CHECK(lr20xx_raw_start(&d, &c, &r) == LR20XX_OK);
    static uint8_t buf[2 + 1024];
    static int16_t out[2 * 4096];
    size_t got;
    bool lost;
    m.t_us += 6000; // reader stalled 6 ms: 6 KB produced into a 1 KB FIFO
    CHECK(lr20xx_raw_drain(&d, &r, buf, sizeof(buf), out, 4096, &got, &lost) == LR20XX_OK);
    CHECK(lost);
}

static void test_unpacker_carry(void)
{
    lr20xx_cs16_unpacker_t u;
    lr20xx_cs16_reset(&u);
    const uint8_t b[] = {0x34, 0x12, 0xCD, 0xAB, 0x01, 0x00, 0xFF, 0xFF};
    int16_t out[8];
    size_t p = lr20xx_cs16_unpack(&u, b, 3, out, 4);
    CHECK(p == 0);
    p = lr20xx_cs16_unpack(&u, b + 3, 5, out, 4);
    CHECK(p == 2);
    CHECK(out[0] == 0x1234 && out[1] == (int16_t)0xABCD && out[2] == 1 && out[3] == -1);
}

int main(void)
{
    struct { const char *name; void (*fn)(void); } tests[] = {
        {"lr20xx_session_start", test_session_start},
        {"lr20xx_rom_gate_and_status_exceptions", test_rom_and_patch_gates},
        {"lr20xx_tcxo_session", test_tcxo_session},
        {"lr20xx_calib_fe_fallback", test_calib_fe_fallback},
        {"lr20xx_drain_continuous", test_drain_continuous},
        {"lr20xx_drain_detects_overflow", test_drain_detects_overflow},
        {"lr20xx_unpacker_carry", test_unpacker_carry},
    };
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        int before = failures;
        tests[i].fn();
        fprintf(stderr, "%s %s\n", failures == before ? "ok  " : "FAIL", tests[i].name);
    }
    fprintf(stderr, "%s (%d failure%s)\n", failures ? "FAILED" : "PASSED", failures,
            failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
