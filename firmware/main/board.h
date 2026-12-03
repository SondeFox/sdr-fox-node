// SPDX-License-Identifier: MIT OR Apache-2.0
// Board pin maps. PlatformIO envs pick one with -DFOXNODE_BOARD=<NAME> (CMake)
// and -DFOXNODE_BOARD_<NAME>; idf.py builds pick one in menuconfig.
#pragma once

#include "sdkconfig.h"

#if !defined(FOXNODE_BOARD_LILYGO_T3) && !defined(FOXNODE_BOARD_TBEAM) && \
    !defined(FOXNODE_BOARD_HELTEC_V2) && !defined(FOXNODE_BOARD_MESHNOLOGY_W12) && \
    !defined(FOXNODE_BOARD_MESHNOLOGY_W16) && !defined(FOXNODE_BOARD_CUSTOM)
#if defined(CONFIG_FOXNODE_BOARD_HELTEC_V2)
#define FOXNODE_BOARD_HELTEC_V2
#elif defined(CONFIG_FOXNODE_BOARD_TBEAM)
#define FOXNODE_BOARD_TBEAM
#elif defined(CONFIG_FOXNODE_BOARD_MESHNOLOGY_W12)
#define FOXNODE_BOARD_MESHNOLOGY_W12
#elif defined(CONFIG_FOXNODE_BOARD_MESHNOLOGY_W16)
#define FOXNODE_BOARD_MESHNOLOGY_W16
#elif defined(CONFIG_FOXNODE_BOARD_CUSTOM)
#define FOXNODE_BOARD_CUSTOM
#else
#define FOXNODE_BOARD_LILYGO_T3
#endif
#endif

// Defaults: no SX127x, no LR20xx.
#define PIN_SCK -1
#define PIN_MISO -1
#define PIN_MOSI -1
#define PIN_CS -1
#define PIN_RST -1
#define PIN_DIO2 -1
#define BOARD_HAS_SX127X 0
#define BOARD_HAS_LR20XX 0
// On-device UI (docs/UI.md): OLED, user button, battery sense. 0/-1 = absent.
#define BOARD_HAS_OLED 0
#define BOARD_HAS_BUTTON 0
#define BOARD_HAS_BATTERY 0
#define BOARD_HAS_GNSS 0   // a GNSS receiver or a header for one (gnss.h)
#define OLED_SDA -1
#define OLED_SCL -1
#define OLED_VEXT -1    // panel supply switch
#define OLED_VEXT_ON 0  // level that turns it on
#define OLED_FLIP 0     // 1: A0/C0 instead of the A1/C8 default orientation
#define BUTTON_PIN -1   // active low
#define BAT_ADC_CHANNEL -1 // ADC1 channel
#define BAT_EN_PIN -1   // divider enable
#define BAT_EN_ON 1
#define BAT_MULT_X1000 0   // divider ratio x 1000
#define BOARD_HAS_PMU 0    // AXP2101/AXP192 on the OLED's I2C bus (pmu.c)

#if defined(FOXNODE_BOARD_HELTEC_V2)
#define BOARD_NAME "Heltec WiFi LoRa 32 V2"
#undef PIN_SCK
#undef PIN_MISO
#undef PIN_MOSI
#undef PIN_CS
#undef PIN_RST
#undef PIN_DIO2
#undef BOARD_HAS_SX127X
#define PIN_SCK 5
#define PIN_MISO 19
#define PIN_MOSI 27
#define PIN_CS 18
#define PIN_RST 14
#define PIN_DIO2 34
#define BOARD_HAS_SX127X 1

#elif defined(FOXNODE_BOARD_CUSTOM)
#define BOARD_NAME "custom"
#undef PIN_SCK
#undef PIN_MISO
#undef PIN_MOSI
#undef PIN_CS
#undef PIN_RST
#undef PIN_DIO2
#undef BOARD_HAS_SX127X
#define PIN_SCK CONFIG_FOXNODE_PIN_SCK
#define PIN_MISO CONFIG_FOXNODE_PIN_MISO
#define PIN_MOSI CONFIG_FOXNODE_PIN_MOSI
#define PIN_CS CONFIG_FOXNODE_PIN_CS
#define PIN_RST CONFIG_FOXNODE_PIN_RST
#define PIN_DIO2 CONFIG_FOXNODE_PIN_DIO2
#define BOARD_HAS_SX127X 1

