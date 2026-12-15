// SPDX-License-Identifier: Apache-2.0
//
// nRF52840 basics for the X1 build: clocks, time, GPIO, the software
// watchdog, fault capture and restarts (normal or into the bootloader).
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef HOST_TEST
#include "host_nrf.h" // host_test/: the few register-free stand-ins the portable modules use
#else
#include "nrf.h"
#endif

// Large CPU-only buffers go to RAM0-6 (ld/x1_app.ld), not zeroed at start.
#ifdef HOST_TEST
#define RAM_LO_SECTION
#else
#define RAM_LO_SECTION __attribute__((section(".ram_lo")))
#endif

// Interrupt priorities (0 = highest). Nothing runs at 0 except the
// watchdog, so a stuck reader or USB interrupt still gets caught.
#define IRQ_PRIO_WATCHDOG 0
#define IRQ_PRIO_READER 1  // TIMER1 wake + SPIM3 end: the LR2021 FIFO lasts ~1 ms
#define IRQ_PRIO_USB 2     // USBD + POWER (TinyUSB defers work to tud_task)
#define IRQ_PRIO_CONVERT 5 // SWI0: CS16 -> cu8 conversion
#define IRQ_PRIO_GPS 6     // UARTE0: GPS NMEA counter (only while the GPS is on)
#define IRQ_PRIO_TICK 7    // RTC1 ~1 kHz wake-up tick for the main loop

// Adafruit nRF52 bootloader: GPREGRET values it acts on at reset.
#define BOOT_MAGIC_UF2 0x57    // UF2 drive (and serial DFU)
#define BOOT_MAGIC_SERIAL 0x4E // serial DFU only (adafruit-nrfutil)

void hw_init(void);
uint32_t hw_ms(void);       // milliseconds since boot (RTC2: runs while the CPU sleeps)
uint32_t hw_us(void);       // free-running microseconds (TIMER2), wraps every 71 min
void hw_delay_us(uint32_t us);

// GPIO helpers (pin = port * 32 + n).
void gpio_out(uint32_t pin, bool level);
void gpio_set(uint32_t pin, bool level);
void gpio_in(uint32_t pin, uint32_t pull); // GPIO_PIN_CNF_PULL_*
void gpio_off(uint32_t pin);               // reset state: input buffer disconnected, no pull
bool gpio_get(uint32_t pin);
#ifndef HOST_TEST
static inline NRF_GPIO_Type *gpio_port(uint32_t pin) { return pin >= 32 ? NRF_P1 : NRF_P0; }
#endif

// Software watchdog: the main loop calls hw_watchdog_feed(); if it stops for
// WATCHDOG_MS the RTC2 interrupt (priority 0) records a fault and restarts.
// The hardware WDT is not used: it keeps running through a soft reset into
// the bootloader, which might not feed it during a firmware update.
#define WATCHDOG_MS 4000
void hw_watchdog_feed(void);

// Restart. Detaches USB first (the caller's job when it matters) and lets
// the bootloader run normally, or enter its UF2/serial update mode.
void hw_restart(uint8_t boot_magic) __attribute__((noreturn));

// System OFF (a few uA; RAM is lost). `wake_pin` going high (an active-high
// button with pull-down) resets the chip, which then boots normally. The
// pin must be low by now: the wake-up is level-sensed, so a pin still high
// would start the chip again at once.
void hw_power_off(uint32_t wake_pin) __attribute__((noreturn));

// Why this boot happened, from RESETREAS and the fault record.
typedef struct {
    uint32_t resetreas;   // NRF_POWER->RESETREAS at boot (then cleared)
    uint8_t crashes;      // consecutive fault restarts (GPREGRET2)
    bool fault_valid;     // the previous run recorded a fault
    uint32_t fault_kind;  // 1 HardFault, 2 MemManage, 3 BusFault, 4 UsageFault, 5 watchdog
    uint32_t fault_pc, fault_lr, fault_cfsr;
} hw_boot_info_t;
const hw_boot_info_t *hw_boot_info(void);
const char *hw_reset_reason(void);
// Clears the consecutive-crash count once the firmware has run a while.
void hw_mark_healthy(void);

// 64-bit device ID from FICR, and a locally administered MAC derived from it.
uint64_t hw_device_id(void);
void hw_mac(uint8_t mac[6]);

// DWT cycle counter (64 MHz), enabled by hw_init.
#ifndef HOST_TEST
static inline uint32_t hw_cycles(void) { return DWT->CYCCNT; }
#else
uint32_t hw_cycles(void);
#endif
