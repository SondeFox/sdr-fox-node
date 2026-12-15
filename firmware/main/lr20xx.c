// SPDX-License-Identifier: Apache-2.0
//
// Provenance:
//  - opcodes, parameter layouts, SPI framing: Semtech LR2021/LR2022/LR2012
//    datasheet V2.1, cross-checked against RadioLib's LR2021 module (MIT,
//    Jan Gromes et al.).
//  - raw I/Q route: facts from lr2021-sdr (MIT) and SoapyLR20xx (MIT)
//    documentation; see fe_lr2021.c.
#include "lr20xx.h"

#include <string.h>

#define BUSY_TIMEOUT_US 100000u
#define MAX_PARAMS 32u

static int status_result(lr20xx_t *d, const uint8_t stat[2])
{
    d->last_stat[0] = stat[0];
    d->last_stat[1] = stat[1];
    if ((stat[0] == 0x00 && stat[1] == 0x00) || (stat[0] == 0xFF && stat[1] == 0xFF)) {
        return LR20XX_ERR_NO_CHIP;
    }
    const uint8_t r = stat[0] & LR20XX_STAT1_CMD_MASK;
    if (r == LR20XX_STAT1_CMD_FAIL || r == LR20XX_STAT1_CMD_PERR) {
        return LR20XX_ERR_STATUS;
    }
    return LR20XX_OK;
}

void lr20xx_init(lr20xx_t *d, const lr20xx_hal_t *hal)
{
    memset(d, 0, sizeof(*d));
    d->hal = *hal;
}

void lr20xx_reset(lr20xx_t *d)
{
    // Datasheet: NRESET low for at least 100 us; the chip is ready when BUSY
    // falls (boot takes a few ms).
    d->hal.set_reset(d->hal.ctx, true);
    d->hal.delay_us(d->hal.ctx, 200);
    d->hal.set_reset(d->hal.ctx, false);
    d->hal.delay_us(d->hal.ctx, 1000);
    d->hal.wait_busy(d->hal.ctx, BUSY_TIMEOUT_US);
    d->cal_freq_hz = 0;
}

static int xfer(lr20xx_t *d, const uint8_t *tx, uint8_t *rx, size_t n)
{
    if (d->hal.wait_busy(d->hal.ctx, BUSY_TIMEOUT_US) != 0) {
        return LR20XX_ERR_BUSY;
    }
    if (d->hal.xfer(d->hal.ctx, tx, rx, n) != 0) {
        d->spi_errors++;
        return LR20XX_ERR_SPI;
    }
    return LR20XX_OK;
}

// Write command; the result of a write is reported in the status of the
// *next* transaction, so check it with a NOP read when it matters.
static int write_nocheck(lr20xx_t *d, uint16_t op, const uint8_t *params, size_t n)
{
    uint8_t tx[2 + MAX_PARAMS];
    uint8_t rx[2 + MAX_PARAMS];
    if (n > MAX_PARAMS) {
        return LR20XX_ERR_ARG;
    }
    tx[0] = (uint8_t)(op >> 8);
    tx[1] = (uint8_t)op;
    d->last_op = op;
    if (n) {
        memcpy(tx + 2, params, n);
    }
    int err = xfer(d, tx, rx, 2 + n);
    if (err) {
        return err;
    }
    d->last_stat[0] = rx[0];
    d->last_stat[1] = rx[1];
    return LR20XX_OK;
}

static int check_last(lr20xx_t *d)
{
    uint8_t tx[2] = {0, 0}, rx[2];
    int err = xfer(d, tx, rx, 2);
    if (err) {
        return err;
    }
    return status_result(d, rx);
}

int lr20xx_write(lr20xx_t *d, uint16_t op, const uint8_t *params, size_t n)
{
    int err = write_nocheck(d, op, params, n);
    if (!err) {
        err = check_last(d);
    }
    if (err) {
        d->failed_op = op;
    }
    return err;
}

int lr20xx_write_relaxed(lr20xx_t *d, uint16_t op, const uint8_t *params, size_t n, uint8_t *stat1)
{
    int err = write_nocheck(d, op, params, n);
    if (err) {
        return err;
    }
    uint8_t tx[2] = {0, 0}, rx[2];
    err = xfer(d, tx, rx, 2);
    if (err) {
        return err;
    }
    d->last_stat[0] = rx[0];
    d->last_stat[1] = rx[1];
    if (stat1) {
        *stat1 = rx[0];
    }
    if ((rx[0] == 0x00 && rx[1] == 0x00) || (rx[0] == 0xFF && rx[1] == 0xFF)) {
        return LR20XX_ERR_NO_CHIP;
    }
    return LR20XX_OK;
}

