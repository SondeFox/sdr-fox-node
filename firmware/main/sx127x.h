// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Minimal SX1272/73 and SX1276/77/78/79 driver for continuous-mode FSK
// reception with the bit synchronizer off, which puts the raw demodulator
// decision on DIO2. Written from the Semtech SX1272/73 and SX1276/77/78/79
// datasheet register maps. The two families share the FSK registers used
// here except RegBitRateFrac (0x70 on SX1272, 0x5D on SX1276) and RegOpMode
// bit 3 (SX1276 LowFrequencyModeOn, SX1272 ModulationShaping); RegVersion
// tells them apart (0x22 / 0x12).
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define SX127X_FXOSC 32000000u

typedef struct {
    int sck, miso, mosi, cs, rst;
} sx127x_pins_t;

typedef enum {
    SX127X_CHIP_NONE = 0,
    SX127X_CHIP_1276, // SX1276/77/78/79 (RegVersion 0x12): 137-1020 MHz
    SX127X_CHIP_1272, // SX1272/73 (RegVersion 0x22): 860-1020 MHz only
} sx127x_chip_t;

esp_err_t sx127x_init(const sx127x_pins_t *pins, uint8_t *version);
sx127x_chip_t sx127x_chip(void);
// "SX1276" (any of SX1276/77/78/79: they share RegVersion), "SX1272", or
// "SX127x" before a chip is found.
const char *sx127x_chip_name(void);
// Synthesizer range of the detected chip. The board's antenna matching and
// filters are usually narrower (a 433 MHz board is deaf at 868 MHz).
void sx127x_freq_range(uint32_t *lo_hz, uint32_t *hi_hz);
uint8_t sx127x_read(uint8_t reg);
void sx127x_write(uint8_t reg, uint8_t val);

// FSK, continuous mode, bit sync off, DIO2 = DATA, then enter RX.
esp_err_t sx127x_start_fsk_continuous_rx(uint32_t freq_hz, uint32_t rxbw_hz, uint32_t bitrate);
// Retune. `restart` re-locks the PLL and restarts the RX chain (use for real
// hops); small AFC nudges skip it so the data stream is not interrupted.
void sx127x_set_frequency(uint32_t freq_hz, bool restart);
// Single-sided channel filter; picks the closest supported value. Returns it.
uint32_t sx127x_set_rxbw(uint32_t rxbw_hz);
void sx127x_set_bitrate(uint32_t bitrate);
// LNA gain step 1 (max) .. 6 (min). `agc` hands control to the chip's AGC.
void sx127x_set_lna(uint8_t step, bool agc);
float sx127x_rssi_dbm(void);
// Image rejection calibration at the current frequency (briefly leaves RX).
void sx127x_image_cal(void);
