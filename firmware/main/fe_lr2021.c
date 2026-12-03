// SPDX-License-Identifier: MIT OR Apache-2.0
//
// LR2021 front end: real CS16 baseband through the chip's undocumented raw
// I/Q route (ROM 1.24), streamed as native IQ (FE_KIND_IQ).
//
//   reader task (core 1, above the engine) -- woken every 300 us by an
//   esp_timer -- drains the 1 KB FIFO into a 16 KB ring; the engine pulls
//   pairs out of the ring in read_iq(). The FIFO lasts ~1 ms at 250 kS/s,
//   less than a FreeRTOS tick, hence the timer rather than vTaskDelay.
//
// Rules this follows, with their sources, are listed in lr20xx.c. In short:
// reset + new session for every retune or loss; gain is the only thing that
// changes live; no other radio work while a session runs.
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "board.h"
#include "driver/gpio.h"
#include "driver/gptimer.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "frontend.h"
#include "engine.h"
#include "lr20xx.h"
#include "settings.h"

static const char *TAG = "fe_lr2021";

#if BOARD_HAS_LR20XX

#define SPI_HZ (16 * 1000 * 1000) // datasheet maximum; W12-verified at 250 kS/s
#define WAKE_US 600         // periodic: ~600 B per wake at 1 MB/s, ~400 B of headroom
#define RING_PAIRS 4096u          // 16 KB, ~16 ms at 250 kS/s; the most seen waiting is about 570 pairs
#define READ_PAIRS 1024u
#define NOMINAL_RATE 250000.0     // 4 x LoRa BW 62.5 kHz

// The LO sits this far from the client's centre (frontend_t.lo_offset_hz).
// The receiver also hears a strong signal's 3rd harmonic through the 3rd LO
// harmonic: an inverted copy with 3x the deviation at -3x its offset from the
// LO. Tuned onto a 400 MHz RS41, both copies landed on the centre and neither
// decoded (docs/VALIDATION.md). With the LO 10 kHz below, the copy lands
// 40 kHz below the sonde, on the side away from the SPI spur at 400.02 MHz,
// and the LO's DC 10 kHz below. Past ~15 kHz the sonde nears the edge of the
// LoRa BW 62.5 channel filter and decoding suffers.
#ifndef LR_LO_OFFSET_HZ
#define LR_LO_OFFSET_HZ (-10000)
#endif

// ------------------------------------------------------------------- HAL

static spi_device_handle_t s_spi;
static DMA_ATTR uint8_t s_small_tx[64] __attribute__((aligned(4)));
static DMA_ATTR uint8_t s_small_rx[64] __attribute__((aligned(4)));

static int hal_xfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len)
{
    (void)ctx;
    spi_transaction_t t = {0};
    t.length = len * 8;
    if (len <= sizeof(s_small_tx)) {
        // Copy small frames through aligned static buffers: unaligned or odd
        // lengths make ESP-IDF allocate a bounce buffer per transfer (R2.32).
        const size_t padded = (len + 3) & ~(size_t)3;
        memcpy(s_small_tx, tx, len);
        memset(s_small_tx + len, 0, padded - len);
        t.tx_buffer = s_small_tx;
        t.rx_buffer = s_small_rx;
        t.rxlength = len * 8;
        if (spi_device_polling_transmit(s_spi, &t) != ESP_OK) {
            return -1;
        }
        if (rx) {
            memcpy(rx, s_small_rx, len);
        }
        return 0;
    }
    // FIFO frames: caller buffers are aligned and len % 4 == 0. Interrupt-
    // driven DMA so the task blocks (frees core 1 for the engine) instead of
    // spinning for the ~0.5 us per byte the bus takes.
    t.tx_buffer = tx;
    t.rx_buffer = rx;
    t.rxlength = len * 8;
    return spi_device_transmit(s_spi, &t) == ESP_OK ? 0 : -1;
}

