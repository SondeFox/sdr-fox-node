// SPDX-License-Identifier: MIT OR Apache-2.0
//
// AXP2101 / AXP192 rails, charger and battery for the LilyGO T-Beam. Register
// meanings from the X-Powers datasheets (AXP2101 V1.4, AXP192 CN), cross-
// checked against XPowersLib and what Meshtastic and LilyGO program on the
// T-Beam (PROVENANCE.md); the chip-ID register (0x03) is in neither datasheet
// and comes from XPowersLib plus this board's own read (0x4A). Rails from the
// T-Beam v1.2 schematic and Meshtastic: AXP2101 ALDO2 = radio, ALDO3 = GPS;
// AXP192 LDO2 = radio, LDO3 = GPS, DCDC1 = OLED, DCDC3 = ESP32. The ESP32 and
// OLED rails are never touched.
#include "pmu.h"

#include "board.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <stdio.h>

static const char *TAG = "pmu";

static i2c_master_bus_handle_t s_bus;

esp_err_t board_i2c_bus(i2c_master_bus_handle_t *bus)
{
#if OLED_SDA >= 0 && OLED_SCL >= 0
    if (!s_bus) {
        i2c_master_bus_config_t bc = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = OLED_SDA,
            .scl_io_num = OLED_SCL,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 1,
            .trans_queue_depth = 0, // synchronous (async mode busy-waits in the ISR)
            .flags.enable_internal_pullup = 1, // fallback; the modules have their own
        };
        esp_err_t e = i2c_new_master_bus(&bc, &s_bus);
        if (e != ESP_OK) {
            s_bus = NULL;
            return e;
        }
    }
    *bus = s_bus;
    return ESP_OK;
#else
    (void)bus;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

void board_i2c_bus_delete(void)
{
#if !BOARD_HAS_PMU
    if (s_bus) {
        i2c_del_master_bus(s_bus);
        s_bus = NULL;
    }
#endif
}

#if BOARD_HAS_PMU

#define PMU_ADDR 0x34
#define XFER_MS 50

// AXP2101
#define A21_STATUS1 0x00   // bit 5 VBUS good, bit 3 battery present
#define A21_STATUS2 0x01   // bits 6:5 = 01 charging
#define A21_CHIP_ID 0x03   // 0x4A
#define A21_ADC_EN 0x30    // bit 0 battery voltage, bit 1 TS pin (on at power-on)
#define A21_VBAT_H 0x34    // bits 5:0, then 0x35: mV
#define A21_LDO_EN0 0x90   // bit 1 ALDO2 (radio), bit 2 ALDO3 (GPS)
#define A21_ALDO2_V 0x93   // bits 4:0, 0.5 V + 100 mV steps
#define A21_ALDO3_V 0x94   // same encoding
#define A21_CHG_CTRL 0x18  // bit 1 cell charge enable
#define A21_TS_CTRL 0x50   // bit 4: 1 = TS is a fixed input, not in the charge path
#define A21_BAT_DET 0x68   // bit 0 battery detection (else STATUS1 bit 3 means nothing)
#define A21_ICC 0x62       // bits 4:0: 25 mA x N up to 8 (200 mA), then 200 + 100 x (N - 8)
#define A21_CV 0x64        // bits 2:0: 1 = 4.0 V, 2 = 4.1 V, 3 = 4.2 V, 4 = 4.35 V, 5 = 4.4 V
#define A21_ICC_500MA 11
#define A21_CV_4V2 3
#define A21_ID 0x4A
#define A21_RADIO_BIT 0x02
#define A21_GPS_BIT 0x04

// AXP192
#define A19_POWER 0x00     // bit 5 VBUS present, bit 7 ACIN present
#define A19_MODE 0x01      // bit 6 charging, bit 5 battery present
#define A19_IC_TYPE 0x03   // 0x03
#define A19_OUT_EN 0x12    // bit 0 DCDC1, 1 DCDC3, 2 LDO2 (radio), 3 LDO3 (GPS)
#define A19_LDO23_V 0x28   // bits 7:4 LDO2, 3:0 LDO3, 1.8 V + 100 mV steps
#define A19_ADC_EN1 0x82   // bit 7 battery voltage, bit 0 TS pin
#define A19_CHG_CTRL1 0x33 // bit 7 enable, 6:5 target (10 = 4.2 V), 4 termination, 3:0 current
#define A19_CHG_4V2_450MA (0x80 | (2 << 5) | 4) // Meshtastic's T-Beam v1.1 values; default 0xC8 = 780 mA
#define A19_VBAT_H 0x78    // 8 bits, then 0x79 bits 3:0: 1.1 mV/LSB
#define A19_ID 0x03
#define A19_RADIO_BIT 0x04
#define A19_GPS_BIT 0x08