int lr20xx_read(lr20xx_t *d, uint16_t op, const uint8_t *params, size_t n, uint8_t *out, size_t out_len)
{
    uint8_t buf[2 + MAX_PARAMS];
    if (out_len > MAX_PARAMS) {
        return LR20XX_ERR_ARG;
    }
    int err = write_nocheck(d, op, params, n);
    if (err) {
        return err;
    }
    uint8_t tx[2 + MAX_PARAMS] = {0};
    err = xfer(d, tx, buf, 2 + out_len);
    if (err) {
        return err;
    }
    err = status_result(d, buf);
    if (err) {
        d->failed_op = op;
        return err;
    }
    memcpy(out, buf + 2, out_len);
    return LR20XX_OK;
}

int lr20xx_read_fifo(lr20xx_t *d, uint8_t *out, size_t len)
{
    // Single transaction: the two status bytes come back while the opcode is
    // clocked out, FIFO data follows. Caller passes len + 2 bytes of room in
    // `out`; data starts at out + 2.
    static uint8_t zeros[2 + 1024] = {0x00, 0x01}; // DRAM, not flash: SPI DMA reads it
    if (len + 2 > sizeof(zeros)) {
        return LR20XX_ERR_ARG;
    }
    return xfer(d, zeros, out, len + 2);
}

static void put_be(uint8_t *p, uint32_t v, int bytes)
{
    for (int i = bytes - 1; i >= 0; --i) {
        p[i] = (uint8_t)v;
        v >>= 8;
    }
}

static uint32_t get_be(const uint8_t *p, int bytes)
{
    uint32_t v = 0;
    for (int i = 0; i < bytes; ++i) {
        v = (v << 8) | p[i];
    }
    return v;
}

int lr20xx_write_regmem32(lr20xx_t *d, uint32_t addr, uint32_t value)
{
    uint8_t p[7];
    put_be(p, addr, 3);
    put_be(p + 3, value, 4);
    return lr20xx_write(d, LR20XX_OP_WRITE_REG_MEM32, p, sizeof(p));
}

int lr20xx_write_regmem_mask32(lr20xx_t *d, uint32_t addr, uint32_t mask, uint32_t value)
{
    uint8_t p[11];
    put_be(p, addr, 3);
    put_be(p + 3, mask, 4);
    put_be(p + 7, value, 4);
    return lr20xx_write(d, LR20XX_OP_WRITE_REG_MEM_MASK32, p, sizeof(p));
}

int lr20xx_read_regmem32(lr20xx_t *d, uint32_t addr, uint32_t *value)
{
    uint8_t p[4], r[4];
    put_be(p, addr, 3);
    p[3] = 1; // number of 32-bit words
    int err = lr20xx_read(d, LR20XX_OP_READ_REG_MEM32, p, sizeof(p), r, sizeof(r));
    if (!err) {
        *value = get_be(r, 4);
    }
    return err;
}

int lr20xx_get_version(lr20xx_t *d, uint8_t *major, uint8_t *minor)
{
    uint8_t r[2];
    int err = lr20xx_read(d, LR20XX_OP_GET_VERSION, NULL, 0, r, 2);
    if (!err) {
        d->rom_major = *major = r[0];
        d->rom_minor = *minor = r[1];
    }
    return err;
}

int lr20xx_get_errors(lr20xx_t *d, uint16_t *errors)
{
    uint8_t r[2];
    int err = lr20xx_read(d, LR20XX_OP_GET_ERRORS, NULL, 0, r, 2);
    if (!err) {
        *errors = (uint16_t)get_be(r, 2);
    }
    return err;
}

int lr20xx_clear_errors(lr20xx_t *d)
{
    return lr20xx_write(d, LR20XX_OP_CLEAR_ERRORS, NULL, 0);
}

int lr20xx_set_standby(lr20xx_t *d, bool xosc)
{
    uint8_t p = xosc ? 1 : 0;
    return lr20xx_write(d, LR20XX_OP_SET_STANDBY, &p, 1);
}

