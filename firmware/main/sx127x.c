// SPDX-License-Identifier: MIT OR Apache-2.0
#include "sx127x.h"

#include <stdlib.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "sx127x";

// FSK/OOK register map (subset).
enum {
    REG_OPMODE = 0x01,
    REG_BITRATE_MSB = 0x02,
    REG_BITRATE_LSB = 0x03,
    REG_FRF_MSB = 0x06,
    REG_FRF_MID = 0x07,
    REG_FRF_LSB = 0x08,
    REG_LNA = 0x0C,
    REG_RX_CONFIG = 0x0D,
    REG_RSSI_CONFIG = 0x0E,
    REG_RSSI_VALUE = 0x11,
    REG_RX_BW = 0x12,
    REG_AFC_BW = 0x13,
    REG_OOK_PEAK = 0x14,
    REG_PREAMBLE_DETECT = 0x1F,
    REG_SYNC_CONFIG = 0x27,
    REG_PACKET_CONFIG1 = 0x30,
    REG_PACKET_CONFIG2 = 0x31,
    REG_IMAGE_CAL = 0x3B,
    REG_DIO_MAPPING1 = 0x40,
    REG_DIO_MAPPING2 = 0x41,
    REG_VERSION = 0x42,
    REG_PLL_HOP = 0x44,
    REG_BITRATE_FRAC_1276 = 0x5D, // SX1276: 0x70 is RegPll there, never write it
    REG_BITRATE_FRAC_1272 = 0x70,
};

#define VERSION_1276 0x12
#define VERSION_1272 0x22

// RegOpMode: LongRangeMode=0 (FSK/OOK), ModulationType=00 (FSK). Bit 3 is
// LowFrequencyModeOn on the SX1276 (set for bands 2/3, at or below 525 MHz)
// and ModulationShaping bit 0 on the SX1272 (TX only; kept 0).
#define OPMODE_LF_1276 0x08
#define LF_MAX_HZ 525000000u
#define MODE_SLEEP 0x00
#define MODE_STDBY 0x01
#define MODE_RX 0x05

// RegRxConfig bits.
#define RXCFG_RESTART_NO_PLL 0x40
#define RXCFG_RESTART_PLL 0x20
#define RXCFG_AFC_AUTO 0x10
#define RXCFG_AGC_AUTO 0x08
#define RXCFG_TRIG_RSSI 0x01

static spi_device_handle_t s_dev;
static sx127x_chip_t s_chip;
static int s_rst = -1;
static uint32_t s_freq;
static uint32_t s_cal_freq;
static uint8_t s_rxcfg = RXCFG_AGC_AUTO | RXCFG_TRIG_RSSI;

uint8_t sx127x_read(uint8_t reg)
{
    spi_transaction_t t = {
        .length = 16,
        .flags = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA,
        .tx_data = {reg & 0x7F, 0},
    };
    spi_device_polling_transmit(s_dev, &t);
    return t.rx_data[1];
}

void sx127x_write(uint8_t reg, uint8_t val)
{
    spi_transaction_t t = {
        .length = 16,
        .flags = SPI_TRANS_USE_TXDATA,
        .tx_data = {reg | 0x80, val},
    };
    spi_device_polling_transmit(s_dev, &t);
}

sx127x_chip_t sx127x_chip(void)
{
    return s_chip;
}

const char *sx127x_chip_name(void)
{
    return s_chip == SX127X_CHIP_1272 ? "SX1272" : s_chip == SX127X_CHIP_1276 ? "SX1276" : "SX127x";
}

void sx127x_freq_range(uint32_t *lo_hz, uint32_t *hi_hz)
{
    *lo_hz = s_chip == SX127X_CHIP_1272 ? 860000000u : 137000000u;
    *hi_hz = 1020000000u;
}

static uint8_t opmode_base(void)
{
    return (s_chip == SX127X_CHIP_1276 && s_freq <= LF_MAX_HZ) ? OPMODE_LF_1276 : 0x00;
}

static void set_mode(uint8_t mode)
{
    sx127x_write(REG_OPMODE, opmode_base() | mode);
}

