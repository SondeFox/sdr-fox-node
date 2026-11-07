// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Semtech LR2021 / LR2022 / LR2012 command layer, portable C.
//
// Documented commands follow the public LR20xx datasheet (V2.1) and the
// MIT-licensed RadioLib LR2021 driver for framing details. The raw I/Q
// capture route is undocumented; its facts come from the MIT-licensed
// lr2021-sdr and SoapyLR20xx documentation (see docs/ARCHITECTURE.md and the
// provenance notes in lr20xx.c). No code was copied from either project.
//
// Hardware access goes through lr20xx_hal_t so the same code runs on an
// ESP32 (fe_lr2021.c) and against a mock chip on a desktop (host tests).
//
// SPI framing (datasheet chapter 4 / RadioLib LRxxxx):
//   write:  one transaction  [op_hi op_lo params...]  (MISO: 2 status bytes, ...)
//   read:   transaction 1    [op_hi op_lo params...]
//           wait BUSY low
//           transaction 2    [NOP NOP NOP ...]        (MISO: stat1 stat2 data...)
//   FIFO:   one transaction  [0x00 0x01 0 0 ...]      (MISO: stat1 stat2 data...)
//   BUSY must be low before NSS goes low; the chip raises it while it works.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void *ctx;
    // Full-duplex transfer with NSS asserted for the whole buffer. `rx` may be NULL.
    int (*xfer)(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len);
    // Wait until BUSY is low; return 0, or -1 on timeout.
    int (*wait_busy)(void *ctx, uint32_t timeout_us);
    void (*set_reset)(void *ctx, bool asserted); // NRESET low when asserted
    void (*delay_us)(void *ctx, uint32_t us);
} lr20xx_hal_t;

typedef enum {
    LR20XX_OK = 0,
    LR20XX_ERR_BUSY = -1,      // BUSY never went low
    LR20XX_ERR_SPI = -2,
    LR20XX_ERR_STATUS = -3,    // command status reported failure / parameter error
    LR20XX_ERR_NO_CHIP = -4,   // status bytes 0x00/0xFF
    LR20XX_ERR_VERSION = -5,   // not ROM 1.24 (raw route only verified there)
    LR20XX_ERR_PATCHED = -6,   // a Semtech PRAM patch is active (only checkable without a reset)
    LR20XX_ERR_ARG = -7,
    LR20XX_ERR_XOSC = -8,      // the TCXO did not start (GetErrors HF_XOSC_START_ERR)
} lr20xx_err_t;

typedef struct {
    lr20xx_hal_t hal;
    uint8_t last_stat[2];
    uint8_t rom_major, rom_minor;
    uint32_t freq_hz;
    uint32_t cal_freq_hz;     // frequency of the last CalibFE
    uint32_t spi_errors;
    uint16_t last_op;         // opcode of the last command sent
    uint16_t failed_op;       // opcode whose status reported failure
    // Raw-session diagnostics.
    uint32_t patch_marker;    // word at 0x800FF8 after reset (stale RAM, informative)
    uint8_t route_stat;       // stat1 after the route command (may report an error, R2.21)
    uint8_t clear_fifo_stat;  // stat1 after ClearRxFifo in RX (refused in some modes, R3.34)
    uint16_t errors_after_setup; // GetErrors after the LoRa set-up
} lr20xx_t;

