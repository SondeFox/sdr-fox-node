// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Init table and timing follow the SSD1315 datasheet (Rev 0.10: charge-pump
// power-on sequence, 400 kHz I2C limit) and the SSD1306 command set. The
// upright orientation on the Meshnology W12 / Heltec V3 (segment remap A1,
// COM scan C8) is the one Meshtastic uses on these boards. See docs/UI.md §2.
#include "oled.h"

#include <string.h>

#include "board.h"
#include "esp_log.h"
#include "pmu.h"

#if BOARD_HAS_OLED

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "oled";

#define XFER_TIMEOUT_MS 50
#define RETRY_MS 30000u
#define POWER_CYCLE_MIN_MS 600000u

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static uint8_t s_addr;
static uint32_t s_hz = 400000;
static oled_state_t s_state;
static uint8_t s_shadow[1024]; // what the panel holds
static bool s_dirty_all = true;
static uint32_t s_errors, s_consecutive;
static uint32_t s_next_retry, s_last_cycle;
static bool s_cycled_once;
static int s_failed_retries;
static bool s_vext_done;

static void note_error(void)
{
    ++s_errors;
    s_dirty_all = true;
    if (++s_consecutive >= 3 && s_state == OLED_OK) {
        s_state = OLED_LOST;
        ESP_LOGW(TAG, "panel lost after %lu errors: running headless, retrying", (unsigned long)s_errors);
    }
}

static esp_err_t cmds(const uint8_t *c, size_t n)
{
    uint8_t buf[40];
    if (!s_dev || n + 1 > sizeof(buf)) {
        return ESP_ERR_INVALID_STATE;
    }
    buf[0] = 0x00; // control byte: commands follow
    memcpy(buf + 1, c, n);
    esp_err_t e = i2c_master_transmit(s_dev, buf, n + 1, XFER_TIMEOUT_MS);
    if (e != ESP_OK) {
        note_error();
    } else {
        s_consecutive = 0;
    }
    return e;
}

static esp_err_t data(const uint8_t *d, size_t n)
{
    static const uint8_t ctl = 0x40; // control byte: display data follows
    i2c_master_transmit_multi_buffer_info_t bufs[2] = {
        {.write_buffer = &ctl, .buffer_size = 1},
        {.write_buffer = d, .buffer_size = n},
    };
    esp_err_t e = i2c_master_multi_buffer_transmit(s_dev, bufs, 2, XFER_TIMEOUT_MS);
    if (e != ESP_OK) {
        note_error();
    } else {
        s_consecutive = 0;
    }
    return e;
}

static void vext_on(void)
{
#if OLED_VEXT >= 0
    // Level first, then output, so the pin never glitches to "off". GPIO45's
    // reset pull-down already has the rail on.
    gpio_set_level(OLED_VEXT, OLED_VEXT_ON);
    gpio_config_t io = {.pin_bit_mask = 1ull << OLED_VEXT, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&io);
    gpio_set_level(OLED_VEXT, OLED_VEXT_ON);
#endif
    vTaskDelay(pdMS_TO_TICKS(50)); // LDO < 1 ms + SSD1315 t0 20 ms
}

static void bus_down(void)
{
    if (s_dev) {
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
    }
    board_i2c_bus_delete(); // kept where a PMU shares it
    s_bus = NULL;
}

static esp_err_t bus_up(void)
{
    if (s_bus) {
        return ESP_OK;
    }
    return board_i2c_bus(&s_bus); // shared with the PMU on the T-Beam
}