static int hal_wait_busy(void *ctx, uint32_t timeout_us)
{
    (void)ctx;
    int64_t t0 = esp_timer_get_time();
    while (gpio_get_level(LR_PIN_BUSY)) {
        int64_t el = esp_timer_get_time() - t0;
        if (el > (int64_t)timeout_us) {
            return -1;
        }
        if (el > 2000) {
            vTaskDelay(1); // calibrations take milliseconds
        }
    }
    return 0;
}

static void hal_reset(void *ctx, bool asserted)
{
    (void)ctx;
    gpio_set_level(LR_PIN_NRESET, asserted ? 0 : 1);
}

static void hal_delay(void *ctx, uint32_t us)
{
    (void)ctx;
    if (us >= 2000) {
        vTaskDelay(pdMS_TO_TICKS((us + 999) / 1000));
    } else {
        esp_rom_delay_us(us);
    }
}

// ----------------------------------------------------------------- state

static lr20xx_t s_dev;
static lr20xx_raw_reader_t s_rd;
static SemaphoreHandle_t s_bus;
static TaskHandle_t s_task;
static gptimer_handle_t s_gpt;

static int16_t *s_ring;           // RING_PAIRS interleaved pairs
static volatile uint32_t s_head;  // written by the reader
static volatile uint32_t s_tail;  // written by the engine
static uint32_t s_ring_drops;
static uint32_t s_ring_peak;      // most pairs waiting in the ring since the last statistics line

static volatile uint32_t s_want_freq = 403000000u;
static volatile bool s_restart;
static volatile int s_want_gain = -1; // -1: nothing pending
static uint8_t s_gain_step = 12;
static bool s_auto_gain = true;
static volatile double s_rate = NOMINAL_RATE;
static volatile float s_level_dbfs = -120.f;
static volatile bool s_level_valid;          // false until the first measurement
static volatile float s_peak_dbfs = -120.f;  // max 100 ms window power since last stats line
static volatile float s_min_dbfs = 0.f;      // min 100 ms window power since last stats line
static uint32_t s_sessions, s_losses, s_errors;
static volatile uint64_t s_sess_pairs;
static int64_t s_sess_t0;              // session clock start: right after the set-up returns
static volatile uint32_t s_gen;        // bumped by the reader when a new session starts
static volatile uint32_t s_gen_head;   // ring head at that moment (older samples are stale)
static uint32_t s_seen_gen;            // consumer side
static uint32_t s_stalls;
static volatile uint64_t s_reader_busy_us; // time spent draining, for CPU accounting
static int s_last_err;
static bool s_running;

// Boards without a DIO-driven RF switch (W16) leave the lists undefined.
#ifdef LR_RXSWITCH_DIO_HIGH
static const uint8_t s_dio_high[] = LR_RXSWITCH_DIO_HIGH;
#define N_DIO_HIGH sizeof(s_dio_high)
#else
static const uint8_t *const s_dio_high = NULL;
#define N_DIO_HIGH 0
#endif
#ifdef LR_RXSWITCH_DIO_LOW
static const uint8_t s_dio_low[] = LR_RXSWITCH_DIO_LOW;
#define N_DIO_LOW sizeof(s_dio_low)
#else
static const uint8_t *const s_dio_low = NULL;
#define N_DIO_LOW 0
#endif

// SondeFox/rtl_tcp gain in tenths of a dB -> chip step (R2.25 table).
static const int s_ladder[13] = {-80, -20, 40, 90, 140, 183, 225, 280, 325, 380, 433, 475, 535};

static uint8_t step_for_tenth_db(int tenth)
{
    int best = 0;
    for (int i = 1; i < 13; ++i) {
        if (abs(s_ladder[i] - tenth) < abs(s_ladder[best] - tenth)) {
            best = i;
        }
    }
    return (uint8_t)(best + 1);
}

