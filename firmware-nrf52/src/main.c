// SPDX-License-Identifier: Apache-2.0
//
// sdr-fox-node for the Seeed SenseCAP MeshTracker X1 (nRF52840 + LR2021):
// an rtl_tcp IQ source over a USB network cable (CDC-NCM, 192.168.7.1).
//
// Bare metal, one main loop plus interrupts (priorities in hw.h):
//   RTC2 (0)   software watchdog
//   TIMER1/SPIM3 (1)  LR2021 FIFO reader  -> raw frame ring
//   USBD/POWER (2)    TinyUSB
//   SWI0 (5)   CS16 -> cu8 conversion      -> 64 KB output ring
//   UARTE0 (6) GPS NMEA counter, only while the GPS setting is on
//   main loop  TinyUSB tasks, lwIP (DHCP, mDNS, rtl_tcp, HTTP), sessions,
//              LEDs/button/battery; sleeps (WFI) until the next interrupt.
#include <stdio.h>
#include <string.h>

#include "app.h"
#include "fox/iqpass.h"
#include "board_x1.h"
#include "gps.h"
#include "hw.h"
#include "indicators.h"
#include "iqengine.h"
#include "log.h"
#include "radio.h"
#include "rtltcp_srv.h"
#include "store.h"
#include "usbnet.h"
#include "web.h"

static char s_instance[32];
static uint8_t s_restart_magic;
static bool s_restart_pending;
static uint32_t s_restart_at;
static bool s_off_pending;
static uint32_t s_off_at;
static app_stats_t s_stats;

const char *app_instance_name(void) { return s_instance; }

void app_get_stats(app_stats_t *st)
{
    *st = s_stats;
    st->uptime_s = hw_ms() / 1000u;
}

void app_request_restart(uint8_t boot_magic, uint32_t delay_ms)
{
    s_restart_magic = boot_magic;
    s_restart_at = hw_ms() + delay_ms;
    s_restart_pending = true;
}

void app_request_power_off(uint32_t delay_ms)
{
    s_off_at = hw_ms() + delay_ms;
    s_off_pending = true;
}

static void board_power(void)
{
    gpio_out(PIN_3V3_EN, true);
    gps_init(); // fully off until the settings say otherwise
    gpio_out(PIN_DRV_EN, false);
    gpio_out(PIN_RTC_EN, false);
    gpio_in(PIN_BUZZER, GPIO_PIN_CNF_PULL_Pulldown);
}

// Everything off, signals before supplies, then System OFF until the button.
static void __attribute__((noreturn)) board_power_off(void)
{
    radio_power_off();
    usbnet_detach();
    gps_init(); // receiver stopped, its pins low or disconnected, both supplies off
    gpio_out(PIN_LED_RED, false);
    gpio_out(PIN_LED_GREEN, false);
    gpio_out(PIN_LED_BLUE, false);
    gpio_out(PIN_BAT_ADC_EN, false); // the divider would drain the battery
    gpio_off(PIN_CHRG_STA);          // its pull-up would draw current while charging
    gpio_off(PIN_EXT_PWR);
    gpio_out(PIN_3V3_EN, false);     // radio rail
    // A button still held (or bouncing) would wake the chip at once.
    uint32_t t0 = hw_ms();
    while (hw_ms() - t0 < 50) {
        hw_watchdog_feed();
        if (gpio_get(PIN_BUTTON)) {
            t0 = hw_ms();
        }
    }
    hw_power_off(PIN_BUTTON);
}

static void stats_line(void)
{
    radio_status_t r;
    iqengine_status_t e;
    usbnet_status_t u;
    char d64[21];
    radio_get_status(&r);
    iqengine_get_status(&e);
    usbnet_get_status(&u);
    log_printf("stats: rate %.1f S/s, sessions %lu, losses %lu, errors %lu, stalls %lu, frame drops %lu, peak FIFO "
               "%u B, level %.1f dBFS, step %u, %.3f MHz",
               r.rate, (unsigned long)r.sessions, (unsigned long)r.losses, (unsigned long)r.errors,
               (unsigned long)r.stalls, (unsigned long)r.frame_drops, r.peak_fifo, (double)r.level_dbfs,
               r.gain_step, r.freq_hz / 1e6);
    log_printf("stats: cpu %.0f%% (reader %.1f%%, convert %.1f%%, usb irq %.1f%%, waiting on usb %.0f%%), %.2f "
               "Mbit/s, dropped %s B, usb tx drops %lu, tx wait %lu ms, tcp_write fails %lu",
               (double)(s_stats.cpu_total * 100.f), (double)(r.reader_load * 100.f),
               (double)(r.convert_load * 100.f), (double)(s_stats.cpu_usb * 100.f),
               (double)(s_stats.cpu_tx_wait * 100.f), (double)s_stats.mbit_s,
               u64s(e.dropped_bytes, d64), (unsigned long)u.tx_drops, (unsigned long)(u.tx_wait_us / 1000u),
               (unsigned long)rtltcp_srv_write_failures());
}

