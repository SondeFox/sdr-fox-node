// SPDX-License-Identifier: Apache-2.0
//
// LR2021 raw I/Q capture on the X1 (nRF52840, single core, no RTOS).
//
//   TIMER1 every 600 us (priority 1): GetRxFifoLevel (+ GetFifoIrqFlags at
//   least every KB) synchronously, then one FIFO read started by EasyDMA.
//   SPIM3 END (priority 1): the frame goes into a ring of raw frames.
//   SWI0 (priority 5): CS16 frames -> iqengine (cu8) via radio_frame_cb.
//   Main loop: sessions (start, retune, restart after a loss), gain, stats.
//
// Same rules as the W12 reader (lr20xx.c: one read per wake, frame length a
// multiple of 4, loss -> new session), with the DMA in the background so the
// CPU is free while the bus clocks ~0.5 us per byte.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RADIO_NOMINAL_RATE 250000.0 // 4 x LoRa BW 62.5 kHz

// Called in SWI0 context with consecutive CS16 pairs of the current session.
// `fresh` is true for the first pairs after a session start or a gap.
void radio_frame_cb(const int16_t *pairs, size_t n, bool fresh);

typedef struct {
    bool chip_ok;            // the last session start succeeded
    bool running;
    uint8_t rom_major, rom_minor;
    int last_err;            // lr20xx_err_t of the last failure
    uint16_t last_failed_op;
    uint16_t chip_errors;    // GetErrors after the last set-up
    uint8_t route_stat, clear_fifo_stat;
    uint32_t freq_hz;
    uint8_t gain_step;
    uint32_t sessions, losses, errors, stalls;
    uint32_t frame_drops;    // FIFO frames dropped because the converter fell behind
    uint16_t peak_fifo;
    uint64_t bytes;          // FIFO bytes read this boot
    double rate;             // measured S/s (least squares over the session)
    float level_dbfs;
    float reader_load;       // fraction of CPU in the TIMER1 + SPIM3 interrupts
    float convert_load;      // fraction of CPU in the SWI0 conversion
    uint32_t session_ms;     // duration of the last session set-up
} radio_status_t;

// Pins, SPIM3, timers. Does not touch the chip.
void radio_init(void);
// Start (or restart) a session at `freq_hz` with `gain_step` (0 = chip AGC,
// 1..13). Blocks for the set-up (~30 ms). Returns an lr20xx_err_t.
int radio_start(uint32_t freq_hz, uint8_t gain_step);
void radio_stop(void);
// Before the radio rail goes off: stop, release SPIM3 and leave every LR2021
// pin disconnected so nothing feeds the unpowered chip.
void radio_power_off(void);
// Live gain change, applied by the reader at its next wake.
void radio_set_gain(uint8_t gain_step);
// Main-loop housekeeping: restarts after a loss or a stall, rate and level.
void radio_poll(void);
void radio_get_status(radio_status_t *st);
// Diagnostic (POST /api/debug/tcxo): stop any session and run one TCXO
// start-up variant step by step, writing a JSON trace of each step's result,
// status bytes and GetErrors into `out`. Variants:
//   0 standby RC, clear errors, SetTcxoMode, Calibrate (RadioLib's order)
//   1 as 0 with SetRegMode(LDO) before Calibrate (lr20xx_raw_start's order)
//   2 as 0, then SetStandby(XOSC) before Calibrate
//   3 as 0, then wait start time + 2 ms before Calibrate
//   4 as 0, then Calibrate again after clearing the errors
// The normal session retry follows 5 s later.
size_t radio_debug_tcxo(int variant, uint32_t start_us, uint8_t tune, char *out, size_t cap);
// Test generator instead of the chip: synthetic CS16 at 250 kS/s from the
// same timer (no SPI). Selected by the front-end setting.
void radio_use_testgen(bool on);