static const char *err_name(int e)
{
    switch (e) {
    case LR20XX_OK: return "ok";
    case LR20XX_ERR_BUSY: return "BUSY stuck high";
    case LR20XX_ERR_SPI: return "SPI error";
    case LR20XX_ERR_STATUS: return "command failed";
    case LR20XX_ERR_NO_CHIP: return "no chip (status 00/FF)";
    case LR20XX_ERR_VERSION: return "ROM is not 1.24 (raw route unverified)";
    case LR20XX_ERR_PATCHED: return "a Semtech PRAM patch is active";
    case LR20XX_ERR_ARG: return "bad argument";
    case LR20XX_ERR_XOSC: return "TCXO did not start";
    default: return "error";
    }
}

static int start_session(uint32_t freq)
{
    lr20xx_raw_cfg_t cfg = {
        .freq_hz = freq,
        .bw_code = LR20XX_LORA_BW_62K5,
        .gain_step = s_gain_step,
        .dio_high = s_dio_high,
        .n_dio_high = N_DIO_HIGH,
        .dio_low = s_dio_low,
        .n_dio_low = N_DIO_LOW,
#if LR_HAS_TCXO
        .tcxo_start_us = LR_TCXO_START_US,
        .tcxo_tune = LR_TCXO_TUNE,
#endif
    };
    int err = lr20xx_raw_start(&s_dev, &cfg, &s_rd);
    s_sess_t0 = esp_timer_get_time(); // before any logging: the FIFO is already filling
    s_last_err = err;
    if (err) {
        uint16_t chip_err = 0;
        lr20xx_get_errors(&s_dev, &chip_err);
        ESP_LOGE(TAG, "session at %lu Hz failed: %s at opcode 0x%04x (stat %02x %02x, chip errors 0x%04x)",
                 (unsigned long)freq, err_name(err), s_dev.failed_op, s_dev.last_stat[0],
                 s_dev.last_stat[1], chip_err);
        return err;
    }
    ++s_sessions;
    if (s_sessions <= 3) {
        ESP_LOGI(TAG, "session %lu at %lu Hz: route stat1 0x%02x, ClearRxFifo stat1 0x%02x, "
                      "errors 0x%04x, [0x800FF8]=0x%08lx",
                 (unsigned long)s_sessions, (unsigned long)freq, s_dev.route_stat,
                 s_dev.clear_fifo_stat, s_dev.errors_after_setup, (unsigned long)s_dev.patch_marker);
    }
    return 0;
}

// Hardware timer ISR on core 1: wakes the reader with sub-tick, Wi-Fi-proof
// timing (an esp_timer callback runs in a core-0 task that Wi-Fi can delay
// past the FIFO's ~400 us of headroom).
static bool IRAM_ATTR on_alarm(gptimer_handle_t t, const gptimer_alarm_event_data_t *e, void *ctx)
{
    (void)t;
    (void)e;
    (void)ctx;
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_task, &woken);
    return woken == pdTRUE;
}

static esp_err_t start_wake_timer(void)
{
    gptimer_config_t tc = {
        .clk_src = GPTIMER_CLK_SRC_DEFAULT,
        .direction = GPTIMER_COUNT_UP,
        .resolution_hz = 1000000,
    };
    esp_err_t e = gptimer_new_timer(&tc, &s_gpt);
    if (e != ESP_OK) {
        return e;
    }
    gptimer_event_callbacks_t cbs = {.on_alarm = on_alarm};
    e = gptimer_register_event_callbacks(s_gpt, &cbs, NULL); // interrupt lands on this core
    if (e != ESP_OK) {
        return e;
    }
    gptimer_alarm_config_t ac = {
        .alarm_count = WAKE_US,
        .reload_count = 0,
        .flags.auto_reload_on_alarm = true,
    };
    e = gptimer_set_alarm_action(s_gpt, &ac);
    if (e == ESP_OK) {
        e = gptimer_enable(s_gpt);
    }
    if (e == ESP_OK) {
        e = gptimer_start(s_gpt);
    }
    return e;
}