uint32_t lr20xx_tcxo_ticks(uint32_t start_us)
{
    // 32 MHz clock cycles, measured on an LR2021 ROM 1.24 (Seeed MeshTracker
    // X1): the standby-XOSC transition takes 0.1 / 1.0 / 2.0 ms for start
    // values 3277 / 32768 / 65536. RadioLib converts with 30.52 us per unit
    // (the LR11xx convention), which on this chip is ~1000x too short.
    const uint64_t t = (uint64_t)start_us * 32u;
    return t == 0 ? 1u : t > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)t;
}

int lr20xx_set_tcxo_mode(lr20xx_t *d, uint8_t tune, uint32_t start_time)
{
    // RadioLib LR2021::setTcxoMode: tune (3 bits), then the start time as a
    // 32-bit big-endian count of 32.768 kHz ticks.
    uint8_t p[5];
    p[0] = tune & 0x07;
    put_be(p + 1, start_time, 4);
    return lr20xx_write(d, LR20XX_OP_SET_TCXO_MODE, p, sizeof(p));
}

int lr20xx_set_dio_function(lr20xx_t *d, uint8_t dio, uint8_t func, uint8_t pull)
{
    uint8_t p[2] = {dio, (uint8_t)((func & 0xF0) | (pull & 0x0F))};
    return lr20xx_write(d, LR20XX_OP_SET_DIO_FUNCTION, p, 2);
}

int lr20xx_set_packet_type(lr20xx_t *d, uint8_t type)
{
    return lr20xx_write(d, LR20XX_OP_SET_PACKET_TYPE, &type, 1);
}

int lr20xx_set_rf_frequency(lr20xx_t *d, uint32_t hz)
{
    uint8_t p[4];
    put_be(p, hz, 4);
    int err = lr20xx_write(d, LR20XX_OP_SET_RF_FREQUENCY, p, 4);
    if (!err) {
        d->freq_hz = hz;
    }
    return err;
}

int lr20xx_calib_fe(lr20xx_t *d, uint32_t hz)
{
    // Three 16-bit entries: frequency in 4 MHz units (nearest), bit 15 = HF
    // path. Unused entries are 0.
    uint16_t cell = (uint16_t)((hz + 2000000u) / 4000000u);
    if (hz > 1500000000u) {
        cell |= 0x8000;
    }
    uint8_t p[6] = {(uint8_t)(cell >> 8), (uint8_t)cell, 0, 0, 0, 0};
    int err = lr20xx_write(d, LR20XX_OP_CALIB_FE, p, sizeof(p));
    if (!err) {
        d->cal_freq_hz = hz;
    }
    return err;
}

int lr20xx_set_rx_path(lr20xx_t *d, bool hf, uint8_t boost)
{
    uint8_t p[2] = {(uint8_t)(hf ? 1 : 0), (uint8_t)(boost & 0x07)};
    return lr20xx_write(d, LR20XX_OP_SET_RX_PATH, p, 2);
}

int lr20xx_set_lora_mod(lr20xx_t *d, uint8_t sf, uint8_t bw_code, uint8_t cr, uint8_t ldro)
{
    uint8_t p[2] = {(uint8_t)((sf << 4) | (bw_code & 0x0F)), (uint8_t)((cr << 4) | (ldro & 0x0F))};
    return lr20xx_write(d, LR20XX_OP_SET_LORA_MOD_PARAMS, p, 2);
}

int lr20xx_set_rx(lr20xx_t *d, uint32_t timeout)
{
    uint8_t p[3];
    put_be(p, timeout, 3);
    return lr20xx_write(d, LR20XX_OP_SET_RX, p, 3);
}

int lr20xx_set_gain_manual(lr20xx_t *d, uint8_t step)
{
    if (step > 13) {
        return LR20XX_ERR_ARG;
    }
    return lr20xx_write(d, LR20XX_OP_SET_AGC_GAIN_MANUAL, &step, 1);
}

int lr20xx_get_rssi_inst(lr20xx_t *d, float *dbm)
{
    uint8_t r[2];
    int err = lr20xx_read(d, LR20XX_OP_GET_RSSI_INST, NULL, 0, r, 2);
    if (!err) {
        // 9-bit value in half-dB steps: byte0 = bits 8..1, byte1 bit 7 = bit 0.
        uint16_t raw = (uint16_t)(((uint16_t)r[0] << 1) | (r[1] >> 7));
        *dbm = -(float)raw / 2.0f;
    }
    return err;
}