static esp_err_t send_init(void)
{
    // Every register is set: after a software restart, or after another
    // firmware, the panel has not been through a power-on reset.
    const uint8_t init[] = {
        0xAE,                     // display off
        0xD5, 0x80,               // clock divide / oscillator
        0xA8, 0x3F,               // multiplex 64
        0xD3, 0x00,               // display offset 0
        0x40,                     // start line 0
        0x8D, 0x14,               // charge pump on, 7.5 V
        0x20, 0x00,               // horizontal addressing
        OLED_FLIP ? 0xA0 : 0xA1,  // segment remap
        OLED_FLIP ? 0xC0 : 0xC8,  // COM scan direction
        0xDA, 0x12,               // COM pins (128x64)
        0x81, 0x7F,               // contrast
        0xD9, 0xF1,               // pre-charge
        0xDB, 0x20,               // VCOMH deselect
        0x2E,                     // scrolling off
        0xA4,                     // display follows RAM
        0xA6,                     // normal (not inverted)
    };
    esp_err_t e = cmds(init, sizeof(init));
    if (e != ESP_OK) {
        return e;
    }
    // Clear RAM before the display turns on, so no stale frame flashes up.
    static const uint8_t win[] = {0x21, 0x00, 0x7F, 0x22, 0x00, 0x07};
    static const uint8_t zero[1024];
    e = cmds(win, sizeof(win));
    if (e == ESP_OK) {
        e = data(zero, sizeof(zero));
    }
    if (e == ESP_OK) {
        memset(s_shadow, 0, sizeof(s_shadow));
        s_dirty_all = false;
        const uint8_t on = 0xAF; // pixels appear ~100 ms later; no need to wait
        e = cmds(&on, 1);
    }
    return e;
}

// Probe, attach and initialise at the given clock.
static esp_err_t attach(uint32_t hz)
{
    esp_err_t e = bus_up();
    if (e != ESP_OK) {
        return e;
    }
    if (s_dev) {
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
    }
    static const uint8_t addrs[] = {0x3C, 0x3D};
    uint8_t found = 0;
    for (size_t i = 0; i < sizeof(addrs) && !found; ++i) {
        if (i2c_master_probe(s_bus, addrs[i], XFER_TIMEOUT_MS) == ESP_OK) {
            found = addrs[i];
        }
    }
    if (!found) {
        return ESP_ERR_NOT_FOUND;
    }
    i2c_device_config_t dc = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = found,
        .scl_speed_hz = hz,
    };
    e = i2c_master_bus_add_device(s_bus, &dc, &s_dev);
    if (e != ESP_OK) {
        return e;
    }
    s_consecutive = 0;
    e = send_init();
    if (e == ESP_OK) {
        s_addr = found;
        s_hz = hz;
        s_state = OLED_OK;
        s_failed_retries = 0;
    }
    return e;
}

esp_err_t oled_init(void)
{
    if (!s_vext_done) {
        vext_on();
        s_vext_done = true;
    }
    esp_err_t e = attach(400000);
    if (e == ESP_OK) {
        ESP_LOGI(TAG, "SSD1306/SSD1315 at 0x%02X, 400 kHz", s_addr);
    } else {
        ESP_LOGI(TAG, "no panel at 0x3C/0x3D (%s): running headless", esp_err_to_name(e));
        s_state = OLED_ABSENT;
    }
    return e;
}