static void push_ring(const int16_t *pairs, size_t n)
{
    uint32_t head = s_head;
    const uint32_t tail = __atomic_load_n(&s_tail, __ATOMIC_ACQUIRE);
    const uint32_t free_pairs = RING_PAIRS - (head - tail);
    if (head - tail + (uint32_t)n > s_ring_peak) {
        s_ring_peak = head - tail + (uint32_t)n;
    }
    if (n > free_pairs) {
        s_ring_drops += (uint32_t)(n - free_pairs);
        n = free_pairs;
    }
    for (size_t i = 0; i < n; ++i) {
        const uint32_t k = (head + (uint32_t)i) & (RING_PAIRS - 1);
        s_ring[2 * k] = pairs[2 * i];
        s_ring[2 * k + 1] = pairs[2 * i + 1];
    }
    __atomic_store_n(&s_head, head + (uint32_t)n, __ATOMIC_RELEASE);
}

// Console output over USB can block for milliseconds, longer than the FIFO
// lasts, so status lines come from here (core 0, low priority), never from
// the reader.
static void stats_task(void *arg)
{
    (void)arg;
    uint64_t busy0 = 0, out0 = 0;
    uint32_t drops0 = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10000));
        engine_status_t st;
        engine_get_status(&st);
        const uint64_t busy = s_reader_busy_us, out = st.samples_out;
        const uint32_t drops = s_ring_drops;
        ESP_LOGI(TAG, "rate %.1f S/s, %llu pairs this session, sessions %lu, losses %lu, errors %lu, "
                      "ring drops %.0f/s, ring peak %lu of %u pairs, peak FIFO %u B, level %.1f dBFS (100 ms min %.1f / max %.1f), step %u | "
                      "reader busy %.1f%%, engine load %.1f%%, engine out %.0f S/s, iq scale %.3f, %.3f MHz",
                 s_rate, (unsigned long long)s_sess_pairs, (unsigned long)s_sessions,
                 (unsigned long)s_losses, (unsigned long)(s_errors + s_stalls), (drops - drops0) / 10.0,
                 (unsigned long)s_ring_peak, RING_PAIRS, s_rd.peak_level, s_level_dbfs, s_min_dbfs, s_peak_dbfs, s_gain_step, (busy - busy0) / 1e5,
                 st.cpu_load * 100, (out - out0) / 10.0, st.iq_scale, s_want_freq / 1e6);
        ESP_LOGI(TAG, "heap: internal free %u (min %u), PSRAM free %u; blocks queued %lu, dropped %lu",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned long)st.blocks_queued,
                 (unsigned long)st.blocks_dropped);
        s_peak_dbfs = -120.f;
        s_ring_peak = 0;
        s_min_dbfs = 0.f;
        busy0 = busy;
        out0 = out;
        drops0 = drops;
    }
}