#elif defined(FOXNODE_BOARD_MESHNOLOGY_W12)
// Meshnology W12 ("WiFi LoRa 32 V5"): ESP32-S3R8, 16 MB flash, LR2021,
// GC1109 PA/LNA on the sub-GHz path. Pins from the Meshtastic variant
// (schematic W12-MB-V0.2): hardware facts only.
#define BOARD_NAME "Meshnology W12"
#undef BOARD_HAS_LR20XX
#define BOARD_HAS_LR20XX 1
#define LR_PIN_SCK 9
#define LR_PIN_MOSI 10
#define LR_PIN_MISO 11
#define LR_PIN_NSS 8
#define LR_PIN_NRESET 12
#define LR_PIN_BUSY 13
#define LR_PIN_IRQ 14        // LR2021 DIO8
#define LR_IRQ_DIO 8
// GC1109 supply LDO enable (active high); without it RX only leaks through.
#define LR_PIN_FE_POWER 4
// 2.4 GHz front-end supply, held low (unused).
#define LR_PIN_FE24_POWER 3
// LR2021 DIOs driving the GC1109 (CTX, CPS, CSD) and the 2.4 GHz FE (DIO5/6).
// Sub-GHz receive: CSD=1 (enabled), CTX=0 (RX), CPS=0; 2.4 GHz FE off.
#define LR_RXSWITCH_DIO_HIGH {11}
#define LR_RXSWITCH_DIO_LOW {5, 6, 9, 10}
#define LR_HAS_TCXO 0        // plain crystal on XTA/XTB
// On-device UI. 0.96" SSD1315 (SSD1306-compatible, bicolour: rows 0-15
// yellow) on I2C. Its supply (VEXT: P-FET into a TLV75733 LDO) is GPIO45,
// active low; GPIO45 is also a strapping pin, so it is driven only after
// boot. The panel module's CS (GPIO21), RST (GPIO47) and D/C-SA0 (GPIO6) are
// never driven, as Meshtastic does: the full init table replaces a reset.
// BOOT doubles as the user button (10k pull-up, switch to GND, no RC).
// Battery: GPIO1 = ADC1_CH0 behind 390k/100k (x4.9), divider on with GPIO2
// high. Sources: Meshtastic meshnology-w12 variant, schematic W12-MB-V0.2.
#undef BOARD_HAS_OLED
#undef BOARD_HAS_BUTTON
#undef BOARD_HAS_BATTERY
#undef OLED_SDA
#undef OLED_SCL
#undef OLED_VEXT
#undef BUTTON_PIN
#undef BAT_ADC_CHANNEL
#undef BAT_EN_PIN
#undef BAT_MULT_X1000
#define BOARD_HAS_OLED 1
#define BOARD_HAS_BUTTON 1
#define BOARD_HAS_BATTERY 1
#define OLED_SDA 17
#define OLED_SCL 18
#define OLED_VEXT 45
#define BUTTON_PIN 0
#define BAT_ADC_CHANNEL 0
#define BAT_EN_PIN 2
#define BAT_MULT_X1000 4900
// GNSS: a header for a Quectel L76K module (not fitted on every board).
// NMEA at the module's 9600 baud default into GPIO39; GPIO38 to the module;
// supply switch on GPIO48, active low; WAKE on GPIO40 (high keeps it awake);
// reset on GPIO42 (low for over 100 ms). PPS (GPIO41) is not used. Source:
// the Meshtastic meshnology-w12 variant (hardware facts only).
#undef BOARD_HAS_GNSS
#define BOARD_HAS_GNSS 1
#define GNSS_PIN_RX 39
#define GNSS_PIN_TX 38
#define GNSS_PIN_EN 48
#define GNSS_EN_ACTIVE 0
#define GNSS_PIN_WAKE 40
#define GNSS_PIN_RESET 42
#define GNSS_RESET_ACTIVE 0
#define GNSS_BAUD 9600

