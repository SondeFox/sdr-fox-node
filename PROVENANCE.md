# Provenance

Where non-obvious facts in this repository come from. No code was copied from
any project listed here unless stated; facts (opcodes, register addresses,
byte layouts, pin numbers, measured limits) were re-implemented.

## rtl_tcp

- Wire protocol (12-byte `RTL0` greeting, 5-byte big-endian commands, cu8 IQ):
  documented protocol facts, as also used by SondeFox's client
  (`RtlTcpProtocol.kt`). No GPL `rtl_tcp` source was used.

## SX127x front end (`firmware/main/sx127x.c`)

- Register map and continuous-mode behaviour: Semtech SX1276/77/78/79 datasheet;
  SX1272/73 differences (RegVersion 0x22, RegBitRateFrac at 0x70, RegOpMode
  bit 3, 860–1020 MHz): Semtech SX1272/73 datasheet. RegVersion 0x11/0x13
  accepted as SX1276-family variants, as RadioLib does.
- T-Beam PMU (`firmware/main/pmu.c`): register addresses and bit meanings
  from the X-Powers AXP2101 and AXP192 datasheets; which rail feeds what
  (AXP2101 ALDO2 radio, ALDO3 GPS; AXP192 LDO2 radio, LDO3 GPS, DCDC1 OLED,
  DCDC3 ESP32) from Meshtastic's T-Beam power setup, hardware facts only. Own
  code; no XPowersLib code copied. The charger, TS-pin, status and ADC
  registers were cross-checked (2026-11-07) between the AXP2101 datasheet
  (V1.4, as mirrored in the XPowersLib repository), the XPowersLib source
  (commit d6997586) and what Meshtastic (src/Power.cpp) and LilyGO
  (LilyGo-LoRa-Series examples/Factory/LoRaBoards.cpp) program on the T-Beam:
  4.2 V (0x64 = 3), 500 mA (0x62 = 11), TS out of the charge path
  (0x50 = (v & 0xF0) | 0x10, 0x30 bit 1 clear), battery detection (0x68
  bit 0); AXP192 0x33 = 4.2 V / 450 mA with bit 4 kept. The chip-ID register
  (0x03: 0x4A on the AXP2101, 0x03 on the AXP192) is in neither datasheet: it
  comes from XPowersLib, and 0x4A is confirmed by this board's own read; the
  AXP192 value is unverified.
- Board pins (LilyGO T3 v1.6.x, T-Beam, Heltec V2): Meshtastic variant files
  (`variants/tlora_v2_1_16`, `tbeam`, `heltec_v2.1`), hardware facts only.

## LR20xx command layer (`firmware/main/lr20xx.c`)

- Documented commands, SPI framing (two-frame reads, single-frame FIFO read,
  status word): Semtech LR2021/LR2022/LR2012 datasheet (Rev. 2.1; FIFO region
  registers per Rev. 2.2 §5.3.3 as cited by SoapyLR20xx).
- Framing and encodings cross-checked against RadioLib's LR2021 module
  (MIT, Jan Gromeš et al.), which runs on hardware in Meshtastic.

## LR2021 raw I/Q capture route (undocumented)

- Discovered and documented by **lr2021-sdr** (SAMS0N1TE,
  <https://github.com/SAMS0N1TE/lr2021-sdr>), MIT since commit 8bf0629
  (2026-10-27; GPL-3.0 before that commit: only its MIT-era documentation was
  used here, no source). Credits commands
  0x0290–0x0293 to Alex Beal's lr2021-re (MIT).
- Independently reproduced and documented with numbered findings by
  **SoapyLR20xx** (RadioFoundry, <https://github.com/RadioFoundry/SoapyLR20xx>,
  MIT), on a Meshnology W12 (ESP32-S3), ROM 1.24.
- Facts used here, with the finding numbers from SoapyLR20xx `docs/iq.md`:
  ROM 1.24 gate (R1.1); patch marker 0x800FF8/0x600DB002 (R1.2, R1.5); LoRa
  set-up and BW→rate rule (R2.1, R2.2, R2.8); route payload
  `FF 00 00 00 00 0A 00 00 00 00 01` (R2.2, R2.4); extended RX FIFO
  0xF30028=0x804400, 0xF30030=0x3E8 (R2.2, R2.22); CalibFE before the remap
  (R2.5); flag clears and SetRx continuous (R2.2); gain after SetRx and the per-step gain values in dB (R2.25);
  FIFO level/read/flags framing, frame length a multiple of 4, opcode inside
  the data frame, loss rules (R2.12–R2.15, R2.30–R2.32); 16 MHz carries
  250 kS/s CS16 on the W12 (R2.29, R2.34); reader cost model (R2.34).
- Meshnology W12 wiring: SoapyLR20xx `firmware/sdkconfig.defaults.w12` and the
  Meshtastic `meshnology-w12` variant (pins, GC1109 supply on GPIO4, RF-switch
  DIO truth table). Hardware facts only.
- Meshnology W16 wiring: the vendor's W16 Arduino demos (SPI, NRESET, BUSY,
  DIO7 IRQ pins, 1.8 V TCXO), schematic W16-LR2021-MOD-V0.1 (TCXO on VTCXO, no
  RF switch or front end), and DIO-to-GPIO and TCXO measurements on a W16.
  Hardware facts only.

