// SPDX-License-Identifier: MIT OR Apache-2.0
#include "fox/afc.h"

#include <math.h>

void fox_afc_init(fox_afc_t *afc, float gain, float deadband, int32_t max_hz)
{
    afc->gain = gain;
    afc->deadband = deadband;
    afc->max_hz = max_hz;
    afc->correction_hz = 0;
    afc->last_duty = 0.5f;
}

void fox_afc_reset(fox_afc_t *afc)
{
    afc->correction_hz = 0;
    afc->last_duty = 0.5f;
}

bool fox_afc_update(fox_afc_t *afc, float duty, uint32_t deviation_hz)
{
    afc->last_duty = duty;
    float err = duty - 0.5f; // > 0: carrier above the LO
    if (fabsf(err) < afc->deadband) {
        return false;
    }
    // Small-signal slope of the duty cycle vs offset for 2-FSK with deviation
    // D is roughly 1/(2D) per Hz; 2*err*D estimates the offset. Apply a
    // fraction of it so noise and data imbalance average out.
    float step = afc->gain * 2.0f * err * (float)deviation_hz;
    int32_t s = (int32_t)lrintf(step);
    if (s == 0) {
        s = err > 0 ? 1 : -1;
    }
    int32_t next = afc->correction_hz + s;
    if (next > afc->max_hz) {
        next = afc->max_hz;
    }
    if (next < -afc->max_hz) {
        next = -afc->max_hz;
    }
    if (next == afc->correction_hz) {
        return false;
    }
    afc->correction_hz = next;
    return true;
}

void fox_snr_init(fox_snr_t *t, float rise_db_per_s)
{
    t->rise_db_per_s = rise_db_per_s;
    fox_snr_reset(t);
}

void fox_snr_reset(fox_snr_t *t)
{
    t->primed = false;
    t->floor_dbm = -127.f;
    t->rssi_dbm = -127.f;
}

float fox_snr_update(fox_snr_t *t, float rssi_dbm, float dt_s)
{
    if (!t->primed) {
        t->rssi_dbm = rssi_dbm;
        t->floor_dbm = rssi_dbm;
        t->primed = true;
        return 0.f;
    }
    // Light smoothing of the reading itself.
    t->rssi_dbm += 0.25f * (rssi_dbm - t->rssi_dbm);
    // Floor: follow drops quickly, rise slowly (a continuous sonde must not
    // pull the floor up to itself within its own flight).
    if (t->rssi_dbm < t->floor_dbm) {
        t->floor_dbm += 0.2f * (t->rssi_dbm - t->floor_dbm);
    } else {
        t->floor_dbm += t->rise_db_per_s * dt_s;
        if (t->floor_dbm > t->rssi_dbm) {
            t->floor_dbm = t->rssi_dbm;
        }
    }
    return t->rssi_dbm - t->floor_dbm;
}

uint8_t fox_amplitude_for_snr(float snr_db, uint8_t min_amp, uint8_t max_amp)
{
    // Linear in dB between 0 dB (min) and 30 dB (max).
    if (snr_db <= 0.f) {
        return min_amp;
    }
    if (snr_db >= 30.f) {
        return max_amp;
    }
    float lmin = 20.f * log10f((float)(min_amp ? min_amp : 1));
    float lmax = 20.f * log10f((float)max_amp);
    float l = lmin + (lmax - lmin) * (snr_db / 30.f);
    float a = powf(10.f, l / 20.f);
    if (a > (float)max_amp) {
        a = (float)max_amp;
    }
    return (uint8_t)lrintf(a);
}