esp_err_t sx127x_init(const sx127x_pins_t *pins, uint8_t *version)
{
    spi_bus_config_t bus = {
        .mosi_io_num = pins->mosi,
        .miso_io_num = pins->miso,
        .sclk_io_num = pins->sck,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 64,
    };
    esp_err_t err = spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_DISABLED);
    if (err != ESP_OK) {
        return err;
    }
    spi_device_interface_config_t dev = {
        .clock_speed_hz = 8 * 1000 * 1000,
        .mode = 0,
        .spics_io_num = pins->cs,
        .queue_size = 1,
    };
    err = spi_bus_add_device(SPI3_HOST, &dev, &s_dev);
    if (err != ESP_OK) {
        return err;
    }

    s_rst = pins->rst;
    if (s_rst >= 0) {
        gpio_reset_pin(s_rst);
        gpio_set_direction(s_rst, GPIO_MODE_OUTPUT);
        gpio_set_level(s_rst, 0);
        esp_rom_delay_us(200);
        gpio_set_level(s_rst, 1);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    uint8_t v = sx127x_read(REG_VERSION);
    if (version) {
        *version = v;
    }
    if (v == VERSION_1276 || v == 0x11 || v == 0x13) { // 0x11/0x13: early RFM9x and SX1278 variants
        s_chip = SX127X_CHIP_1276;
    } else if (v == VERSION_1272) {
        s_chip = SX127X_CHIP_1272;
    } else {
        ESP_LOGE(TAG, "unexpected RegVersion 0x%02x (want 0x12 for SX1276/77/78/79, 0x22 for SX1272/73)", v);
        return ESP_ERR_NOT_FOUND;
    }
    // LongRangeMode can only change in sleep.
    sx127x_write(REG_OPMODE, MODE_SLEEP);
    vTaskDelay(pdMS_TO_TICKS(2));
    set_mode(MODE_SLEEP);
    set_mode(MODE_STDBY);
    vTaskDelay(pdMS_TO_TICKS(2));
    return ESP_OK;
}

static void write_frf(uint32_t freq_hz)
{
    // Frf = f / Fstep, Fstep = FXOSC / 2^19.
    uint64_t frf = (((uint64_t)freq_hz << 19) + SX127X_FXOSC / 2) / SX127X_FXOSC;
    sx127x_write(REG_FRF_MSB, (uint8_t)(frf >> 16));
    sx127x_write(REG_FRF_MID, (uint8_t)(frf >> 8));
    sx127x_write(REG_FRF_LSB, (uint8_t)frf); // with FastHopOn, LSB applies it
    s_freq = freq_hz;
}

void sx127x_set_bitrate(uint32_t bitrate)
{
    if (bitrate == 0) {
        return;
    }
    // BitRate = FXOSC / (BitRate(15:0) + BitRateFrac/16)
    uint32_t br16 = (uint32_t)(((uint64_t)SX127X_FXOSC * 16u + bitrate / 2) / bitrate);
    uint32_t whole = br16 >> 4;
    if (whole > 0xFFFF) {
        whole = 0xFFFF;
    }
    sx127x_write(REG_BITRATE_MSB, (uint8_t)(whole >> 8));
    sx127x_write(REG_BITRATE_LSB, (uint8_t)whole);
    sx127x_write(s_chip == SX127X_CHIP_1272 ? REG_BITRATE_FRAC_1272 : REG_BITRATE_FRAC_1276,
                 (uint8_t)(br16 & 0x0F));
}

// RxBw = FXOSC / (Mant * 2^(Exp + 2)), Mant in {16, 20, 24}, Exp 1..7.
static uint8_t rxbw_code(uint32_t want_hz, uint32_t *got_hz)
{
    static const uint8_t mants[3] = {16, 20, 24};
    uint32_t best_err = UINT32_MAX;
    uint8_t best = 0;
    uint32_t best_hz = 0;
    for (uint8_t e = 1; e <= 7; ++e) {
        for (uint8_t m = 0; m < 3; ++m) {
            uint32_t bw = SX127X_FXOSC / ((uint32_t)mants[m] << (e + 2));
            uint32_t err = bw > want_hz ? bw - want_hz : want_hz - bw;
            if (err < best_err) {
                best_err = err;
                best = (uint8_t)((m << 3) | e);
                best_hz = bw;
            }
        }
    }
    if (got_hz) {
        *got_hz = best_hz;
    }
    return best;
}

uint32_t sx127x_set_rxbw(uint32_t rxbw_hz)
{
    uint32_t got = 0, afc_got = 0;
    sx127x_write(REG_RX_BW, rxbw_code(rxbw_hz, &got));
    sx127x_write(REG_AFC_BW, rxbw_code(rxbw_hz * 2, &afc_got));
    sx127x_write(REG_RX_CONFIG, s_rxcfg | RXCFG_RESTART_NO_PLL);
    return got;
}

