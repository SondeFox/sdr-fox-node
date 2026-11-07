// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Battery voltage on boards that route the cell through a divider to an ADC1
// pin (ADC1 does not conflict with Wi-Fi). Called from the core-0 UI task.
#pragma once

#include <stdbool.h>

#include "esp_err.h"

esp_err_t battery_init(void);
// Takes a 32-sample burst (about 1 ms) and returns the smoothed cell voltage
// in mV. false: no battery hardware or no reading.
bool battery_read(int *mv);
// The last smoothed value without measuring (false: none yet).
bool battery_last(int *mv);
bool battery_calibrated(void);
// The charger says it is charging (PMU boards); false where only the voltage is known.
bool battery_charging(void);
// ADC reads make esp_random() less random: password generation takes this
// lock so it never overlaps a burst. No-ops without battery hardware.
void battery_adc_lock(void);
void battery_adc_unlock(void);