// ---- opcodes (datasheet table 6-x; RadioLib LR2021_commands.h)
enum {
    LR20XX_OP_NOP = 0x0000,
    LR20XX_OP_READ_RX_FIFO = 0x0001,
    LR20XX_OP_WRITE_REG_MEM32 = 0x0104,
    LR20XX_OP_WRITE_REG_MEM_MASK32 = 0x0105,
    LR20XX_OP_READ_REG_MEM32 = 0x0106,
    LR20XX_OP_GET_STATUS = 0x0100,
    LR20XX_OP_GET_VERSION = 0x0101,
    LR20XX_OP_GET_ERRORS = 0x0110,
    LR20XX_OP_CLEAR_ERRORS = 0x0111,
    LR20XX_OP_SET_DIO_FUNCTION = 0x0112,
    LR20XX_OP_CLEAR_FIFO_IRQ_FLAGS = 0x0114,
    LR20XX_OP_CLEAR_IRQ = 0x0116,
    LR20XX_OP_GET_FIFO_IRQ_FLAGS = 0x011B,
    LR20XX_OP_GET_RX_FIFO_LEVEL = 0x011C,
    LR20XX_OP_CLEAR_RX_FIFO = 0x011E,
    LR20XX_OP_SET_TCXO_MODE = 0x0120,
    LR20XX_OP_SET_REG_MODE = 0x0121,
    LR20XX_OP_CALIBRATE = 0x0122,
    LR20XX_OP_CALIB_FE = 0x0123,
    LR20XX_OP_SET_STANDBY = 0x0128,
    LR20XX_OP_SET_RF_FREQUENCY = 0x0200,
    LR20XX_OP_SET_RX_PATH = 0x0201,
    LR20XX_OP_SET_RX_TX_FALLBACK = 0x0206,
    LR20XX_OP_SET_PACKET_TYPE = 0x0207,
    LR20XX_OP_GET_RSSI_INST = 0x020B,
    LR20XX_OP_SET_RX = 0x020C,
    LR20XX_OP_SET_AGC_GAIN_MANUAL = 0x021A,
    LR20XX_OP_SET_LORA_MOD_PARAMS = 0x0220,
    LR20XX_OP_SET_LORA_PKT_PARAMS = 0x0221,
    LR20XX_OP_SET_LORA_SYNCWORD = 0x0223,
    LR20XX_OP_RAW_ROUTE = 0x0290, // undocumented: route a raw sample source to a FIFO
};

// Status byte 1, bits 3..1: result of the previous command (RadioLib
// LR_common.h): 0 = could not execute, 1 = processing error, 2 = OK,
// 3 = OK with data following.
#define LR20XX_STAT1_CMD_MASK 0x0E
#define LR20XX_STAT1_CMD_FAIL 0x00
#define LR20XX_STAT1_CMD_PERR 0x02
#define LR20XX_STAT1_CMD_OK 0x04
#define LR20XX_STAT1_CMD_DAT 0x06

#define LR20XX_FIFO_SIZE_EXTENDED 1024u

void lr20xx_init(lr20xx_t *d, const lr20xx_hal_t *hal);
void lr20xx_reset(lr20xx_t *d);

// Low level (exposed for the front end and tests).
int lr20xx_write(lr20xx_t *d, uint16_t op, const uint8_t *params, size_t n);
// Write and fetch the result, but do not treat a FAIL/PERR status as an error
// (for commands documented to report one while still taking effect). Returns
// stat1 in *stat1.
int lr20xx_write_relaxed(lr20xx_t *d, uint16_t op, const uint8_t *params, size_t n, uint8_t *stat1);
int lr20xx_read(lr20xx_t *d, uint16_t op, const uint8_t *params, size_t n, uint8_t *out, size_t out_len);
int lr20xx_read_fifo(lr20xx_t *d, uint8_t *out, size_t len);
int lr20xx_write_regmem32(lr20xx_t *d, uint32_t addr, uint32_t value);
int lr20xx_write_regmem_mask32(lr20xx_t *d, uint32_t addr, uint32_t mask, uint32_t value);
int lr20xx_read_regmem32(lr20xx_t *d, uint32_t addr, uint32_t *value);

