// SPDX-License-Identifier: MIT OR Apache-2.0
#include "gps.h"

#include <string.h>

#include "board_x1.h"
#include "hw.h"
#include "log.h"
#include "nrf.h"

#define GPS_BUF 64u // ~5.6 ms of bytes at 115200 baud

static uint8_t s_buf[2][GPS_BUF];
static uint8_t s_rx_idx; // buffer the UARTE is filling
static volatile uint32_t s_rx_bytes, s_sentences, s_bad, s_uart_errors;
static char s_line[84];
static uint32_t s_line_n;
static bool s_line_ok;
static char s_last[84];
static bool s_on;
static uint32_t s_on_at;

static void uart_stop(void)
{
    NVIC_DisableIRQ(UART0_UARTE0_IRQn);
    NRF_UARTE0->INTENCLR = 0xFFFFFFFFu;
    NRF_UARTE0->SHORTS = 0;
    if (NRF_UARTE0->ENABLE) {
        // Stop the receiver before disabling (otherwise it keeps drawing).
        NRF_UARTE0->EVENTS_RXTO = 0;
        NRF_UARTE0->TASKS_STOPRX = 1;
        const uint32_t t0 = hw_us();
        while (!NRF_UARTE0->EVENTS_RXTO && hw_us() - t0 < 2000u) {
        }
        NRF_UARTE0->ENABLE = 0;
    }
    NRF_UARTE0->PSEL.RXD = 0xFFFFFFFFu;
    NRF_UARTE0->PSEL.TXD = 0xFFFFFFFFu;
    NRF_UARTE0->EVENTS_RXSTARTED = 0;
    NRF_UARTE0->EVENTS_ENDRX = 0;
    NRF_UARTE0->EVENTS_ERROR = 0;
    NRF_UARTE0->EVENTS_RXTO = 0;
    NRF_UARTE0->ERRORSRC = 0xFu;
    NVIC_ClearPendingIRQ(UART0_UARTE0_IRQn);
}

static void uart_start(void)
{
    gpio_in(PIN_GPS_RXD, GPIO_PIN_CNF_PULL_Disabled);
    NRF_UARTE0->PSEL.RXD = PIN_GPS_RXD; // P0.14: port bit 0, connect bit 0
    NRF_UARTE0->PSEL.TXD = 0xFFFFFFFFu; // receive only
    NRF_UARTE0->BAUDRATE = UARTE_BAUDRATE_BAUDRATE_Baud115200;
    NRF_UARTE0->CONFIG = 0; // 8N1, no flow control
    NRF_UARTE0->ENABLE = UARTE_ENABLE_ENABLE_Enabled;
    s_rx_idx = 0;
    NRF_UARTE0->RXD.PTR = (uint32_t)s_buf[0];
    NRF_UARTE0->RXD.MAXCNT = GPS_BUF;
    // Double buffering: ENDRX restarts at once into the buffer RXD.PTR was
    // pointed at after the previous RXSTARTED.
    NRF_UARTE0->SHORTS = UARTE_SHORTS_ENDRX_STARTRX_Msk;
    NRF_UARTE0->INTENSET = UARTE_INTENSET_RXSTARTED_Msk | UARTE_INTENSET_ENDRX_Msk | UARTE_INTENSET_ERROR_Msk;
    NVIC_SetPriority(UART0_UARTE0_IRQn, IRQ_PRIO_GPS);
    NVIC_ClearPendingIRQ(UART0_UARTE0_IRQn);
    NVIC_EnableIRQ(UART0_UARTE0_IRQn);
    NRF_UARTE0->TASKS_STARTRX = 1;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void line_end(void)
{
    if (s_line_n < 7) {
        return; // stray CR/LF
    }
    s_line[s_line_n] = 0;
    // $....*HH: XOR of everything between '$' and '*'.
    const char *star = s_line_n >= 4 ? &s_line[s_line_n - 3] : NULL;
    bool good = s_line_ok && star && *star == '*';
    if (good) {
        uint8_t x = 0;
        for (const char *p = s_line + 1; p < star; ++p) x ^= (uint8_t)*p;
        const int h = hexval(star[1]), l = hexval(star[2]);
        good = h >= 0 && l >= 0 && (uint8_t)(h * 16 + l) == x;
    }
    if (!good) {
        ++s_bad;
        return;
    }
    ++s_sentences;
    if (!memcmp(s_line + 3, "RMC", 3) || !memcmp(s_line + 3, "GGA", 3)) {
        memcpy(s_last, s_line, s_line_n + 1);
    }
}

static void feed(const uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) {
        const char c = (char)p[i];
        if (c == '$') {
            s_line[0] = '$';
            s_line_n = 1;
            s_line_ok = true;
        } else if (c == '\r' || c == '\n') {
            if (s_line_n) line_end();
            s_line_n = 0;
        } else if (s_line_n) {
            if (s_line_n >= sizeof(s_line) - 1) {
                ++s_bad;
                s_line_n = 0;
                continue;
            }
            // Printable ASCII only (it goes into JSON as it is).
            if (c < 0x20 || c > 0x7E || c == '"' || c == '\\') s_line_ok = false;
            s_line[s_line_n++] = c;
        }
    }
}