int lr20xx_get_rx_fifo_level(lr20xx_t *d, uint16_t *level)
{
    uint8_t r[2];
    int err = lr20xx_read(d, LR20XX_OP_GET_RX_FIFO_LEVEL, NULL, 0, r, 2);
    if (!err) {
        *level = (uint16_t)get_be(r, 2);
    }
    return err;
}

int lr20xx_get_fifo_irq_flags(lr20xx_t *d, uint8_t *rx_flags, uint8_t *tx_flags)
{
    uint8_t r[2];
    int err = lr20xx_read(d, LR20XX_OP_GET_FIFO_IRQ_FLAGS, NULL, 0, r, 2);
    if (!err) {
        if (rx_flags) *rx_flags = r[0];
        if (tx_flags) *tx_flags = r[1];
    }
    return err;
}

int lr20xx_clear_fifo_irq_flags(lr20xx_t *d, uint8_t rx_flags, uint8_t tx_flags)
{
    uint8_t p[2] = {rx_flags, tx_flags};
    return lr20xx_write(d, LR20XX_OP_CLEAR_FIFO_IRQ_FLAGS, p, 2);
}

int lr20xx_clear_rx_fifo(lr20xx_t *d)
{
    return lr20xx_write(d, LR20XX_OP_CLEAR_RX_FIFO, NULL, 0);
}

void lr20xx_cs16_reset(lr20xx_cs16_unpacker_t *u)
{
    u->have = 0;
}

size_t lr20xx_cs16_unpack(lr20xx_cs16_unpacker_t *u, const uint8_t *bytes, size_t n, int16_t *out,
                          size_t max_pairs)
{
    // CS16: I then Q, each int16 little-endian (I in the low halfword of a
    // little-endian 32-bit word).
    size_t pairs = 0;
    size_t i = 0;
    while (i < n && pairs < max_pairs) {
        if (u->have == 0 && n - i >= 4) {
            out[2 * pairs] = (int16_t)(bytes[i] | (bytes[i + 1] << 8));
            out[2 * pairs + 1] = (int16_t)(bytes[i + 2] | (bytes[i + 3] << 8));
            ++pairs;
            i += 4;
            continue;
        }
        u->carry[u->have++] = bytes[i++];
        if (u->have == 4) {
            out[2 * pairs] = (int16_t)(u->carry[0] | (u->carry[1] << 8));
            out[2 * pairs + 1] = (int16_t)(u->carry[2] | (u->carry[3] << 8));
            ++pairs;
            u->have = 0;
        }
    }
    return pairs;
}

// ------------------------------------------------------------------ raw I/Q
//
// Session set-up, from SoapyLR20xx docs/iq.md sections 2.1-2.2 (findings
// R1.1-R1.5, R2.1-R2.34; verified there on a Meshnology W12, ROM 1.24) and
// lr2021-sdr docs/protocol.md, docs/extended-fifo.md, docs/porting.md:
//
//   reset; GetVersion == 1.24; [0x800FF8] != 0x600DB002 (no PRAM patch)
//   SetStandby(RC); [TCXO boards: clear HF_XOSC_START_ERR, SetTcxoMode]
//   SetRegMode(LDO); Calibrate(all)                      (RadioLib init order)
//   [TCXO boards: GetErrors, HF_XOSC_START_ERR -> fail]
//   SetDioFunction for the board's RX switch levels      (standby RC only)
//   SetPacketType(LoRa); CalibFE(4 MHz cell); SetRfFrequency
//   SetRxPath(LF, boost 0)                               (standby only on ROM 1.24)
//   SetLoraModulationParams(sf7|bw, cr4/5|ldro off); packet params 00 08 FF 02;
//   sync word 0x12                                       (values do not affect samples)
//   SetStandby(RC); route 0x0290 FF 00 00 00 00 0A 00 00 00 00 01   (source 2: CS16 -> RX FIFO)
//   extended RX FIFO: [0xF30028] = 0x804400, [0xF30030] = 0x3E8; read back
//     (CalibFE overwrites that RAM, so it must come before this step)
//   ClearFifoIrqFlags(3F 3F); SetRx(0xFFFFFF continuous)
//   SetAgcGainManual(step)                               (only sticks after SetRx)
//   ClearRxFifo; ClearFifoIrqFlags(3F 3F)
//
// Reading: GetRxFifoLevel; direct read 0x0001 with the opcode in the data
// frame (not an SPI command phase: R2.31) and frame length a multiple of 4
// (R2.30/R2.32); partial samples carry over; GetFifoIrqFlags at least every
// 1 KB (R2.14); level >= 1024 or flags & 0x30 = loss -> new session (R2.15).

