// SPDX-License-Identifier: MIT OR Apache-2.0
//
// SSD1306/SSD1315 128x64 OLED over I2C (i2c_master), pins from board.h.
// Everything runs in the UI task, pinned to core 0: the bus interrupt lands
// on the core that creates the bus, and core 1 belongs to the sample engine.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum { OLED_ABSENT = 0, OLED_OK, OLED_LOST } oled_state_t;

// Powers the panel (VEXT), probes 0x3C then 0x3D, sends the full init table
// (the panel may not have seen a reset) and clears it.
// ESP_ERR_NOT_FOUND: no panel (oled_service() keeps looking).
esp_err_t oled_init(void);
// Sends the pages that differ from what the panel holds (all of them after
// an error or oled_invalidate()). frame: 1024 bytes in SSD1306 page order.
esp_err_t oled_flush(const uint8_t frame[1024]);
esp_err_t oled_power(bool on);   // sleep keeps the frame; off draws < 10 uA
esp_err_t oled_contrast(uint8_t c);
void oled_invalidate(void);
// Recovery for a missing or lost panel; call from the UI loop. Retries every
// 30 s (bus reset, 400 kHz, then 100 kHz); after 3 failed retries it
// power-cycles VEXT, at most once every 10 minutes.
void oled_service(uint32_t now_ms);
oled_state_t oled_state(void);
uint8_t oled_addr(void);     // 0 = absent
uint32_t oled_errors(void);  // transfer errors since boot
uint32_t oled_hz(void);
