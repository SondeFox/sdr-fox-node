// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Seeed SenseCAP MeshTracker X1: nRF52840 + Semtech LR2021, no display.
// Hardware facts from Meshtastic variants/nrf52840/seeed_mesh_tracker_X1
// (variant.h, variant.cpp, rfswitch.h); pin numbers are P0.n = n,
// P1.n = 32 + n.
#pragma once

#define BOARD_NAME "Seeed MeshTracker X1"
#define BOARD_SHORT "x1"

#define PIN(port, n) ((port) * 32 + (n))

// LR2021 on SPI (Meshtastic LR2021_*_PIN). IRQ is LR2021 DIO8 on P1.01
// (unused: the reader is timer-driven, as on the W12).
#define LR_PIN_SCK PIN(0, 11)
#define LR_PIN_MOSI PIN(1, 9)
#define LR_PIN_MISO PIN(1, 8)
#define LR_PIN_NSS PIN(0, 12)
#define LR_PIN_NRESET PIN(1, 10)
#define LR_PIN_BUSY PIN(0, 7)
#define LR_PIN_IRQ PIN(1, 1)
// LR2021_DIO3_TCXO_VOLTAGE 1.6; no DIO-driven RF switch on this board
// (rfswitch.h lists every DIO as not connected).
#define LR_TCXO_TUNE 0x00 // LR20XX_TCXO_1V6
#define LR_TCXO_START_US 1000 // measured: the TCXO needs 50-100 us

// Power (variant.cpp initVariant).
#define PIN_3V3_EN PIN(1, 7)     // high: sensor/radio rail
#define PIN_DRV_EN PIN(1, 5)     // low: haptic driver off
#define PIN_RTC_EN PIN(0, 9)     // low: RTC off
#define PIN_BAT_ADC_EN PIN(1, 6) // high: battery divider on
#define PIN_BUZZER PIN(0, 25)    // input, pull-down

// GPS module (variant.h "GPS", variant.cpp; the pin names match the
// Airoha AG3335 wiring of Seeed's T1000-E). NMEA at 115200 baud on Serial1.
#define PIN_GPS_EN PIN(1, 11)        // high: GPS main supply on
#define PIN_GPS_VRTC_EN PIN(1, 13)   // high: GPS backup (RTC) supply on; Meshtastic keeps it high
#define PIN_GPS_RESET PIN(0, 8)      // high: reset asserted (GPS_RESET_MODE HIGH)
#define PIN_GPS_SLEEP_INT PIN(0, 30) // high while awake
#define PIN_GPS_RTC_INT PIN(0, 29)   // low normally; a high pulse wakes it
#define PIN_GPS_RXD PIN(0, 14)       // nRF RX <- GPS TX (PIN_SERIAL1_RX)
#define PIN_GPS_TXD PIN(0, 13)       // nRF TX -> GPS RX (PIN_SERIAL1_TX)

// LEDs, active high.
#define PIN_LED_RED PIN(0, 3)
#define PIN_LED_GREEN PIN(0, 24)
#define PIN_LED_BLUE PIN(0, 28)

// User button, active high with pull-down (BUTTON_SENSE_TYPE 0x5).
#define PIN_BUTTON PIN(0, 6)

// Battery on P0.02 = AIN0 through a 1:2 divider; charger signals.
#define BAT_AIN 1              // SAADC PSELP value for AIN0
#define BAT_MULTIPLIER 2.0f
#define PIN_EXT_PWR PIN(0, 5)  // charger detect (high with USB power)
#define PIN_CHRG_STA PIN(1, 3) // low while charging