void UART0_UARTE0_IRQHandler(void)
{
    if (NRF_UARTE0->EVENTS_ERROR) {
        NRF_UARTE0->EVENTS_ERROR = 0;
        NRF_UARTE0->ERRORSRC = NRF_UARTE0->ERRORSRC; // write 1s to clear
        ++s_uart_errors;
    }
    // ENDRX before RXSTARTED: the finished buffer is the one that was being
    // filled; the restart (shortcut) then moves on to the other one.
    if (NRF_UARTE0->EVENTS_ENDRX) {
        NRF_UARTE0->EVENTS_ENDRX = 0;
        const uint32_t n = NRF_UARTE0->RXD.AMOUNT;
        s_rx_bytes += n;
        feed(s_buf[s_rx_idx], n > GPS_BUF ? GPS_BUF : n);
    }
    if (NRF_UARTE0->EVENTS_RXSTARTED) {
        NRF_UARTE0->EVENTS_RXSTARTED = 0;
        // RXD.PTR was latched for the transfer that just started; it fills
        // the buffer PTR held, and the next one gets the other buffer.
        s_rx_idx = (uint8_t)((NRF_UARTE0->RXD.PTR == (uint32_t)s_buf[1]) ? 1 : 0);
        NRF_UARTE0->RXD.PTR = (uint32_t)s_buf[s_rx_idx ^ 1u];
    }
}

// Off: the receiver stopped, then every signal low or disconnected before
// the supplies go, so no pin feeds the module through its protection diodes.
static void pins_off(void)
{
    uart_stop();
    gpio_off(PIN_GPS_RXD);
    gpio_off(PIN_GPS_TXD);
    gpio_out(PIN_GPS_SLEEP_INT, false);
    gpio_out(PIN_GPS_RTC_INT, false);
    gpio_out(PIN_GPS_RESET, false);
    gpio_out(PIN_GPS_EN, false);
    gpio_out(PIN_GPS_VRTC_EN, false);
}

void gps_init(void)
{
    pins_off();
    s_on = false;
}

void gps_set(bool on)
{
    if (on == s_on) {
        return;
    }
    if (!on) {
        pins_off();
        s_on = false;
        log_printf("gps: off (main and backup supplies off, signals low)");
        return;
    }
    // Meshtastic's states (variant.cpp initVariant + GPS.cpp): backup supply
    // on, reset released (it is active high), awake, then the main supply.
    s_rx_bytes = s_sentences = s_bad = s_uart_errors = 0;
    s_last[0] = 0;
    s_line_n = 0;
    gpio_out(PIN_GPS_VRTC_EN, true);
    gpio_out(PIN_GPS_RESET, false);
    gpio_out(PIN_GPS_EN, true);
    hw_delay_us(1000);
    gpio_out(PIN_GPS_SLEEP_INT, true);
    gpio_out(PIN_GPS_RTC_INT, false);
    gpio_out(PIN_GPS_TXD, true); // UART idle level towards its RX
    uart_start();
    s_on = true;
    s_on_at = hw_ms();
    log_printf("gps: on (main and backup supplies on, NMEA counted on P0.14)");
}

void gps_get_status(gps_status_t *st)
{
    memset(st, 0, sizeof(*st));
    st->on = s_on;
    if (!s_on) {
        return;
    }
    NVIC_DisableIRQ(UART0_UARTE0_IRQn);
    st->rx_bytes = s_rx_bytes;
    st->sentences = s_sentences;
    st->bad = s_bad;
    st->uart_errors = s_uart_errors;
    memcpy(st->last, s_last, sizeof(st->last));
    NVIC_EnableIRQ(UART0_UARTE0_IRQn);
    st->on_ms = hw_ms() - s_on_at;
}