int main(void)
{
    hw_init();
    board_power();
    hw_delay_us(10000); // radio rail

    uint8_t mac[6];
    hw_mac(mac);
    snprintf(s_instance, sizeof(s_instance), "SDR-FOX node %02X%02X", mac[4], mac[5]);
    const hw_boot_info_t *bi = hw_boot_info();
    log_printf("sdr-fox-node %s on %s (%s), last reset: %s, crashes %u", FW_VERSION, BOARD_NAME, s_instance,
               hw_reset_reason(), bi->crashes);
    if (bi->fault_valid) {
        log_printf("previous run faulted: kind %lu at pc 0x%08lx lr 0x%08lx cfsr 0x%08lx",
                   (unsigned long)bi->fault_kind, (unsigned long)bi->fault_pc, (unsigned long)bi->fault_lr,
                   (unsigned long)bi->fault_cfsr);
    }

    {
        // One-off: cost of the pass-through converter on this core.
        static int16_t bin[2 * 1024];
        static uint8_t bout[2 * 1024];
        for (int i = 0; i < 2048; ++i) bin[i] = (int16_t)((i * 37) % 200 - 100);
        fox_iqpass_t bp;
        fox_iqpass_init(&bp, 0.25f, 1e-3f);
        fox_iqpass_set_auto(&bp, 12.f, 25000.f, 1.f / 256.f, 8.f);
        __disable_irq();
        const uint32_t c0 = hw_cycles();
        for (int r = 0; r < 4; ++r) fox_iqpass_cs16(&bp, bin, 1024, bout);
        const uint32_t c1 = hw_cycles();
        __enable_irq();
        log_printf("bench: fox_iqpass %lu cycles per pair", (unsigned long)((c1 - c0) / 4096u));
    }
    store_init();
    node_settings_t cfg;
    store_get(&cfg);
    x1_settings_t xcfg;
    store_get_x1(&xcfg);
    gps_set(xcfg.gps);
    indicators_init();
    radio_init();
    radio_use_testgen(cfg.frontend == FRONTEND_TESTGEN_IQ);
    iqengine_init(&cfg);
    usbnet_init(s_instance);
    rtltcp_srv_init();
    web_init();

    uint32_t last_s = hw_ms(), last_ind = 0, last_stats = hw_ms();
    uint32_t sleep_us = 0, win_us0 = hw_us();
    uint64_t sent_prev = 0;
    uint32_t tx_wait_prev = 0;
    bool healthy = false;
    for (;;) {
        hw_watchdog_feed();
        usbnet_poll();
        rtltcp_srv_poll();
        iqengine_poll(); // first session, retunes, gain
        radio_poll();
        log_poll();
        const uint32_t now = hw_ms();
        if (now - last_ind >= 10) {
            last_ind = now;
            radio_status_t r;
            usbnet_status_t u;
            radio_get_status(&r);
            usbnet_get_status(&u);
            const bool client = rtltcp_srv_client(NULL, 0, NULL);
            indicators_poll(u.mounted, u.suspended, client, r.chip_ok, r.losses);
        }
        if (usbnet_bootloader_requested() && !s_restart_pending) {
            log_printf("console: 1200-baud touch, restart into serial DFU");
            app_request_restart(BOOT_MAGIC_SERIAL, 50);
        }
        if (s_off_pending && !s_restart_pending && (int32_t)(now - s_off_at) >= 0) {
            board_power_off();
        }
        if (s_restart_pending && (int32_t)(now - s_restart_at) >= 0) {
            radio_stop();
            usbnet_detach();
            hw_restart(s_restart_magic);
        }
        if (now - last_s >= 1000) {
            const uint32_t us = hw_us();
            const uint32_t span = us - win_us0;
            // Everything that is not WFI sleep is busy (interrupts included:
            // the loop timestamps its wake-up before they run).
            const float cpu = span ? 1.f - (float)sleep_us / (float)span : 0.f;
            s_stats.cpu_total = cpu < 0.f ? 0.f : cpu;
            s_stats.cpu_usb = span ? (float)usbnet_take_isr_cycles() / ((float)span * 64.f) : 0.f;
            usbnet_status_t us_now;
            usbnet_get_status(&us_now);
            s_stats.cpu_tx_wait = span ? (float)(us_now.tx_wait_us - tx_wait_prev) / (float)span : 0.f;
            tx_wait_prev = us_now.tx_wait_us;
            uint64_t sent = 0;
            if (rtltcp_srv_client(NULL, 0, &sent)) {
                s_stats.mbit_s = sent >= sent_prev ? (float)(sent - sent_prev) * 8e-6f * 1000.f / (float)(now - last_s) : 0.f;
            } else {
                s_stats.mbit_s = 0.f;
            }
            sent_prev = sent;
            sleep_us = 0;
            win_us0 = us;
            last_s = now;
            if (!healthy && now > 30000) {
                healthy = true;
                hw_mark_healthy(); // ran 30 s: a later fault counts from zero again
            }
        }
        if (now - last_stats >= 10000) {
            last_stats = now;
            stats_line();
        }
        // Sleep until the next interrupt: the reader timer (600 us), the
        // 1 ms tick or USB wake the loop again.
        // With interrupts masked, WFI still wakes on a pending interrupt, and
        // the wake-up time is taken before the interrupt runs: sleep_us is
        // exact.
        __disable_irq();
        // nRF52840 anomaly 87: a pending FPU exception interrupt wakes WFI at
        // once; clear the flags first (Nordic's sequence).
        __set_FPSCR(__get_FPSCR() & ~0x0000009Fu);
        (void)__get_FPSCR();
        NVIC_ClearPendingIRQ(FPU_IRQn);
        NRF_TIMER2->TASKS_CAPTURE[1] = 1;
        const uint32_t t0 = NRF_TIMER2->CC[1];
        __WFI();
        NRF_TIMER2->TASKS_CAPTURE[1] = 1;
        sleep_us += NRF_TIMER2->CC[1] - t0;
        __enable_irq();
    }
}