static void reader_task(void *arg)
{
    (void)arg;
    uint8_t *buf = heap_caps_aligned_alloc(4, 2 + 1024 + 4, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    int16_t *pairs = heap_caps_malloc(READ_PAIRS * 4, MALLOC_CAP_INTERNAL);
    if (!buf || !pairs) {
        ESP_LOGE(TAG, "no memory for the reader");
        vTaskDelete(NULL);
        return;
    }
    // The wake timer's interrupt is allocated on the core that registers it:
    // do it here, on core 1, next to this task.
    if (start_wake_timer() != ESP_OK) {
        ESP_LOGE(TAG, "wake timer failed");
        vTaskDelete(NULL);
        return;
    }
    // Rate measurement over the current session.
    int64_t sess_t0 = 0;
    uint64_t sess_pairs = 0;
    int64_t last_data = 0;
    // Least-squares fit of cumulative pairs vs time, one point per second:
    // the slope is the rate, and any fixed count offset (set-up, the FIFO
    // level at the first read) lands in the intercept instead.
    double fit_t = 0, fit_n = 0, fit_tt = 0, fit_tn = 0;
    uint32_t fit_k = 0;
    double pow_acc = 0;
    uint32_t pow_n = 0;
    int64_t last_rate_update = 0;
    float win_acc = 0;
    uint32_t win_n = 0;
    int64_t win_t0 = 0;

    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));

        if (s_restart || !s_running) {
            xSemaphoreTake(s_bus, portMAX_DELAY);
            if (s_running) {
                lr20xx_raw_stop(&s_dev);
            }
            s_restart = false;
            s_running = start_session(s_want_freq) == 0;
            xSemaphoreGive(s_bus);
            sess_t0 = s_sess_t0;
            sess_pairs = 0;
            fit_t = fit_n = fit_tt = fit_tn = 0;
            fit_k = 0;
            last_data = esp_timer_get_time();
            // Everything already in the ring belongs to the previous session
            // (old frequency, or before a gap). The consumer drops it.
            s_gen_head = __atomic_load_n(&s_head, __ATOMIC_ACQUIRE);
            __atomic_store_n(&s_gen, s_gen + 1, __ATOMIC_RELEASE);
            if (!s_running) {
                ++s_errors;
                vTaskDelay(pdMS_TO_TICKS(500)); // do not hammer a sick chip
                continue;
            }
        }
        if (s_want_gain >= 0) {
            xSemaphoreTake(s_bus, portMAX_DELAY);
            s_gain_step = (uint8_t)s_want_gain;
            s_want_gain = -1;
            int e = lr20xx_raw_set_gain(&s_dev, s_gain_step);
            xSemaphoreGive(s_bus);
            if (e) {
                ESP_LOGW(TAG, "gain change failed: %s", err_name(e));
            }
        }

        size_t got = 0;
        bool lost = false;
        const int64_t d0 = esp_timer_get_time();
        xSemaphoreTake(s_bus, portMAX_DELAY);
        int err = lr20xx_raw_drain(&s_dev, &s_rd, buf, 2 + 1024, pairs, READ_PAIRS, &got, &lost);
        xSemaphoreGive(s_bus);
        s_reader_busy_us += (uint64_t)(esp_timer_get_time() - d0);
        if (got) {
            last_data = esp_timer_get_time();
            push_ring(pairs, got);
            sess_pairs += got;
            for (size_t i = 0; i < got; i += 8) { // decimated power estimate
                const float a = pairs[2 * i], b = pairs[2 * i + 1];
                pow_acc += (double)(a * a + b * b);
                ++pow_n;
                win_acc += a * a + b * b;
                ++win_n;
            }
            const int64_t tnow = esp_timer_get_time();
            if (tnow - win_t0 >= 100000 && win_n) { // 100 ms windows: bursts show up here
                const float db = 10.f * log10f(win_acc / win_n / (32768.f * 32768.f) + 1e-15f);
                if (db > s_peak_dbfs) s_peak_dbfs = db;
                if (db < s_min_dbfs) s_min_dbfs = db;
                win_acc = 0;
                win_n = 0;
                win_t0 = tnow;
            }
        }
        if (!err && !lost && esp_timer_get_time() - last_data > 100000) {
            // The chip stopped filling the FIFO (left RX, lost the route...):
            // no loss flag will ever fire on an empty FIFO, so restart.
            ++s_stalls;
            ESP_LOGW(TAG, "no samples for 100 ms (level %u, stat %02x %02x): new session",
                     s_rd.last_level, s_dev.last_stat[0], s_dev.last_stat[1]);
            s_restart = true;
            continue;
        }
        if (err || lost) {
            if (lost) {
                ++s_losses;
                ESP_LOGW(TAG, "FIFO loss after %llu pairs (level %u, rx flags 0x%02x): new session",
                         (unsigned long long)sess_pairs, s_rd.last_level, s_rd.last_rx_flags);
            } else {
                ++s_errors;
                s_last_err = err;
                ESP_LOGW(TAG, "read error %s at opcode 0x%04x (stat %02x %02x): new session",
                         err_name(err), s_dev.failed_op, s_dev.last_stat[0], s_dev.last_stat[1]);
            }
            s_restart = true; // a gap of unknown length: start over (R2.15)
            continue;
        }

        const int64_t now = esp_timer_get_time();
        if (now - last_rate_update > 1000000) {
            if (pow_n) {
                const double p = pow_acc / pow_n;
                s_level_dbfs = (float)(10.0 * log10(p / (32768.0 * 32768.0) + 1e-15));
                s_level_valid = true;
                pow_acc = 0;
                pow_n = 0;
            }
            // Rate against the ESP32 crystal (the FIFO level adds +-0.5 ms
            // of jitter per point; the fit averages it out).
            const double t = (double)(now - sess_t0) * 1e-6;
            const double nn = (double)sess_pairs + s_rd.residual / 4.0;
            fit_t += t;
            fit_n += nn;
            fit_tt += t * t;
            fit_tn += t * nn;
            ++fit_k;
            const double den = fit_k * fit_tt - fit_t * fit_t;
            if (fit_k >= 4 && den > 0) {
                const double r = (fit_k * fit_tn - fit_t * fit_n) / den;
                if (r > NOMINAL_RATE * 0.9 && r < NOMINAL_RATE * 1.1) {
                    s_rate = r;
                }
            }
            last_rate_update = now;
            s_sess_pairs = sess_pairs;
        }
    }
}