static i2c_master_dev_handle_t s_dev;
static pmu_kind_t s_kind;
static bool s_gps;

static esp_err_t rd(uint8_t reg, uint8_t *v)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, v, 1, XFER_MS);
}

static esp_err_t wr(uint8_t reg, uint8_t v)
{
    const uint8_t b[2] = {reg, v};
    return i2c_master_transmit(s_dev, b, 2, XFER_MS);
}

static esp_err_t upd(uint8_t reg, uint8_t mask, uint8_t val)
{
    uint8_t v;
    esp_err_t e = rd(reg, &v);
    if (e != ESP_OK) {
        return e;
    }
    const uint8_t n = (uint8_t)((v & ~mask) | (val & mask));
    return n == v ? ESP_OK : wr(reg, n);
}

static pmu_charger_t s_charger = PMU_CHARGER_UNKNOWN;

// Reads both charger fields back; on a mismatch, clears the charge-enable
// bit (and checks that it is clear) so a wrong target voltage or current is
// never used.
static esp_err_t charger_verify(uint8_t v_reg, uint8_t v_mask, uint8_t v_want, uint8_t i_reg, uint8_t i_mask,
                                uint8_t i_want, uint8_t en_reg, uint8_t en_bit)
{
    uint8_t v = 0, i = 0;
    esp_err_t e = rd(v_reg, &v);
    if (e == ESP_OK) e = rd(i_reg, &i);
    if (e == ESP_OK && (v & v_mask) == v_want && (i & i_mask) == i_want) {
        return ESP_OK;
    }
    uint8_t c = 0;
    const bool off = upd(en_reg, en_bit, 0) == ESP_OK && rd(en_reg, &c) == ESP_OK && !(c & en_bit);
    s_charger = off ? PMU_CHARGER_OFF : PMU_CHARGER_UNVERIFIED;
    ESP_LOGE(TAG, "charger settings did not read back (0x%02X=0x%02X, 0x%02X=0x%02X, %s): %s", v_reg, v, i_reg, i,
             esp_err_to_name(e), off ? "charging disabled" : "and charging could NOT be disabled");
    return e == ESP_OK ? ESP_ERR_INVALID_RESPONSE : e;
}

// Set every boot: nothing else configures the charger once Meshtastic is
// gone, and the PMU falls back to eFuse defaults whenever it loses all power.
// Precharge, termination and the safety timers keep their defaults.
static esp_err_t charger_setup(void)
{
    esp_err_t e;
    if (s_kind == PMU_AXP2101) {
        // 4.2 V and 500 mA: what Meshtastic and LilyGO program on the T-Beam
        // (one 18650). A failed write shows up in the readback.
        e = upd(A21_CV, 0x07, A21_CV_4V2);
        if (e == ESP_OK) upd(A21_ICC, 0x1F, A21_ICC_500MA);
        e = charger_verify(A21_CV, 0x07, A21_CV_4V2, A21_ICC, 0x1F, A21_ICC_500MA, A21_CHG_CTRL, 0x02);
        if (e != ESP_OK) {
            return e;
        }
        // Verified: cell charging on. A failed check on an earlier boot (or
        // other firmware) may have left it off, and an ESP32 reset does not
        // reset the PMU. Written only when it is off, so the PMU's battery
        // safe mode is not left on every boot.
        uint8_t c = 0;
        e = rd(A21_CHG_CTRL, &c);
        if (e == ESP_OK && !(c & 0x02)) {
            ESP_LOGW(TAG, "cell charging was off (0x18=0x%02X): switching it on", c);
            e = upd(A21_CHG_CTRL, 0x02, 0x02);
            if (e == ESP_OK) e = rd(A21_CHG_CTRL, &c);
            if (e == ESP_OK && !(c & 0x02)) e = ESP_ERR_INVALID_RESPONSE;
        }
    } else {
        // AXP192 (not run on hardware here): enabled, 4.2 V, 450 mA, in one
        // write; termination (bit 4) kept. The readback includes the enable.
        upd(A19_CHG_CTRL1, 0xEF, A19_CHG_4V2_450MA);
        e = charger_verify(A19_CHG_CTRL1, 0xE0, 0x80 | (2 << 5), A19_CHG_CTRL1, 0x0F, 4, A19_CHG_CTRL1, 0x80);
        if (e != ESP_OK) {
            return e;
        }
    }
    if (e != ESP_OK) {
        s_charger = PMU_CHARGER_OFF;
        ESP_LOGE(TAG, "charger settings verified but charging could not be switched on: %s", esp_err_to_name(e));
        return e;
    }
    s_charger = PMU_CHARGER_OK;
    return ESP_OK;
}