static const uint8_t ROUTE_CS16_TO_RX_FIFO[11] = {0xFF, 0x00, 0x00, 0x00, 0x00, 0x0A,
                                                  0x00, 0x00, 0x00, 0x00, 0x01};

#define CALIBRATE_ALL 0x6F

// CalibFE on the 4 MHz cell nearest f; if the chip rejects that cell, clear
// the error and use the next-nearest cell, then the one after. On an X1
// (ROM 1.24) CalibFE failed on the 404 MHz cell every time (GetErrors
// 0x4000) while an RS41 transmitted at 404.000 MHz at about -7 dBFS, which
// left it blind from 402 to 406 MHz; once the sonde stopped, the same cell
// calibrated cleanly, so a strong signal on the cell is the likely cause.
// Calibrated 4 MHz away it received that sonde at about 41-45 dB SNR.
// cal_freq_hz records the frequency that was used.
static int calib_fe_with_fallback(lr20xx_t *d, uint32_t hz)
{
    int err = lr20xx_calib_fe(d, hz);
    if (err != LR20XX_ERR_STATUS) {
        return err;
    }
    const uint32_t step = 4000000u;
    const uint32_t cell = (hz + step / 2) / step * step;
    const uint32_t near = hz < cell ? cell - step : cell + step;
    const uint32_t far = hz < cell ? cell + step : cell - step;
    lr20xx_clear_errors(d);
    err = lr20xx_calib_fe(d, near);
    if (err == LR20XX_ERR_STATUS) {
        lr20xx_clear_errors(d);
        err = lr20xx_calib_fe(d, far);
    }
    return err;
}