## USB network device (`firmware/main/net_usb.c`)

- TinyUSB NET ↔ lwIP `ethernetif` glue and the DHCP-server netif pattern
  follow ESP-IDF's `examples/network/sta2eth/main/usb_ncm_iface.c`
  (Unlicense/CC0).
- Uses `espressif/esp_tinyusb` (Apache-2.0), `espressif/tinyusb` (MIT) and
  `espressif/mdns` (Apache-2.0) via the component manager, not vendored;
  versions bounded in `firmware/main/idf_component.yml` to the ones tested.
- ESP32-S3 PHY selection bits (`RTC_CNTL_USB_CONF`) per ESP-IDF's
  `usb_serial_jtag_ll.h` / `usb_wrap_ll.h`.
- Apple host behaviour: TinyUSB issue #3505 and PR #3630 (iOS/macOS 26 NCM
  alt-setting bug), Apple DTS forum threads 772812, 824727 and 844516,
  TN3179 (Local Network privacy), Apple support 105099 and 111806.

## On-device UI (`firmware/main/ui*.c`, `oled.c`, `battery.c`)

- **QR encoder, vendored:** `firmware/components/qrcodegen/` is Nayuki's QR
  Code generator, C version, tag v1.8.0 (commit 720f62bd), unchanged, MIT
  (<https://github.com/nayuki/QR-Code-generator>). The repository has no
  LICENSE file at that tag; `LICENSE` here is the MIT text from its
  Readme.markdown, which both source headers repeat. sha256 of the two files
  is in its `CMakeLists.txt`.
- **Fonts:** `firmware/main/fonts/font5x7.h` and `font9x15.h` are generated by
  `tools/bdf2c.py` (written for this project) from X.Org misc-misc
  `5x7.bdf` and `9x15.bdf`, tag font-misc-misc-1.1.3
  (<https://gitlab.freedesktop.org/xorg/font/misc-misc>): "Public domain
  font. Share and enjoy." (`fonts/COPYING`). Each header records the BDF's
  sha256.
- **Wi-Fi join QR format:** the ZXing `WIFI:` scheme (ZXing wiki
  "Barcode Contents", `WifiResultParser`), escaping `\ ; , : "`.
- **W12 display, button and battery (hardware facts):** Meshtastic
  `meshnology-w12` variant (SSD1315 at 0x3C on SDA 17 / SCL 18, bicolour,
  VEXT GPIO45 active low, BOOT button on GPIO0, battery GPIO1 = ADC1_CH0 with
  a x4.9 divider enabled by GPIO2) and Meshnology schematic W12-MB-V0.2
  (VEXT P-FET + TLV75733 LDO, OLED module CS on GPIO21 and RST on GPIO47,
  10k pull-up on GPIO0 with no RC). The upright orientation (A1/C8) is the
  one Meshtastic sets on this board.
- **SSD1315 init and timing:** SSD1315 datasheet Rev 0.10 (charge-pump
  power-on sequence, 400 kHz I2C limit, 8Dh modes) and the SSD1306 command
  set. The Li-ion voltage-to-percent table is the one Meshtastic uses
  (Meshtastic is GPL-3.0; numeric data only, no code).

## Seeed MeshTracker X1 port (`firmware-nrf52/`)

- **Board facts (hardware only):** Meshtastic
  `variants/nrf52840/seeed_mesh_tracker_X1` (`variant.h`, `variant.cpp`,
  `rfswitch.h`, `platformio.ini`) and `boards/mesh-tracker-x1.json`:
  - LR2021 pins: SCK P0.11, MOSI P1.09, MISO P1.08, NSS P0.12, NRESET P1.10,
    BUSY P0.07, IRQ = DIO8 on P1.01.
  - TCXO 1.6 V; no DIO RF switch.
  - P1.07 3V3_EN, P1.05 haptic, P0.09 RTC.
  - GPS: P1.11 main supply (GPS_EN_ACTIVE HIGH), P1.13 backup supply
    (GPS_VRTC_EN), P0.08 reset (GPS_RESET_MODE HIGH), P0.30 GPS_SLEEP_INT,
    P0.29 GPS_RTC_INT, NMEA on Serial1 (RX P0.14, TX P0.13) at 115200; the
    power-on states from `variant.cpp` `initVariant` and `src/gps/GPS.cpp`.
  - LEDs P0.03/P0.24/P0.28; button P0.06 active high with pull-down.
  - Battery AIN0 x2 enabled by P1.06, 3.0 V reference, OCV table (from the
    GPL-3.0 Meshtastic variant: numeric data only, no code); charger
    signals P0.05/P1.03.
  - S140 7.3.0 layout with the application at 0x27000, Adafruit bootloader
    settings at 0xFF000.
- **LR2021 TCXO command (`lr20xx_set_tcxo_mode`):** opcode 0x0120 with a 3-bit
  voltage code and a 32-bit start time, the voltage table, the
  HF_XOSC_START_ERR bit and the order (standby RC, clear a stale start error,
  SetTcxoMode, then calibrate): RadioLib's LR2021 module (MIT),
  `LR2021_cmds_chip_control.cpp`, `LR2021_config.cpp`, `LR_common.h`,
  `LR2021_commands.h`. RadioLib converts the start time with 30.52 µs per
  unit; the unit on the X1's LR2021 (ROM 1.24) is measured here as 32 MHz
  cycles (see below), and the 1 ms start time is this project's choice.
- **USB network glue (`usbnet.c`, `usb_desc.c`):** structure after TinyUSB's
  `examples/device/net_lwip_webserver` (MIT):
  - the netif and linkoutput loop, `tud_network_*` callbacks and descriptor layout;
  - NCM capabilities ETH_FILTER | NTB_INPUT_SIZE as in that example;
  - USB power-event start-up order from TinyUSB's `hw/bsp/nrf/family.c`.
  The transmit timeout and stall rules are this project's (as in `net_usb.c`).
  Both files carry the MIT notice of the example file they follow
  (`src/main.c`, `src/usb_descriptors.c`) and are tagged
  `Apache-2.0 AND MIT`.
- **Third-party code, fetched by `firmware-nrf52/tools/fetch_deps.sh` at
  pinned commits, not vendored:**
  - TinyUSB (MIT)
  - lwIP 2.2.1 (BSD-3-Clause), including its mDNS responder
  - nrfx 3.14 MDK: system file and HAL headers (BSD-3-Clause),
    `gcc_startup_nrf52840.S` (Apache-2.0, ARM), `nrf_common.ld`
    (CodeSourcery permissive notice); TinyUSB's nrfx_config headers
    (BSD-3-Clause)
  - CMSIS_5 core headers (Apache-2.0).
  The DHCP server, HTTP server, rtl_tcp server, settings store and reader
  are written for this project.
- **lwIP option for a DHCP server:** `LWIP_IP_ACCEPT_UDP_PORT(port) ((port) ==
  PP_NTOHS(67))`, from TinyUSB's example `lwipopts.h`, after reading lwIP's
  `ip4_input` source check.
- **Adafruit nRF52 bootloader entry:** GPREGRET 0x57 (UF2) and 0x4E (serial
  DFU only), set before `NVIC_SystemReset()`, as in the Adafruit nRF52
  Arduino core's `wiring.c` (LGPL-2.1; register values only, no code)
  (`enterUf2Dfu`, `enterSerialDfu`). The 1200-baud
  touch convention and the `adafruit-nrfutil dfu genpkg --dev-type 0x0052
  --sd-req 0xFFFE` / `dfu serial --singlebank --touch 1200` invocation are
  taken from TinyUSB's `feather_nrf52840_express/board.mk`. The UF2 family ID
  0xADA52840 is from TinyUSB's `hw/bsp/nrf/family.mk`, and the block format
  from microsoft/uf2. `tools/uf2conv.py` is written for this project.
- **nRF52840 anomaly 198** (SPIM3 transmit data can be corrupted when its RAM
  block is shared): Nordic's nRF52840 errata. The TX buffers sit alone in RAM7,
  and the block mask goes into register 0x40000E00 as nrfx's
  `nrfx_spim.c` (`anomaly_198_enable`) does.
- **USB IDs:** pid.codes test VID/PID 1209:0001, for development only. A
  release needs its own PID.

## Tracker mode (`firmware/main/tracker.cpp`, `sondehub.cpp`, `gnss.cpp`)

- **Decoder and uploader, not in this repository:** libsonde
  (<https://github.com/SondeFox/libsonde>) decodes; libsonde_app
  (<https://github.com/SondeFox/libsonde_app>) makes the SondeHub requests
  and parses NMEA. Both are published by the SondeFox project under
  Apache-2.0 and are taken at build time from checkouts beside this
  repository (docs/TRACKER.md, "Build"). Each has a `NOTICE` file with a
  third-party attribution; a binary that contains the library has to come
  with it (Apache-2.0, section 4(d)).
- **Horus payload-ID list:** not in this repository and not in any image.
  The device fetches one pinned revision of `payload_id_list.txt` from
  projecthorus/horusdemodlib at run time, only once the upload of amateur
  payloads is switched on, and takes it only if it is byte for byte the file
  expected (`sondehub.cpp`, `kNamesUrl`; docs/SONDEHUB.md). The tree holds
  the URL, the size and the SHA-256.
- **TLS trust anchors:** the requests to SondeHub and the fetch of that list
  are authenticated with ESP-IDF's certificate bundle
  (`esp_crt_bundle_attach`), which is Mozilla's CA data as ESP-IDF ships it
  (MPL-2.0). A tracker image contains it; the rtl_tcp images do not.
- **GNSS header (`gnss.cpp`, `board.h`):** pins, levels and the reset time
  for the Meshnology W12's L76K header are from the Meshtastic variant for
  that board (Meshtastic is GPL-3.0; hardware facts only, no code).
- **Binary notices:** THIRD_PARTY_NOTICES.md describes the rtl_tcp images
  and does not cover a tracker image yet (it says so before its first
  section).

## Measured here (Seeed MeshTracker X1, LR2021 ROM 1.24, 2026-11-07)

- SetTcxoMode start time: the standby-XOSC transition takes 0.1 / 1.0 / 2.0 ms
  for start values 3277 / 32768 / 65536 (about 31 ns per unit, 32 MHz
  cycles); Calibrate fails with HF_XOSC_START_ERR at 1599 units (~50 µs) and
  passes from 3277 (~100 µs). After NRESET, GetErrors reads 0x0001 (the stale
  start error) before the TCXO is set up.
- Session set-up 24 ms with a 1 ms TCXO start time; route stat1 0x05,
  ClearRxFifo stat1 0x05, GetErrors 0x0000.
- Raw route rate against the nRF52840's crystal: 250,000 ± 10 S/s; peak FIFO
  672-684 of 1024 B with 600 µs wakes and SPIM3 at 16 MHz.
- Spectral lines (not mirrored): the strongest near each multiple of 4 MHz
  sits +5.0 to +5.1 ppm of its frequency off nominal, measured back to back
  at 864-928 MHz (e.g. +4719 Hz at 928 MHz), and drifts by tenths of a ppm
  over minutes; weaker families at about +0.75-0.9 and +1.3 ppm. An earlier
  note (+2.42 / +0.87 / +0.94 kHz at 928 / 896 / 864 MHz, "not
  proportional") mixed families and times and is superseded.
- GPS module running: spurs at 892.2696 and 915.7504 MHz (−27 and −36 dBFS
  at gain step 12), absent with it off; the lines above are unchanged by it.

## Measured here (Meshnology W12, ROM 1.24, 2026-11-06)

- Session start: route stat1 0x04 (OK), ClearRxFifo in RX stat1 0x05 (OK),
  GetErrors 0x0000 at 403 MHz with CalibFE rounded to the nearest 4 MHz cell.
- SetDioFunction on DIO5 with sleep pull "none" is rejected (processing
  error); pull-up is accepted.
- Raw route rate against the ESP32-S3 crystal: 249,997–250,011 S/s (within
  ~20 ppm of 250 kS/s), i.e. effectively crystal-exact.
- 60 s continuous CS16 at 16 MHz SPI with 600 µs periodic reads: 0 FIFO losses,
  peak FIFO level 668 of 1024 bytes.