#elif defined(FOXNODE_BOARD_MESHNOLOGY_W16)
// Meshnology W16: LR2021 module (schematic W16-LR2021-MOD-V0.1) on the W11
// ESP32-S3R8 mini module (16 MB flash, 8 MB PSRAM), over the DF40 board-to-
// board connector. Pins from the vendor's Arduino demos, confirmed on hardware
// by driving each LR2021 DIO as a GPIO: DIO7 -> GPIO42, DIO8 -> GPIO40, DIO9 ->
// GPIO41; DIO5/6/10/11 are not bonded out. No RF switch, PA or LNA: each band
// is matched straight to its own IPEX connector. The 32 MHz reference is a
// TCXO powered from the chip's VTCXO pin (the vendor demos use 1.8 V); with it
// unpowered the chip reports HF_XOSC_START_ERR. No screen. BOOT is GPIO0.
#define BOARD_NAME "Meshnology W16"
#undef BOARD_HAS_LR20XX
#define BOARD_HAS_LR20XX 1
#define LR_PIN_SCK 12
#define LR_PIN_MOSI 10
#define LR_PIN_MISO 11
#define LR_PIN_NSS 47
#define LR_PIN_NRESET 39
#define LR_PIN_BUSY 21
#define LR_PIN_IRQ 42        // LR2021 DIO7
#define LR_IRQ_DIO 7
#define LR_HAS_TCXO 1
#define LR_TCXO_TUNE 0x02    // LR20XX_TCXO_1V8
#define LR_TCXO_START_US 1000
// Weak SCK/MOSI/NSS drivers: the SPI clock's harmonics (400.02, 416.02,
// 928.05 MHz) drop by 5-13 dB with no lost samples (docs/VALIDATION.md).
#define LR_SPI_DRIVE GPIO_DRIVE_CAP_0

#else
// UI pins for later (not enabled): Heltec V2 OLED SDA 4 / SCL 15, RST 16
// (pulse needed), VEXT GPIO21 active low, button GPIO0, battery on ADC2
// (unusable with Wi-Fi). T-Beam OLED 21/22, button GPIO38, AXP192 PMU.
// LilyGO T3 v1.6.x and T-Beam v1.x share the LoRa wiring (Meshtastic variants
// tlora_v2_1_16 / tbeam).
#if defined(FOXNODE_BOARD_TBEAM)
#define BOARD_NAME "LilyGO T-Beam"
// T-Beam v1.x on-device UI: SSD1306 on I2C 21/22, shared with the PMU at
// 0x34 (AXP2101 on v1.2, AXP192 on v1.0/v1.1), which switches the radio
// (ALDO2 / LDO2) and GPS (ALDO3 / LDO3) rails and measures the battery. The
// middle button is IO38 (external pull-up: GPIO34-39 have no internal pulls).
// Sources: Meshtastic tbeam variant and its AXP2101/AXP192 power setup;
// verified on a v1.2 board (AXP2101, u-blox GPS, 433 MHz SX127x).
#undef BOARD_HAS_OLED
#undef BOARD_HAS_BUTTON
#undef BOARD_HAS_BATTERY
#undef BOARD_HAS_PMU
#undef OLED_SDA
#undef OLED_SCL
#undef BUTTON_PIN
#define BOARD_HAS_OLED 1
#define BOARD_HAS_BUTTON 1
#define BOARD_HAS_BATTERY 1
#define BOARD_HAS_PMU 1
#define OLED_SDA 21
#define OLED_SCL 22
#define BUTTON_PIN 38
#else
#define BOARD_NAME "LilyGO T3 v1.6"
// T3 v1.6.x on-device UI: 0.96" SSD1306 on I2C 21/22, powered from 3V3 (no
// VEXT, no reset line); BOOT (GPIO0, 10k pull-up, auto-program transistor)
// is the user button; battery on GPIO35 = ADC1_CH7 behind 100k/100k (x2),
// no divider switch. Sources: Meshtastic tlora_v2_1_16 variant, LilyGO T3
// v1.6.1 pinout.
#undef BOARD_HAS_OLED
#undef BOARD_HAS_BUTTON
#undef BOARD_HAS_BATTERY
#undef OLED_SDA
#undef OLED_SCL
#undef BUTTON_PIN
#undef BAT_ADC_CHANNEL
#undef BAT_MULT_X1000
#define BOARD_HAS_OLED 1
#define BOARD_HAS_BUTTON 1
#define BOARD_HAS_BATTERY 1
#define OLED_SDA 21
#define OLED_SCL 22
#define BUTTON_PIN 0
#define BAT_ADC_CHANNEL 7
#define BAT_MULT_X1000 2000
#endif
#undef PIN_SCK
#undef PIN_MISO
#undef PIN_MOSI
#undef PIN_CS
#undef PIN_RST
#undef PIN_DIO2
#undef BOARD_HAS_SX127X
#define PIN_SCK 5
#define PIN_MISO 19
#define PIN_MOSI 27
#define PIN_CS 18
#define PIN_RST 23
#define PIN_DIO2 32
#define BOARD_HAS_SX127X 1
#endif

// Front end used when settings have never been saved.
#if BOARD_HAS_LR20XX
#define BOARD_DEFAULT_FRONTEND 3 // FRONTEND_LR2021
#else
#define BOARD_DEFAULT_FRONTEND 0 // FRONTEND_SX127X
#endif