int lr20xx_raw_start(lr20xx_t *d, const lr20xx_raw_cfg_t *cfg, lr20xx_raw_reader_t *r)
{
    int err;
#define TRY(x)          \
    do {                \
        err = (x);      \
        if (err) {      \
            return err; \
        }               \
    } while (0)

    memset(r, 0, sizeof(*r));
    lr20xx_reset(d);
    uint8_t maj = 0, min = 0;
    TRY(lr20xx_get_version(d, &maj, &min));
    if (maj != 0x01 || min != 0x18) {
        return LR20XX_ERR_VERSION;
    }
    // Both projects refuse the raw route while a PRAM patch is active
    // (R1.2). We have just reset the chip, which drops PRAM, so no patch can
    // be active; data RAM survives NRESET (R1.5), so a stale marker word
    // proves nothing. Record it for diagnostics only.
    TRY(lr20xx_read_regmem32(d, LR20XX_RAW_PATCH_MARKER_ADDR, &d->patch_marker));

    TRY(lr20xx_set_standby(d, false));
    if (cfg->tcxo_start_us) {
        // RadioLib LR2021::setTCXO order: in standby RC, clear a stale
        // oscillator start error, then hand the chip its TCXO supply. The
        // calibration below then runs on the TCXO.
        uint16_t errs = 0;
        TRY(lr20xx_get_errors(d, &errs));
        if (errs & LR20XX_ERROR_HF_XOSC_START) {
            TRY(lr20xx_clear_errors(d));
        }
        TRY(lr20xx_set_tcxo_mode(d, cfg->tcxo_tune, lr20xx_tcxo_ticks(cfg->tcxo_start_us)));
    }
    {
        // LDO regulation: keeps DC-DC switcher spurs out of the raw samples
        // (what SoapyLR20xx uses on the W12).
        const uint8_t ldo = 0x00;
        TRY(lr20xx_write(d, LR20XX_OP_SET_REG_MODE, &ldo, 1));
    }
    {
        uint8_t blocks = CALIBRATE_ALL;
        TRY(lr20xx_write(d, LR20XX_OP_CALIBRATE, &blocks, 1));
    }
    if (cfg->tcxo_start_us) {
        // Calibration needs the HF clock: a TCXO that never came up shows
        // here, not as a command failure.
        uint16_t errs = 0;
        TRY(lr20xx_get_errors(d, &errs));
        if (errs & LR20XX_ERROR_HF_XOSC_START) {
            d->errors_after_setup = errs;
            d->failed_op = LR20XX_OP_CALIBRATE; // where the missing HF clock showed
            return LR20XX_ERR_XOSC;
        }
    }
    // Sleep pull: DIO5 only accepts pull-up; auto elsewhere (lr2021-sdr board
    // profile notes, RadioLib).
    for (size_t i = 0; i < cfg->n_dio_high; ++i) {
        const uint8_t dio = cfg->dio_high[i];
        TRY(lr20xx_set_dio_function(d, dio, LR20XX_DIO_FUNC_GPIO_HIGH,
                                    dio == 5 ? LR20XX_DIO_PULL_UP : LR20XX_DIO_PULL_AUTO));
    }
    for (size_t i = 0; i < cfg->n_dio_low; ++i) {
        const uint8_t dio = cfg->dio_low[i];
        TRY(lr20xx_set_dio_function(d, dio, LR20XX_DIO_FUNC_GPIO_LOW,
                                    dio == 5 ? LR20XX_DIO_PULL_UP : LR20XX_DIO_PULL_AUTO));
    }
    TRY(lr20xx_set_packet_type(d, LR20XX_PACKET_TYPE_LORA));
    TRY(calib_fe_with_fallback(d, cfg->freq_hz));
    TRY(lr20xx_set_rf_frequency(d, cfg->freq_hz));
    TRY(lr20xx_set_rx_path(d, cfg->freq_hz > 1500000000u, 0));
    TRY(lr20xx_set_lora_mod(d, 7, cfg->bw_code, 1, 0));
    {
        const uint8_t pkt[4] = {0x00, 0x08, 0xFF, 0x02};
        TRY(lr20xx_write(d, LR20XX_OP_SET_LORA_PKT_PARAMS, pkt, 4));
        const uint8_t sync = 0x12;
        TRY(lr20xx_write(d, LR20XX_OP_SET_LORA_SYNCWORD, &sync, 1));
    }
    // Diagnostic: bit 9 (RXFREQ_NO_FE_CAL_ERR) would mean CalibFE missed f.
    d->errors_after_setup = 0;
    lr20xx_get_errors(d, &d->errors_after_setup);

    TRY(lr20xx_set_standby(d, false));
    // Both hardware-tested drivers see CMD_OK here for the source-2 payload
    // and treat anything else as fatal; R2.21's "error but still sets the
    // source" applies to other sources' zero-rate payloads. Record stat1 and
    // fail on FAIL/PERR.
    TRY(lr20xx_write_relaxed(d, LR20XX_OP_RAW_ROUTE, ROUTE_CS16_TO_RX_FIFO,
                             sizeof(ROUTE_CS16_TO_RX_FIFO), &d->route_stat));
    if ((d->route_stat & LR20XX_STAT1_CMD_MASK) == LR20XX_STAT1_CMD_FAIL ||
        (d->route_stat & LR20XX_STAT1_CMD_MASK) == LR20XX_STAT1_CMD_PERR) {
        d->failed_op = LR20XX_OP_RAW_ROUTE;
        return LR20XX_ERR_STATUS;
    }
    TRY(lr20xx_write_regmem32(d, LR20XX_RXFIFO_BASE_REG, LR20XX_RXFIFO_EXT_BASE));
    TRY(lr20xx_write_regmem32(d, LR20XX_RXFIFO_SIZE_REG, LR20XX_RXFIFO_EXT_SIZE));
    uint32_t base = 0, size = 0;
    TRY(lr20xx_read_regmem32(d, LR20XX_RXFIFO_BASE_REG, &base));
    TRY(lr20xx_read_regmem32(d, LR20XX_RXFIFO_SIZE_REG, &size));
    // ROM 1.24 may drop the alias bit on readback (0x004400).
    if ((base != LR20XX_RXFIFO_EXT_BASE && base != (LR20XX_RXFIFO_EXT_BASE & 0xFFFF)) ||
        size != LR20XX_RXFIFO_EXT_SIZE) {
        return LR20XX_ERR_STATUS;
    }
    TRY(lr20xx_clear_fifo_irq_flags(d, 0x3F, 0x3F));
    TRY(lr20xx_set_rx(d, 0xFFFFFF));
    TRY(lr20xx_set_gain_manual(d, cfg->gain_step));
    // The FIFO region must still be ours after RX started (S19).
    TRY(lr20xx_read_regmem32(d, LR20XX_RXFIFO_BASE_REG, &base));
    TRY(lr20xx_read_regmem32(d, LR20XX_RXFIFO_SIZE_REG, &size));
    if ((base != LR20XX_RXFIFO_EXT_BASE && base != (LR20XX_RXFIFO_EXT_BASE & 0xFFFF)) ||
        size != LR20XX_RXFIFO_EXT_SIZE) {
        return LR20XX_ERR_STATUS;
    }
    // Some modes refuse ClearRxFifo in RX (R3.34); both projects send it here.
    TRY(lr20xx_write_relaxed(d, LR20XX_OP_CLEAR_RX_FIFO, NULL, 0, &d->clear_fifo_stat));
    TRY(lr20xx_clear_fifo_irq_flags(d, 0x3F, 0x3F));
#undef TRY
    lr20xx_cs16_reset(&r->up);
    return LR20XX_OK;
}