// Documented commands.
int lr20xx_get_version(lr20xx_t *d, uint8_t *major, uint8_t *minor);
int lr20xx_get_errors(lr20xx_t *d, uint16_t *errors);
int lr20xx_clear_errors(lr20xx_t *d);
int lr20xx_set_standby(lr20xx_t *d, bool xosc);
// SetTcxoMode: `tune` is one of LR20XX_TCXO_*; `start_time` is how long the
// chip waits after powering the TCXO before it uses the clock, in 32 MHz
// cycles (measured, see lr20xx_tcxo_ticks). Only valid in standby RC; a reset
// turns the TCXO off. The chip waits the full time at every start (each
// Calibrate starts it twice).
int lr20xx_set_tcxo_mode(lr20xx_t *d, uint8_t tune, uint32_t start_time);
uint32_t lr20xx_tcxo_ticks(uint32_t start_us);
int lr20xx_set_dio_function(lr20xx_t *d, uint8_t dio, uint8_t func, uint8_t pull);
int lr20xx_set_packet_type(lr20xx_t *d, uint8_t type);
int lr20xx_set_rf_frequency(lr20xx_t *d, uint32_t hz);
int lr20xx_calib_fe(lr20xx_t *d, uint32_t hz);
int lr20xx_set_rx_path(lr20xx_t *d, bool hf, uint8_t boost);
int lr20xx_set_lora_mod(lr20xx_t *d, uint8_t sf, uint8_t bw_code, uint8_t cr, uint8_t ldro);
int lr20xx_set_rx(lr20xx_t *d, uint32_t timeout);
int lr20xx_set_gain_manual(lr20xx_t *d, uint8_t step); // 0 = chip AGC, 1..13 fixed
int lr20xx_get_rssi_inst(lr20xx_t *d, float *dbm);
int lr20xx_get_rx_fifo_level(lr20xx_t *d, uint16_t *level);
int lr20xx_get_fifo_irq_flags(lr20xx_t *d, uint8_t *rx_flags, uint8_t *tx_flags);
int lr20xx_clear_fifo_irq_flags(lr20xx_t *d, uint8_t rx_flags, uint8_t tx_flags);
int lr20xx_clear_rx_fifo(lr20xx_t *d);

// DIO functions (SetDioFunction, datasheet 6.8.1), already shifted into bits 7..4.
#define LR20XX_DIO_FUNC_NONE 0x00
#define LR20XX_DIO_FUNC_IRQ 0x10
#define LR20XX_DIO_FUNC_RF_SWITCH 0x20
#define LR20XX_DIO_FUNC_GPIO_LOW 0x50
#define LR20XX_DIO_FUNC_GPIO_HIGH 0x60
#define LR20XX_DIO_PULL_NONE 0x00
#define LR20XX_DIO_PULL_DOWN 0x01
#define LR20XX_DIO_PULL_UP 0x02
#define LR20XX_DIO_PULL_AUTO 0x03

#define LR20XX_PACKET_TYPE_LORA 0x00

// TCXO supply voltage codes (SetTcxoMode bits 2..0; RadioLib LR_common.h).
#define LR20XX_TCXO_1V6 0x00
#define LR20XX_TCXO_1V7 0x01
#define LR20XX_TCXO_1V8 0x02
#define LR20XX_TCXO_2V2 0x03
#define LR20XX_TCXO_2V4 0x04
#define LR20XX_TCXO_2V7 0x05
#define LR20XX_TCXO_3V0 0x06
#define LR20XX_TCXO_3V3 0x07

// GetErrors bits used here (RadioLib LR2021_commands.h).
#define LR20XX_ERROR_HF_XOSC_START 0x0001
#define LR20XX_ERROR_RXFREQ_NO_FE_CAL 0x0200

// LoRa bandwidth codes (SetLoraModulationParams).
#define LR20XX_LORA_BW_31K25 0x02
#define LR20XX_LORA_BW_62K5 0x03
#define LR20XX_LORA_BW_125K 0x04

// Interleaved CS16 from the FIFO byte stream. Reads may end mid-sample; the
// remainder is carried into the next call.
typedef struct {
    uint8_t carry[4];
    uint8_t have;
} lr20xx_cs16_unpacker_t;

void lr20xx_cs16_reset(lr20xx_cs16_unpacker_t *u);
// Returns complete I/Q pairs written to `out` (int16 I, int16 Q per pair).
size_t lr20xx_cs16_unpack(lr20xx_cs16_unpacker_t *u, const uint8_t *bytes, size_t n, int16_t *out,
                          size_t max_pairs);

#ifdef __cplusplus
}
#endif

// ------------------------------------------------------------------ raw I/Q
//
// Undocumented capture route (ROM 1.24). Sequence and constraints from the
// lr2021-sdr and SoapyLR20xx documentation (both MIT): see lr20xx.c.