// ------------------------------------------------------------- frontend

static esp_err_t fe_init(void)
{
    // Board power (W12): the GC1109 LNA/PA needs its LDO; the 2.4 GHz FE stays off.
#ifdef LR_PIN_FE_POWER
    gpio_reset_pin(LR_PIN_FE_POWER);
    gpio_set_direction(LR_PIN_FE_POWER, GPIO_MODE_OUTPUT);
    gpio_set_level(LR_PIN_FE_POWER, 1);
#endif
#ifdef LR_PIN_FE24_POWER
    gpio_reset_pin(LR_PIN_FE24_POWER);
    gpio_set_direction(LR_PIN_FE24_POWER, GPIO_MODE_OUTPUT);
    gpio_set_level(LR_PIN_FE24_POWER, 0);
#endif

    gpio_reset_pin(LR_PIN_NRESET);
    gpio_set_direction(LR_PIN_NRESET, GPIO_MODE_OUTPUT);
    gpio_set_level(LR_PIN_NRESET, 1);
    gpio_reset_pin(LR_PIN_BUSY);
    gpio_set_direction(LR_PIN_BUSY, GPIO_MODE_INPUT);

    spi_bus_config_t bus = {
        .mosi_io_num = LR_PIN_MOSI,
        .miso_io_num = LR_PIN_MISO,
        .sclk_io_num = LR_PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 1028,
    };
    esp_err_t e = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    if (e != ESP_OK) {
        return e;
    }
    spi_device_interface_config_t dev = {
        .clock_speed_hz = SPI_HZ,
        .mode = 0,
        .spics_io_num = LR_PIN_NSS,
        .queue_size = 1,
        .cs_ena_pretrans = 1,
    };
    e = spi_bus_add_device(SPI2_HOST, &dev, &s_spi);
    if (e != ESP_OK) {
        return e;
    }
#ifdef LR_SPI_DRIVE
    // Softer SPI edges: the 16 MHz SCK's harmonics land in band (26 x 16 MHz
    // = 416.02 MHz, 25 x = 400.02 MHz).
    gpio_set_drive_capability(LR_PIN_SCK, LR_SPI_DRIVE);
    gpio_set_drive_capability(LR_PIN_MOSI, LR_SPI_DRIVE);
    gpio_set_drive_capability(LR_PIN_NSS, LR_SPI_DRIVE);
    {
        gpio_drive_cap_t c = GPIO_DRIVE_CAP_DEFAULT;
        gpio_get_drive_capability(LR_PIN_SCK, &c);
        ESP_LOGI(TAG, "SPI drive capability %d", (int)c);
    }
#endif

    lr20xx_hal_t hal = {.ctx = NULL, .xfer = hal_xfer, .wait_busy = hal_wait_busy,
                        .set_reset = hal_reset, .delay_us = hal_delay};
    lr20xx_init(&s_dev, &hal);
    s_bus = xSemaphoreCreateMutex();
    s_ring = heap_caps_malloc(RING_PAIRS * 4, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_ring || !s_bus) {
        return ESP_ERR_NO_MEM;
    }

    node_settings_t cfg;
    settings_get(&cfg);
    s_gain_step = cfg.lr_gain_step <= 13 ? cfg.lr_gain_step : 12;

    // First session synchronously, so init reports a missing or unsupported chip.
    // A chip that answers but fails a set-up step gets a few more tries: the
    // front-end calibration (CalibFE) failed now and then at boot with a
    // strong transmitter beside the antenna (an RS41 on the bench at -5 dBFS,
    // chip errors 0x4000), and worked on the next attempt. Every attempt
    // starts from a chip reset.
    xSemaphoreTake(s_bus, portMAX_DELAY);
    int err = start_session(s_want_freq);
    for (int attempt = 0; attempt < 4 && err && err != LR20XX_ERR_VERSION && err != LR20XX_ERR_PATCHED; ++attempt) {
        vTaskDelay(pdMS_TO_TICKS(200));
        err = start_session(s_want_freq);
    }
    xSemaphoreGive(s_bus);
    if (err) {
        // A chip that answered but whose TCXO never started is not a missing chip.
        return err == LR20XX_ERR_VERSION || err == LR20XX_ERR_PATCHED ? ESP_ERR_NOT_SUPPORTED
             : err == LR20XX_ERR_XOSC                                ? ESP_ERR_INVALID_STATE
                                                                     : ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "LR2021 ROM %u.%u on %s: raw CS16 route up, ~%.0f S/s, gain step %u",
             s_dev.rom_major, s_dev.rom_minor, BOARD_NAME, NOMINAL_RATE, s_gain_step);
    // The probe session above has been overrunning while we log and create
    // tasks; let the reader start a fresh one.
    s_running = true;
    s_restart = true;
    // The statistics line's task: a stack from PSRAM where there is some
    // (it only reads counters and logs).
    xTaskCreatePinnedToCoreWithCaps(stats_task, "lr2021_stats", 4096, NULL, 2, NULL, 0,
                                    (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > 64 * 1024 ? MALLOC_CAP_SPIRAM
                                                                                            : MALLOC_CAP_INTERNAL) |
                                        MALLOC_CAP_8BIT);

    if (xTaskCreatePinnedToCore(reader_task, "lr2021_rd", 4096, NULL, configMAX_PRIORITIES - 2,
                                &s_task, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static esp_err_t fe_tune(uint32_t hz, bool big)
{
    (void)big;
    if (hz != s_want_freq) {
        s_want_freq = hz;
        s_restart = true; // CalibFE invalidates the extended FIFO: new session (R2.5)
        // Old-frequency samples are dropped by fe_read_iq once the reader
        // has started the new session (single writer of s_tail).
    }
    return ESP_OK;
}

static esp_err_t fe_set_gain(bool agc, int tenth_db)
{
    // rtl_tcp "auto" -> the node's configured step (0 = chip AGC; fixed 12-13
    // usually wins on weak signals, R2.11); manual -> nearest table step.
    node_settings_t cfg;
    settings_get(&cfg);
    s_auto_gain = agc;
    int step = agc ? (cfg.lr_gain_step <= 13 ? cfg.lr_gain_step : 12) : step_for_tenth_db(tenth_db);
    s_want_gain = step;
    return ESP_OK;
}

static esp_err_t fe_set_profile(const fe_profile_t *p)
{
    (void)p; // sonde profiles shape the resynthesizer; nothing to do for real IQ
    return ESP_OK;
}

static bool fe_read_rssi(float *dbm)
{
    *dbm = s_level_dbfs; // IQ power in dBFS (GetRssiInst during a raw session is unverified)
    return s_level_valid; // no placeholder values into the SNR floor tracker
}

static size_t fe_read_iq(int16_t *buf, size_t max_pairs, double *rate_hz)
{
    *rate_hz = s_rate;
    const uint32_t gen = __atomic_load_n(&s_gen, __ATOMIC_ACQUIRE);
    uint32_t tail = s_tail;
    if (gen != s_seen_gen) {
        // A new session started: skip what the previous one left in the ring.
        const uint32_t gh = s_gen_head;
        if ((int32_t)(gh - tail) > 0) {
            tail = gh;
        }
        s_seen_gen = gen;
    }
    const uint32_t head = __atomic_load_n(&s_head, __ATOMIC_ACQUIRE);
    size_t n = head - tail;
    if (n > max_pairs) {
        n = max_pairs;
    }
    for (size_t i = 0; i < n; ++i) {
        const uint32_t k = (tail + (uint32_t)i) & (RING_PAIRS - 1);
        buf[2 * i] = s_ring[2 * k];
        buf[2 * i + 1] = s_ring[2 * k + 1];
    }
    __atomic_store_n(&s_tail, tail + (uint32_t)n, __ATOMIC_RELEASE);
    return n;
}

void fe_lr2021_stats(uint32_t *sessions, uint32_t *losses, uint32_t *errors, uint32_t *drops,
                     uint16_t *peak_level, uint8_t *gain_step, int *last_err)
{
    *sessions = s_sessions;
    *losses = s_losses;
    *errors = s_errors;
    *drops = s_ring_drops;
    *peak_level = s_rd.peak_level;
    *gain_step = s_gain_step;
    *last_err = s_last_err;
}

const frontend_t fe_lr2021 = {
    .name = "lr2021",
    .description = "LR2021 raw CS16 I/Q (ROM 1.24 route)",
    .kind = FE_KIND_IQ,
    .gain_count = 13,
    .gain_ladder = s_ladder,
    .init = fe_init,
    .tune = fe_tune,
    .set_gain = fe_set_gain,
    .set_profile = fe_set_profile,
    .read_rssi = fe_read_rssi,
    .read_iq = fe_read_iq,
    .lo_offset_hz = LR_LO_OFFSET_HZ,
};

#else // !BOARD_HAS_LR20XX

static esp_err_t fe_init(void)
{
    ESP_LOGE(TAG, "%s has no LR20xx", BOARD_NAME);
    return ESP_ERR_NOT_SUPPORTED;
}
static esp_err_t fe_tune(uint32_t hz, bool big) { (void)hz; (void)big; return ESP_OK; }
static esp_err_t fe_set_gain(bool a, int t) { (void)a; (void)t; return ESP_OK; }
static esp_err_t fe_set_profile(const fe_profile_t *p) { (void)p; return ESP_OK; }
static bool fe_read_rssi(float *d) { *d = -127.f; return false; }
static size_t fe_read_iq(int16_t *b, size_t m, double *r) { (void)b; (void)m; *r = 250000.0; return 0; }
static const int s_ladder[1] = {0};
void fe_lr2021_stats(uint32_t *s, uint32_t *l, uint32_t *e, uint32_t *d, uint16_t *p, uint8_t *g, int *le)
{
    *s = *l = *e = *d = 0; *p = 0; *g = 0; *le = 0;
}

const frontend_t fe_lr2021 = {
    .name = "lr2021",
    .description = "LR2021 raw CS16 I/Q (not on this board)",
    .kind = FE_KIND_IQ,
    .gain_count = 1,
    .gain_ladder = s_ladder,
    .init = fe_init,
    .tune = fe_tune,
    .set_gain = fe_set_gain,
    .set_profile = fe_set_profile,
    .read_rssi = fe_read_rssi,
    .read_iq = fe_read_iq,
};

#endif