int lr20xx_raw_set_gain(lr20xx_t *d, uint8_t step)
{
    return lr20xx_set_gain_manual(d, step);
}

int lr20xx_raw_plan(lr20xx_t *d, lr20xx_raw_reader_t *r, size_t max_data, size_t room_bytes,
                    size_t *n, bool *lost)
{
    *n = 0;
    *lost = false;
    uint16_t level = 0;
    int err = lr20xx_get_rx_fifo_level(d, &level);
    if (err) {
        return err;
    }
    r->last_level = level;
    if (level > r->peak_level) {
        r->peak_level = level;
    }
    if (level >= LR20XX_FIFO_SIZE_EXTENDED) {
        *lost = true;
        return LR20XX_OK;
    }
    // Largest n <= min(level, max_data) with (n + 2) % 4 == 0, and room for
    // the pairs it will produce (plus a carried partial sample).
    size_t want = level < max_data ? level : max_data;
    if (want > room_bytes) {
        want = room_bytes;
    }
    if (want < 64) {
        return LR20XX_OK; // not worth a transaction yet
    }
    const size_t m = ((want + 2) & ~(size_t)3) - 2;
    // Never let more than 1 KB pass between loss checks (R2.14).
    if (r->since_flag_check + m > LR20XX_FIFO_SIZE_EXTENDED) {
        uint8_t rx = 0;
        err = lr20xx_get_fifo_irq_flags(d, &rx, NULL);
        if (err) {
            return err;
        }
        r->last_rx_flags = rx;
        r->since_flag_check = 0;
        if (rx & LR20XX_FIFO_RX_LOSS) {
            *lost = true;
            return LR20XX_OK;
        }
    }
    *n = m;
    return LR20XX_OK;
}

void lr20xx_raw_done(lr20xx_raw_reader_t *r, size_t n)
{
    r->reads++;
    r->bytes += n;
    r->residual = (uint16_t)(r->last_level - n);
    r->since_flag_check += (uint32_t)n;
}

int lr20xx_raw_drain(lr20xx_t *d, lr20xx_raw_reader_t *r, uint8_t *buf, size_t buf_cap,
                     int16_t *out, size_t max_pairs, size_t *pairs, bool *lost)
{
    *pairs = 0;
    *lost = false;
    if (buf_cap < 8) {
        return LR20XX_ERR_ARG;
    }
    const size_t max_data = buf_cap - 2 > 1018 ? 1018 : buf_cap - 2;
    for (;;) {
        size_t n = 0;
        int err = lr20xx_raw_plan(d, r, max_data, (max_pairs - *pairs) * 4, &n, lost);
        if (err || *lost || n == 0) {
            return err;
        }
        err = lr20xx_read_fifo(d, buf, n);
        if (err) {
            return err;
        }
        lr20xx_raw_done(r, n);
        *pairs += lr20xx_cs16_unpack(&r->up, buf + 2, n, out + 2 * *pairs, max_pairs - *pairs);
        // One read per wake: each read costs ~90 us of fixed overhead (level
        // query, BUSY, DMA set-up; SoapyLR20xx R2.34), so chasing the FIFO to
        // empty never converges. Only go round again when it is filling up.
        if (r->last_level < 768) {
            break;
        }
    }
    return LR20XX_OK;
}

void lr20xx_raw_stop(lr20xx_t *d)
{
    lr20xx_set_standby(d, false);
    lr20xx_reset(d);
}