#define LR20XX_RAW_PATCH_MARKER_ADDR 0x800FF8u
#define LR20XX_RAW_PATCH_MARKER 0x600DB002u
#define LR20XX_RXFIFO_BASE_REG 0xF30028u
#define LR20XX_RXFIFO_SIZE_REG 0xF30030u
#define LR20XX_RXFIFO_EXT_BASE 0x804400u
#define LR20XX_RXFIFO_EXT_SIZE 0x3E8u
#define LR20XX_FIFO_RX_OVERFLOW 0x10
#define LR20XX_FIFO_RX_UNDERFLOW 0x20
#define LR20XX_FIFO_RX_LOSS (LR20XX_FIFO_RX_OVERFLOW | LR20XX_FIFO_RX_UNDERFLOW)

typedef struct {
    uint32_t freq_hz;
    uint8_t bw_code;          // LR20XX_LORA_BW_62K5 -> ~250 kS/s (rate = 4 x BW)
    uint8_t gain_step;        // 0 = chip AGC, 1..13 fixed
    const uint8_t *dio_high;  // DIOs to drive high in RX (board RF switch)
    size_t n_dio_high;
    const uint8_t *dio_low;   // DIOs to drive low
    size_t n_dio_low;
    // Reference: 0 = crystal (W12). Otherwise the board's TCXO is powered by
    // the chip at `tcxo_tune` (LR20XX_TCXO_*) and given this long to start
    // before the HF clock is used (Seeed MeshTracker X1: 1.6 V, 1 ms; its
    // TCXO needs 50-100 us).
    uint32_t tcxo_start_us;
    uint8_t tcxo_tune;
} lr20xx_raw_cfg_t;

typedef struct {
    lr20xx_cs16_unpacker_t up;
    uint32_t since_flag_check;  // FIFO bytes read since the last GetFifoIrqFlags
    uint32_t reads;
    uint64_t bytes;
    uint8_t last_rx_flags;
    uint16_t last_level;        // level at the last query (before reading)
    uint16_t residual;          // bytes left in the FIFO at that query after the read that followed
    uint16_t peak_level;
} lr20xx_raw_reader_t;

// Reset the chip and start a capture session. Fails with LR20XX_ERR_VERSION
// unless ROM 1.24. The reset also drops any PRAM patch.
int lr20xx_raw_start(lr20xx_t *d, const lr20xx_raw_cfg_t *cfg, lr20xx_raw_reader_t *r);
// Live gain change (no restart needed).
int lr20xx_raw_set_gain(lr20xx_t *d, uint8_t step);
// Drain what the FIFO holds. `buf` must hold `buf_cap` bytes (>= 2 + 1020,
// 4-byte aligned, DMA-capable on the target). Writes up to `max_pairs` CS16
// pairs to `out`, returns the count in *pairs. *lost is set when the FIFO
// overflowed or reported a loss flag: the caller must end the session and
// start a new one (the gap length is unknown).
int lr20xx_raw_drain(lr20xx_t *d, lr20xx_raw_reader_t *r, uint8_t *buf, size_t buf_cap,
                     int16_t *out, size_t max_pairs, size_t *pairs, bool *lost);
// The same drain split in two for single-core targets that read the FIFO by
// DMA in the background. lr20xx_raw_plan() does the level query and, when
// due, the loss check, and returns in *n how many FIFO bytes to read now
// (0: not worth a read yet; at most max_data, at most room_bytes). The caller
// then clocks one frame of n + 2 bytes, TX [0x00 0x01 0 ...], RX [stat1 stat2
// data...], and calls lr20xx_raw_done() once it has completed.
int lr20xx_raw_plan(lr20xx_t *d, lr20xx_raw_reader_t *r, size_t max_data, size_t room_bytes,
                    size_t *n, bool *lost);
void lr20xx_raw_done(lr20xx_raw_reader_t *r, size_t n);
// End the session: standby, then reset (the route cannot be undone otherwise).
void lr20xx_raw_stop(lr20xx_t *d);