// Battery sensing and the TS pin. Each write is tried on its own; none of
// them gates the rails.
static esp_err_t battery_setup(void)
{
    esp_err_t r = ESP_OK, e;
    if (s_kind == PMU_AXP2101) {
        // Battery-voltage ADC on; TS ADC off and the TS pin out of the charge
        // path: the T-Beam's TS is 100 ohm to GND, no thermistor, which in
        // thermistor mode reads as a hot cell and pauses charging ("abnormal
        // charging", as Meshtastic's init notes). Battery detection on, so
        // STATUS1 bit 3 means something.
        if ((e = upd(A21_ADC_EN, 0x03, 0x01)) != ESP_OK) r = e;
        if ((e = upd(A21_TS_CTRL, 0x1F, 0x10)) != ESP_OK) r = e;
        if ((e = upd(A21_BAT_DET, 0x01, 0x01)) != ESP_OK) r = e;
    } else {
        // Battery-voltage ADC on, TS ADC off (Meshtastic's T-Beam v1.1 init).
        r = upd(A19_ADC_EN1, 0x81, 0x80);
    }
    if (r != ESP_OK) {
        ESP_LOGW(TAG, "battery sensing / TS setup incomplete: %s", esp_err_to_name(r));
    }
    return r;
}

esp_err_t pmu_init(void)
{
    i2c_master_bus_handle_t bus;
    esp_err_t e = board_i2c_bus(&bus);
    if (e != ESP_OK) {
        return e;
    }
    if (i2c_master_probe(bus, PMU_ADDR, XFER_MS) != ESP_OK) {
        ESP_LOGW(TAG, "no PMU at 0x%02X: radio and GPS rails left as they are", PMU_ADDR);
        return ESP_ERR_NOT_FOUND;
    }
    i2c_device_config_t dc = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = PMU_ADDR,
        .scl_speed_hz = 400000,
    };
    e = i2c_master_bus_add_device(bus, &dc, &s_dev);
    if (e != ESP_OK) {
        return e;
    }
    uint8_t id = 0;
    for (int i = 0; i < 3; ++i) { // the probe proved it is there: retry a glitch
        e = rd(A21_CHIP_ID, &id); // same register on both chips
        if (e == ESP_OK) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "PMU at 0x%02X does not answer: %s", PMU_ADDR, esp_err_to_name(e));
        return e;
    }
    uint8_t en_reg, radio_bit, gps_bit, before = 0;
    if (id == A21_ID) {
        s_kind = PMU_AXP2101;
        en_reg = A21_LDO_EN0, radio_bit = A21_RADIO_BIT, gps_bit = A21_GPS_BIT;
        rd(en_reg, &before);
        e = upd(A21_ALDO2_V, 0x1F, (3300 - 500) / 100);
    } else if (id == A19_ID) {
        s_kind = PMU_AXP192;
        en_reg = A19_OUT_EN, radio_bit = A19_RADIO_BIT, gps_bit = A19_GPS_BIT;
        rd(en_reg, &before);
        e = upd(A19_LDO23_V, 0xF0, ((3300 - 1800) / 100) << 4);
    } else {
        ESP_LOGW(TAG, "unknown chip at 0x%02X (id 0x%02X): rails left as they are", PMU_ADDR, id);
        return ESP_ERR_NOT_FOUND;
    }
    // Radio on, GPS off (unused; its clock is one more source of birdies).
    // Gated only on the radio rail's voltage write.
    if (e == ESP_OK) e = upd(en_reg, radio_bit | gps_bit, radio_bit);
    uint8_t after = 0;
    rd(en_reg, &after);
    s_gps = (after & gps_bit) != 0;
    if (!(before & radio_bit)) {
        vTaskDelay(pdMS_TO_TICKS(20)); // the radio's power-on reset after its rail rises
    }
    ESP_LOGI(TAG, "%s (id 0x%02X): radio rail %s, GPS rail %s (enable reg 0x%02X: 0x%02X -> 0x%02X)",
             pmu_name(), id, (after & radio_bit) ? (before & radio_bit ? "on" : "switched on") : "OFF",
             s_gps ? "ON" : "off", en_reg, before, after);
    // After the rails, so neither ever leaves the radio unpowered.
    const esp_err_t be = battery_setup();
    const esp_err_t ce = charger_setup();
    pmu_log_state();
    return e != ESP_OK ? e : ce != ESP_OK ? ce : be;
}

pmu_charger_t pmu_charger(void)
{
    return s_charger;
}

const char *pmu_charger_name(void)
{
    switch (s_charger) {
    case PMU_CHARGER_OK: return "ok";
    case PMU_CHARGER_OFF: return "off";
    case PMU_CHARGER_UNVERIFIED: return "unverified";
    default: return "unknown";
    }
}

