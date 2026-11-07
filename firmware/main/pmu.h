// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Power-management chip on boards whose rails it switches (LilyGO T-Beam:
// AXP2101 on v1.2, AXP192 on v1.0/v1.1, both at I2C 0x34 on the OLED's bus).
// pmu_init() runs first in app_main: it powers the radio and leaves the GPS
// off, so the radio is there whatever firmware or power cycle came before.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

typedef enum { PMU_NONE = 0, PMU_AXP192, PMU_AXP2101 } pmu_kind_t;
// Charger state after pmu_init(): OK = 4.2 V target and the current verified,
// charging enabled; OFF = a setting did not read back, so charging was
// switched off (it stays off until a boot verifies them); UNVERIFIED = the
// readback failed and charging could not be switched off either.
typedef enum { PMU_CHARGER_UNKNOWN = 0, PMU_CHARGER_OK, PMU_CHARGER_OFF, PMU_CHARGER_UNVERIFIED } pmu_charger_t;

// The board's I2C bus (OLED, PMU), created on first use. Never deleted while
// a PMU shares it.
esp_err_t board_i2c_bus(i2c_master_bus_handle_t *bus);
// Deletes it (the OLED's power-cycle path, after removing its device). Kept
// on boards with a PMU, which shares it.
void board_i2c_bus_delete(void);

// Radio rail on (3.3 V), GPS rail off; then battery sensing (VBAT ADC, TS pin
// out of the charge path, battery detection) and the charger (4.2 V, 500 mA
// on the AXP2101 / 450 mA on the AXP192, read back). ESP_ERR_NOT_FOUND: no
// PMU answered; ESP_ERR_NOT_SUPPORTED: the board has none.
esp_err_t pmu_init(void);
pmu_charger_t pmu_charger(void);
const char *pmu_charger_name(void); // "ok", "off", "unverified", "unknown"
pmu_kind_t pmu_kind(void);
const char *pmu_name(void); // "AXP2101", "AXP192" or "none"
// Cell voltage in mV; false without a PMU, without a battery, or on a bus error.
bool pmu_battery_mv(int *mv);
bool pmu_charging(void);
bool pmu_usb_power(void);
// GPS rail (off after pmu_init). Returns the I2C result.
esp_err_t pmu_set_gps(bool on);
bool pmu_gps_on(void);
// One log line: battery, charge state, USB power and the raw status, charger
// and gauge registers (read only).
void pmu_log_state(void);