esp_err_t oled_flush(const uint8_t frame[1024])
{
    if (s_state != OLED_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    int dirty = 0;
    bool page_dirty[8];
    for (int p = 0; p < 8; ++p) {
        page_dirty[p] = s_dirty_all || memcmp(frame + 128 * p, s_shadow + 128 * p, 128);
        dirty += page_dirty[p];
    }
    if (!dirty) {
        return ESP_OK;
    }
    if (dirty >= 6) { // one 1 KB burst beats six window commands
        static const uint8_t win[] = {0x21, 0x00, 0x7F, 0x22, 0x00, 0x07};
        esp_err_t e = cmds(win, sizeof(win));
        if (e == ESP_OK) {
            e = data(frame, 1024);
        }
        if (e != ESP_OK) {
            return e;
        }
        memcpy(s_shadow, frame, 1024);
        s_dirty_all = false;
        return ESP_OK;
    }
    for (int p = 0; p < 8; ++p) {
        if (!page_dirty[p]) {
            continue;
        }
        const uint8_t win[] = {0x21, 0x00, 0x7F, 0x22, (uint8_t)p, (uint8_t)p};
        esp_err_t e = cmds(win, sizeof(win));
        if (e == ESP_OK) {
            e = data(frame + 128 * p, 128); // ~2.9 ms at 400 kHz
        }
        if (e != ESP_OK) {
            return e; // note_error() marked every page dirty
        }
        memcpy(s_shadow + 128 * p, frame + 128 * p, 128);
    }
    s_dirty_all = false;
    return ESP_OK;
}

esp_err_t oled_power(bool on)
{
    if (s_state != OLED_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    // Off: display off, then charge pump off. On: pump on, then display on.
    static const uint8_t off[] = {0xAE, 0x8D, 0x10};
    static const uint8_t on_[] = {0x8D, 0x14, 0xAF};
    return on ? cmds(on_, sizeof(on_)) : cmds(off, sizeof(off));
}

esp_err_t oled_contrast(uint8_t c)
{
    if (s_state != OLED_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t b[] = {0x81, c};
    return cmds(b, sizeof(b));
}

void oled_invalidate(void)
{
    s_dirty_all = true;
}

void oled_service(uint32_t now_ms)
{
    if (s_state == OLED_OK) {
        return;
    }
    if (s_next_retry == 0) {
        s_next_retry = now_ms + RETRY_MS;
        return;
    }
    if ((int32_t)(now_ms - s_next_retry) < 0) {
        return;
    }
    s_next_retry = now_ms + RETRY_MS;
    const bool was_lost = s_state == OLED_LOST;
    if (was_lost && s_failed_retries >= 3 &&
        (!s_cycled_once || (uint32_t)(now_ms - s_last_cycle) >= POWER_CYCLE_MIN_MS)) {
#if OLED_VEXT >= 0
        // Last resort: power-cycle the panel, with the bus released so the
        // module is not back-powered through SDA/SCL.
        ESP_LOGW(TAG, "power-cycling the panel");
        bus_down();
        gpio_config_t io = {.pin_bit_mask = (1ull << OLED_SDA) | (1ull << OLED_SCL), .mode = GPIO_MODE_INPUT};
        gpio_config(&io);
        gpio_set_level(OLED_VEXT, !OLED_VEXT_ON);
        vTaskDelay(pdMS_TO_TICKS(200));
        vext_on();
#endif
        s_cycled_once = true;
        s_last_cycle = now_ms;
        s_failed_retries = 0;
    } else if (s_bus) {
        i2c_master_bus_reset(s_bus);
    }
    esp_err_t e = attach(400000);
    if (e != ESP_OK && e != ESP_ERR_NOT_FOUND) {
        e = attach(100000);
    }
    if (e == ESP_OK) {
        ESP_LOGI(TAG, "panel back at 0x%02X, %lu Hz", s_addr, (unsigned long)s_hz);
        s_dirty_all = true;
    } else if (was_lost) {
        ++s_failed_retries;
    }
}

oled_state_t oled_state(void)
{
    return s_state;
}

uint8_t oled_addr(void)
{
    return s_state == OLED_ABSENT ? 0 : s_addr;
}

uint32_t oled_errors(void)
{
    return s_errors;
}

uint32_t oled_hz(void)
{
    return s_hz;
}

#else // no panel on this board

esp_err_t oled_init(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t oled_flush(const uint8_t frame[1024]) { (void)frame; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t oled_power(bool on) { (void)on; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t oled_contrast(uint8_t c) { (void)c; return ESP_ERR_NOT_SUPPORTED; }
void oled_invalidate(void) {}
void oled_service(uint32_t now_ms) { (void)now_ms; }
oled_state_t oled_state(void) { return OLED_ABSENT; }
uint8_t oled_addr(void) { return 0; }
uint32_t oled_errors(void) { return 0; }
uint32_t oled_hz(void) { return 0; }

#endif