void pmu_log_state(void)
{
    vTaskDelay(pdMS_TO_TICKS(20)); // a first ADC conversion after enabling it
    static const uint8_t a21[] = {0x00, 0x01, 0x18, 0x30, 0x50, 0x61, 0x62, 0x63, 0x64, 0x67, 0x68, 0xA4};
    static const uint8_t a19[] = {0x00, 0x01, 0x33, 0x82};
    const uint8_t *regs = s_kind == PMU_AXP2101 ? a21 : a19;
    const size_t n = s_kind == PMU_AXP2101 ? sizeof(a21) : sizeof(a19);
    char line[160];
    int k = 0;
    for (size_t i = 0; i < n && k < (int)sizeof(line) - 12; ++i) {
        uint8_t v = 0;
        const bool ok = rd(regs[i], &v) == ESP_OK;
        k += snprintf(line + k, sizeof(line) - k, ok ? " %02X=%02X" : " %02X=??", regs[i], v);
    }
    int mv = 0;
    const bool bat = pmu_battery_mv(&mv);
    ESP_LOGI(TAG, "battery %s%d mV, %s, USB power %s | regs:%s", bat ? "" : "absent ", bat ? mv : 0,
             pmu_charging() ? "charging" : "not charging", pmu_usb_power() ? "yes" : "no", line);
}

pmu_kind_t pmu_kind(void)
{
    return s_kind;
}

const char *pmu_name(void)
{
    return s_kind == PMU_AXP2101 ? "AXP2101" : s_kind == PMU_AXP192 ? "AXP192" : "none";
}

bool pmu_battery_mv(int *mv)
{
    uint8_t st, h, l;
    if (s_kind == PMU_AXP2101) {
        if (rd(A21_STATUS1, &st) != ESP_OK || !(st & 0x08)) {
            return false;
        }
        if (rd(A21_VBAT_H, &h) != ESP_OK || rd(A21_VBAT_H + 1, &l) != ESP_OK) {
            return false;
        }
        *mv = ((h & 0x3F) << 8) | l;
        return *mv > 0;
    }
    if (s_kind == PMU_AXP192) {
        if (rd(A19_MODE, &st) != ESP_OK || !(st & 0x20)) {
            return false;
        }
        if (rd(A19_VBAT_H, &h) != ESP_OK || rd(A19_VBAT_H + 1, &l) != ESP_OK) {
            return false;
        }
        *mv = (int)((((uint32_t)h << 4) | (l & 0x0F)) * 11u / 10u);
        return *mv > 0;
    }
    return false;
}

bool pmu_charging(void)
{
    uint8_t v;
    if (s_kind == PMU_AXP2101) {
        return rd(A21_STATUS2, &v) == ESP_OK && ((v >> 5) & 0x03) == 0x01;
    }
    if (s_kind == PMU_AXP192) {
        return rd(A19_MODE, &v) == ESP_OK && (v & 0x40);
    }
    return false;
}

bool pmu_usb_power(void)
{
    uint8_t v;
    if (s_kind == PMU_AXP2101) {
        return rd(A21_STATUS1, &v) == ESP_OK && (v & 0x20);
    }
    if (s_kind == PMU_AXP192) {
        return rd(A19_POWER, &v) == ESP_OK && (v & 0xA0);
    }
    return false;
}

esp_err_t pmu_set_gps(bool on)
{
    esp_err_t e = ESP_ERR_INVALID_STATE;
    // The voltage first: the GPS rail's default is an eFuse value.
    if (s_kind == PMU_AXP2101) {
        e = on ? upd(A21_ALDO3_V, 0x1F, (3300 - 500) / 100) : ESP_OK;
        if (e == ESP_OK) e = upd(A21_LDO_EN0, A21_GPS_BIT, on ? A21_GPS_BIT : 0);
    } else if (s_kind == PMU_AXP192) {
        e = on ? upd(A19_LDO23_V, 0x0F, (3300 - 1800) / 100) : ESP_OK;
        if (e == ESP_OK) e = upd(A19_OUT_EN, A19_GPS_BIT, on ? A19_GPS_BIT : 0);
    }
    if (e == ESP_OK) {
        s_gps = on;
    }
    return e;
}

bool pmu_gps_on(void)
{
    return s_gps;
}

#else // no PMU on this board

esp_err_t pmu_init(void) { return ESP_ERR_NOT_SUPPORTED; }
void pmu_log_state(void) {}
pmu_charger_t pmu_charger(void) { return PMU_CHARGER_UNKNOWN; }
const char *pmu_charger_name(void) { return "unknown"; }
pmu_kind_t pmu_kind(void) { return PMU_NONE; }
const char *pmu_name(void) { return "none"; }
bool pmu_battery_mv(int *mv) { (void)mv; return false; }
bool pmu_charging(void) { return false; }
bool pmu_usb_power(void) { return false; }
esp_err_t pmu_set_gps(bool on) { (void)on; return ESP_ERR_NOT_SUPPORTED; }
bool pmu_gps_on(void) { return false; }

#endif