void sx127x_set_lna(uint8_t step, bool agc)
{
    if (step < 1) step = 1;
    if (step > 6) step = 6;
    s_rxcfg = agc ? (RXCFG_AGC_AUTO | RXCFG_TRIG_RSSI) : 0;
    // LnaGain bits 7..5; boost bits only matter on the HF port.
    sx127x_write(REG_LNA, (uint8_t)(step << 5));
    sx127x_write(REG_RX_CONFIG, s_rxcfg | RXCFG_RESTART_NO_PLL);
}

float sx127x_rssi_dbm(void)
{
    return -0.5f * (float)sx127x_read(REG_RSSI_VALUE);
}

// RX, read back: a mode write during a calibration is lost.
static void enter_rx(void)
{
    for (int i = 0; i < 5; ++i) {
        set_mode(MODE_RX);
        if ((sx127x_read(REG_OPMODE) & 0x07) == MODE_RX) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    ESP_LOGW(TAG, "RX mode does not stick (opmode 0x%02x)", sx127x_read(REG_OPMODE));
}

void sx127x_image_cal(void)
{
    set_mode(MODE_STDBY);
    vTaskDelay(pdMS_TO_TICKS(1));
    uint8_t v = sx127x_read(REG_IMAGE_CAL);
    sx127x_write(REG_IMAGE_CAL, (uint8_t)((v & ~0x80) | 0x40)); // ImageCalStart, AutoImageCal off
    // ImageCalRunning is not set the instant ImageCalStart is written: polling
    // straight away can see "done" and send the RX command mid-calibration,
    // where it is dropped (the chip stays in standby). The calibration itself
    // takes about 10 ms.
    vTaskDelay(pdMS_TO_TICKS(2));
    for (int i = 0; i < 50 && (sx127x_read(REG_IMAGE_CAL) & 0x20); ++i) {
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    s_cal_freq = s_freq;
    enter_rx();
}

esp_err_t sx127x_start_fsk_continuous_rx(uint32_t freq_hz, uint32_t rxbw_hz, uint32_t bitrate)
{
    set_mode(MODE_STDBY);
    vTaskDelay(pdMS_TO_TICKS(1));

    sx127x_write(REG_PLL_HOP, 0x80 | (sx127x_read(REG_PLL_HOP) & 0x7F)); // FastHopOn
    write_frf(freq_hz);
    sx127x_set_bitrate(bitrate);
    sx127x_set_rxbw(rxbw_hz);

    sx127x_write(REG_LNA, 1 << 5);            // G1, no boost
    sx127x_write(REG_RSSI_CONFIG, 0x03);      // offset 0, 16-sample smoothing
    sx127x_write(REG_OOK_PEAK, 0x08);         // BitSyncOn = 0: raw DATA on DIO2
    sx127x_write(REG_PREAMBLE_DETECT, 0x00);  // preamble detector off
    sx127x_write(REG_SYNC_CONFIG, 0x00);      // no sync word, no auto-restart
    sx127x_write(REG_PACKET_CONFIG1, 0x00);   // no whitening/CRC (unused in continuous)
    sx127x_write(REG_PACKET_CONFIG2, 0x00);   // DataMode = 0: continuous
    sx127x_write(REG_DIO_MAPPING1, 0x00);     // DIO2 = DATA in continuous mode
    sx127x_write(REG_DIO_MAPPING2, 0x00);
    sx127x_write(REG_RX_CONFIG, s_rxcfg);

    sx127x_image_cal(); // also enters RX
    sx127x_write(REG_RX_CONFIG, s_rxcfg | RXCFG_RESTART_PLL);
    ESP_LOGI(TAG, "%s FSK continuous RX at %lu Hz (opmode 0x%02x, pkt2 0x%02x, ookpeak 0x%02x)",
             sx127x_chip_name(), (unsigned long)freq_hz, sx127x_read(REG_OPMODE), sx127x_read(REG_PACKET_CONFIG2),
             sx127x_read(REG_OOK_PEAK));
    return ESP_OK;
}

void sx127x_set_frequency(uint32_t freq_hz, bool restart)
{
    if (freq_hz == s_freq) {
        return;
    }
    const uint8_t base = opmode_base();
    write_frf(freq_hz);
    if (opmode_base() != base) {
        enter_rx(); // SX1276 crossed 525 MHz: LowFrequencyModeOn follows
    }
    if (restart) {
        uint32_t d = freq_hz > s_cal_freq ? freq_hz - s_cal_freq : s_cal_freq - freq_hz;
        if (d > 5000000u) {
            sx127x_image_cal();
        }
        sx127x_write(REG_RX_CONFIG, s_rxcfg | RXCFG_RESTART_PLL);
    }
}
