# Architecture

The node is a sample mover. Demodulation, framing, error correction and
telemetry decoding all stay on the client (SondeFox on iOS/Android/macOS,
SDR++, GQRX, ...). The node turns whatever its radio can give into the one
thing every SDR client accepts, rtl_tcp cu8 IQ at the requested rate, and
delivers it over a network link the phone already has.

```
                 core 1 (engine task + DIO2 ISR)                     core 0
 ┌──────────┐   edges   ┌──────────────┐                          ┌───────────┐
 │ SX127x   │──────────▶│ resynthesizer│──┐                       │ rtl_tcp   │──▶ Wi-Fi AP
 │ DIO2 ISR │ (t,level) │ fox/synth.h  │  │  8 KB cu8 blocks      │ sender    │──▶ USB NCM
 └──────────┘           └──────────────┘  ├──▶ full queue ───────▶│           │   (S2/S3)
 ┌──────────┐   CS16    ┌──────────────┐  │  ◀── free queue ──────│           │
 │ LR2021   │──────────▶│ resample+DC  │──┘   (oldest dropped     └───────────┘
 │ raw route│ (reader   │ + auto gain  │       when Wi-Fi lags)   ┌───────────┐
 │ FIFO     │  task)    │ fox/iqconv.h │                          │           │
 └──────────┘           └──────────────┘                          │ cmd reader│──▶ engine
       ▲ tune / gain / RSSI ◀── engine (AFC, scan, ppm) ◀──────── │ (5-byte)  │    message
                                                                  └───────────┘    queue
```

## Two kinds of front end

`firmware/main/frontend.h` defines the contract. A front end is one of:

### `FE_KIND_EDGES`: the chip gives only its demodulator's decision

The SX1276/77/78/79 (and the 860–1020 MHz SX1272/73, told apart by
RegVersion 0x12 / 0x22; their FSK registers match except RegBitRateFrac and
RegOpMode bit 3) has no IQ output. In continuous FSK mode with the bit
synchronizer off, DIO2 carries the raw output of the FM discriminator's
slicer: 1 while the signal is above the LO, 0 while below. The node
timestamps every DIO2 edge with the core-1 cycle counter (≈4 ns at 240 MHz)
in an IRAM ISR and rebuilds a phase-continuous FSK carrier from those edges
(`foxcore/include/fox/synth.h`):

- carrier placed at `listen + AFC − client centre`, so it appears where the
  sonde really is in the client's span;
- deviation and smoothing per sonde profile, so the client's channel filter
  (25 kHz in SondeFox) contains it (out-of-channel power ≈ −34 dB);
- amplitude driven by SX127x RSSI over a tracked noise floor, plus synthetic
  noise, so the client's spectrum, waterfall, SNR and scan logic behave
  normally;
- output clocked by the same cycle counter, so the sample rate is crystal-exact.

What's lost is soft information. The client decodes exactly the chip's hard
decisions, which costs roughly 2–3 dB with a matched channel filter and
6–8 dB with a wide one (see [VALIDATION.md](VALIDATION.md)). Hard decisions
are generic, though: anything 2-FSK or FM-AFSK on a narrow channel works,
with no sonde-specific code on the node. That includes RS41, RS92, DFM,
M10/M20 and iMet (AFSK comes through as a square wave at the tone frequency).

Frequency error. A slicer with its threshold at the LO only works while the
carrier stays within about a deviation of the LO. These boards' 32 MHz
crystals are typically 5–20 ppm off, which is 2–8 kHz at 403 MHz. The node
runs a chip-independent duty-cycle AFC (`fox/afc.h`): sonde payloads are
DC-balanced, so a duty cycle away from 50% means the LO is off, and the loop
nudges the LO (FastHop, no RX restart). The client's rtl_tcp ppm command is
applied to the SX127x crystal as well. The loop only runs with a signal
(SNR ≥ 6 dB): a real SX1276's slicer is not 50/50 on noise, so an ungated
loop walked to its 8 kHz limit with nothing on the air. Without a signal the
correction is held for 2 s, then relaxed back to zero.

Range. Front ends may report their chip's tunable range (`frontend_t.range`).
The engine idles inside it (an SX1272 cannot reach the 403 MHz default, so it
idles at 915 MHz) and flags a client frequency outside it: status
`freq_out_of_range`, a log line, and an inverted row on the OLED.

Bit-synchronous chips (packet FIFOs on SX126x, LR20xx without the raw route,
SX127x packet mode) fit this path too: `fox/bits.h` re-clocks FIFO bits into
edges. That needs a sync word per sonde type, which pushes some protocol
knowledge onto the node, so it's the fallback rather than the plan.

### `FE_KIND_IQ`: the chip gives complex baseband

The engine resamples from the front end's measured rate to the exact rate
the client asked for, removes DC and scales int16 to cu8 (`fox/iqconv.h`).
rtl_tcp has no way to tell a client the true rate, so resampling on the node
is required, not optional.

- **LR2021** (`fe_lr2021.c`, `lr20xx.c`; implemented, running on a
  Meshnology W12). An undocumented ROM 1.24 command routes the chip's int16
  I/Q (after its channel filter) into the RX FIFO. It was found by
  [lr2021-sdr](https://github.com/SAMS0N1TE/lr2021-sdr) and documented with
  numbered findings by [SoapyLR20xx](https://github.com/RadioFoundry/SoapyLR20xx)
  (both MIT; see [PROVENANCE.md](../PROVENANCE.md)). How the node uses it:
  - **Session:** reset, ROM 1.24 gate, on TCXO boards the TCXO supply
    (`SetTcxoMode` in standby RC, RadioLib's order; a TCXO that never starts
    fails the session with `LR20XX_ERR_XOSC`). Its start time is in 32 MHz
    cycles, measured on the X1, not the 30.52 µs units RadioLib uses: the
    X1 programs 1.6 V and 1 ms for a TCXO that needs 50-100 µs, and the chip
    waits the full time at every start (Calibrate starts it twice). Then LDO
    regulator, calibrate, RF-switch
    DIOs (W12: GC1109 LNA on via DIO11, GPIO4 powers it), LoRa receiver at
    BW 62.5 kHz, route source 2 → RX FIFO, remap the RX FIFO to 1 KB and
    verify it, continuous RX, gain *after* `SetRx`. A retune, a FIFO loss or
    an SPI error ends the session with a reset; the next one is about 30 ms.
  - **Reading:** a hardware timer on core 1 wakes a reader task every 600 µs.
    Each wake does one `GetRxFifoLevel` and one direct FIFO read of up to
    1018 bytes (frame length a multiple of 4, opcode inside the data,
    4-byte-aligned DMA buffers), plus a loss check at least every KB. In
    steady state the FIFO peaks at about 600–670 of 1024 bytes. Reads use
    interrupt-driven DMA so core 1 stays free for the engine. Draining to
    empty, or polling SPI transfers, starves the engine.
  - **Rate:** 4 × LoRa BW = 250 kS/s, measured against the ESP32 crystal at
    249,997–250,011 S/s, so effectively exact. The engine still resamples to
    whatever the client asked for, but above about 1.25 × that rate (or
    0.6 MS/s on any front end) core 1 cannot keep up and the link cannot
    carry it: at 2.4 MS/s (SDR++'s default) 16% of the stream arrives.
    rtl_tcp cannot tell the client, so the node warns on its screen, web
    page and log (`rate_too_high`), and drops back to 250 kS/s when the
    client leaves so a high-rate session cannot leave core 1 saturated.
  - **Spectrum orientation:** +offset = +frequency, not mirrored (measured:
    the LR2021's own 32 MHz harmonics at 416 and 928 MHz appear exactly at
    the expected offsets as the tuning steps by 20 kHz).
  - **SPI clock spurs:** the 16 MHz SPI clock comes from the ESP32's crystal,
    and its harmonics show up as narrow line clusters at every multiple of
    16 MHz (400.02, 416.02, 928.05 MHz on the W16). They are spaced by the
    600 µs read cadence, because the clock runs only during reads. Boards can
    set `LR_SPI_DRIVE` in `board.h` to weaken the SCK, MOSI and NSS drivers.
    The W16 uses `GPIO_DRIVE_CAP_0`, which lowers the lines by 5-13 dB with
    no lost samples (VALIDATION).
  - **LO offset:** the LR2021 tunes 10 kHz below the client's centre
    (`LR_LO_OFFSET_HZ`), and `fox_iqconv` shifts the IQ back after DC
    removal, so the client still sees its centre at DC. The receiver also
    hears a strong signal's 3rd harmonic through the 3rd LO harmonic: an
    inverted copy with 3× the deviation, at −3× the signal's offset from the
    LO. Tuned exactly onto an RS41, the two copies overlapped and neither
    decoded. With the offset, the copy lands 40 kHz below the centre and the
    LO's DC 10 kHz below it (VALIDATION, W16).
  - **Passband:** about the LoRa bandwidth (R2.10). At 250 kS/s the useful
    span is roughly ±25–30 kHz around the LO, not the full 250 kHz. With the
    LO offset that is about −35 to +15 kHz around the client's centre. Tune
    SondeFox within about 15 kHz of the sonde. BW 125 kHz
    (500 kS/s) widens this, but needs 26.67 MHz SPI, above the datasheet's
    16 MHz. It's reported gap-free but not enabled here yet.
  - **Levels:** noise is only a few counts of int16 at step 12–13. A fixed
    `>> 5` would quantize weak signals to zero, so the cu8 conversion
    defaults to an automatic digital gain (noise RMS ≈ 12 LSB, fast back-off
    on clipping). Gain steps follow the 13-entry dB table
    (−8 … 53.5 dB). rtl_tcp "auto gain" maps to the node's configured step
    (default 12); manual gains map to the nearest step.
  - **Status:** level is reported as IQ power in dBFS. `GetRssiInst` during a
    raw session is unverified; register `0xF301A8` is a possible live RSSI.
  - **Memory:** on the ESP32-S3R8 the rtl_tcp block pool (32 × 8 KB, about
    0.5 s) lives in PSRAM. In internal RAM it left too little for Wi-Fi/lwIP
    while streaming. The capture ring and DMA buffers stay internal.
  - **Board RF:** the W12 tested here has a 902–928 MHz SAW in its sub-GHz
    path. For sondes, use a 433 MHz variant.

  This path gives the client real IQ: no resynthesis and no hard-decision
  loss.

- ESP32 Wi-Fi baseband. The ESPARGOS ESP-SDR work (GPL-3.0) exposes a debug
  I/Q path in several ESP32 parts, covering 2.2–2.7 GHz (plus 4.8–6.0 GHz on
  the C5) at up to 80 MS/s. That doesn't reach 400 MHz sondes, but it suits
  2.4 GHz LoRa, BLE and similar. The capture is far too fast to stream, so it
  needs a CIC/FIR decimator on the chip (the h0m3us3r ESP32-S3 variant
  decimates 16 MS/s to 250 kS/s with the S3's SIMD unit) ahead of
  `fox/iqconv.h`. Because of the GPL licence, a front end built on that code
  should live in a separate GPL module, not in this Apache-2.0 tree.

## Links to the phone

- Wi-Fi soft-AP (implemented). SSID `SDRFOX-xxxx`, WPA2, node at
  `192.168.4.1`, rtl_tcp on 1234, web UI on 80. DHCP offers **no default
  gateway**, so iOS treats the network as local-only and keeps cellular for
  SondeHub uploads and map tiles. mDNS advertises `_rtl-tcp._tcp`,
  `_rtltcp._tcp` and `_sondefox-sdr._tcp`, the three types SondeFox's
  Bonjour browser lists. Sizing: 250 kS/s cu8 is 4 Mbit/s and 1.024 MS/s is
  16.4 Mbit/s. Higher rates are accepted but will drop blocks on most links.
- **USB network device** (implemented, `net_usb.c`; ESP32-S2/S3/P4 with USB
  OTG). The node appears as a USB Ethernet adapter ("SDR-FOX node", TinyUSB
  CDC-NCM) on its own subnet, **192.168.7.1/24**:
  - **Bring-up:** a custom `esp_netif` with a DHCP server (no gateway, no
    DNS, 60-minute leases) starts *before* TinyUSB. iOS sends DHCP once, as
    soon as the NCM link reports connected.
  - **Services:** mDNS registers on the USB interface too, so `sdrfox.local`
    and the `_rtl-tcp._tcp` advert work over the cable. rtl_tcp and the web
    UI listen on all interfaces.
  - **TX path:** when TinyUSB's IN buffers are full, the netif's transmit
    hook retries for up to 10 ms, so lwIP sees backpressure instead of
    dropped TCP segments. The hook runs in the lwIP thread that Wi-Fi also
    uses, so it never waits on a link that can't drain:
    - While the bus is suspended (`tud_ready()` false), frames drop at once.
      Suspend covers a sleeping host, a locked iPhone, and a cable pulled
      while the board runs on battery. Without VBUS sensing, a pull looks
      the same as a suspend.
    - After one frame uses the whole 10 ms, the link counts as stalled.
      Later frames get a single attempt each until one goes through. This
      covers a host that stopped reading, for example data interface alt
      setting 0, an interface taken down, or a stuck driver.
  - **Status:** `/api/status` → `usb.mounted` follows TinyUSB's own
    configured state, and `usb.suspended` reports bus suspend (TinyUSB
    suspend/resume callbacks are on). The ATTACHED/DETACHED events alone
    miss unplugs and re-enumeration.
  - **Tested on macOS:** 4.0 Mbit/s of rtl_tcp (250 kS/s) with no drops.
    Full-speed USB tops out around 6–9 Mbit/s, so 250 kS/s is the practical
    rate over USB.
  - **Shared PHY on the ESP32-S3:** USB-OTG and USB-Serial-JTAG share one
    PHY. While the network device runs, there is no serial console and no
    esptool auto-reset. Instead:
    - `/api/log` serves the last 8 KB of log lines.
    - *USB serial for flashing* (`POST /api/usb-serial`) stores a one-shot
      flag in NVS before it replies, under its own key (`usb_ser1`) beside
      the settings blob, so a later configuration save can't re-arm it. It
      then detaches cleanly (`tud_disconnect()`, 250 ms) and restarts. Every
      restart from the web UI detaches the same way. That boot leaves the port to USB-Serial-JTAG, with the PHY
      re-routed through `RTC_CNTL_USB_CONF`. esptool's normal auto-reset
      then works, and the next boot is a network device again. Setting
      *USB port → Serial console* makes this permanent.
    - Restarting straight into ROM download mode (`FORCE_DOWNLOAD_BOOT`)
      didn't work: without USB-OTG "persist" flags the ROM just boots the
      app, so the one-shot boot is used instead.
  - **Strapping gotcha:** after a manual BOOT+RST, the download-mode strap
    stays latched through USB-triggered resets. Recover with RST, or
    `esptool --after watchdog-reset`.
  - **iOS/iPadOS (USB-C):** NCM is supported natively (Settings → Ethernet).
    These points come from research and are **not yet tested here**:
    - TinyUSB ≥ 0.21.0~1 (0.21.0~4 tested; bounded below 0.22) carries the descriptor workaround for the
      iOS/iPadOS/macOS 26 bug where the host never re-enables the data
      interface (TinyUSB #3630).
    - iOS shows the Local Network prompt for 192.168.7.1.
    - *Settings → Privacy & Security → Wired Accessories* defaults to
      "allow when unlocked".
    - iOS suspends USB about 30 s after the screen locks, so clients should
      reconnect.
    - SondeFox can pin the connection to the cable with
      `NWParameters.requiredInterfaceType = .wiredEthernet`.
    - RNDIS isn't supported by Apple hosts. ECM would need its own
      descriptor and glue, since esp_tinyusb 2.4 only wires up NCM.
  - **Start failure:** if the netif or TinyUSB fails to come up, the port
    falls back to USB-Serial-JTAG and status shows the link as off, so the
    board can still be reached over the cable.
  - Classic ESP32 boards (T3/T-Beam/Heltec V2) have no USB OTG. The feature
    compiles out and the component manager skips `esp_tinyusb`.
- Classic ESP32 memory. No PSRAM, so the engine's block pool shares about
  230 KB of internal heap with Wi-Fi and lwIP. `sdkconfig.defaults.esp32` and
  the engine size that for streaming 250 kS/s over the AP: 8 blocks (131 ms),
  a 16 KB TCP send buffer, 6 static + 16 dynamic Wi-Fi RX buffers and a
  BA window of 6. That leaves about 60 KB idle; lwIP's thread then uses up to
  38 KB while streaming (its send queue plus Wi-Fi's copy of every frame).
  A W12-sized configuration (10 internal blocks, 32 KB send buffer) left 27 KB
  and stalled within seconds. See VALIDATION.md (T-Beam).
- T-Beam power. The AXP2101 (v1.2) or AXP192 (v1.0/1.1) switches the radio's
  and the GPS's supplies and charges the 18650. `pmu_init()` runs first in
  `app_main`; it shares the OLED's I2C bus (`board_i2c_bus()`):
  - radio rail on (3.3 V), GPS rail off, battery-voltage ADC on;
  - battery detection on (AXP2101 0x68 bit 0), so "battery present" means
    something;
  - the TS pin taken out of the charge path (AXP2101 0x50 bit 4, TS ADC off):
    there is no thermistor on it, and in thermistor mode the charger would
    pause as if the cell were hot;
  - after the rails (so a charger problem never leaves the radio unpowered),
    the charger set every boot to a 4.2 V target and 500 mA (AXP192: 450 mA),
    the values Meshtastic and LilyGO program, because nothing else configures
    it once Meshtastic is gone and the PMU reverts to eFuse defaults whenever
    it loses all power. Both fields are read back; on a mismatch charging is
    switched off (and checked to be off) and an error logged. Once a boot
    verifies them, charging is switched back on if it was off: an ESP32 reset
    does not reset the PMU, so an earlier failed check would otherwise leave
    the cell uncharged with no message. The state is in `/api/status`
    (`pmu.charger`: ok, off, unverified) and flagged on the web page.
    Precharge, termination and the safety timers keep their defaults (0x67 =
    E6 on this board: both timers on). The rail enable depends only on the
    radio rail's voltage write; battery sensing and the charger come after.
  The ESP32 and OLED rails are never touched. `battery_charging()` is the
  charger's own state, shown as `chg` (docs/UI.md §3).
- Station mode (later). Join an existing hotspot instead of being one.

## Seeed MeshTracker X1 (nRF52840, `firmware-nrf52/`)

The same radio as the W12 behind a very different MCU: one 64 MHz
Cortex-M4F, 256 KB of RAM, no Wi-Fi, full-speed USB. The port is bare metal
(nrfx MDK registers, TinyUSB, lwIP `NO_SYS`) rather than Zephyr: it is the
TinyUSB CDC-NCM + lwIP pairing the W12 already runs against macOS
(including the NTB_INPUT_SIZE capability bit that macOS/iOS 26 hosts need),
nothing schedules between the LR2021 reader and its interrupts, and the
build needs no SDK, only ~40 MB of sources fetched at pinned commits. It
reuses `lr20xx.c` (session set-up and the FIFO rules), `foxcore` (rtl_tcp
parser, IQ converters) and `settings_rules.c` unchanged in behaviour.

```
 TIMER1 600 us (prio 1)        SPIM3 END (prio 1)     SWI0 (prio 5)              main loop (WFI between wakes)
 GetRxFifoLevel, flags  ──DMA─▶ frame ring (32 x 1 KB) ─▶ CS16 -> cu8 ──▶ 64 KB ring ─▶ rtl_tcp (lwIP raw TCP)
 (lr20xx_raw_plan)       FIFO   (lr20xx_raw_done)      (fox_iqpass)                   ─▶ TinyUSB NCM ─▶ host
                         read                                                         HTTP, DHCP, mDNS, sessions
```

- **Reader:** `lr20xx_raw_drain` is split into `lr20xx_raw_plan` (level
  query and the 1 KB loss check, synchronous, a few µs at 16 MHz) and
  `lr20xx_raw_done`; between them the FIFO read itself runs by EasyDMA
  with SPIM3 driving NSS, so the CPU is free during the ~0.5 µs per byte the
  bus takes. The W12 drain now calls the same two functions (the drain test
  gives identical frame and flag counts). SPIM3's transmit buffers sit alone
  in RAM7 (nRF52840 anomaly 198). A frame dropped because the converter fell
  behind is still read from the chip (so the session survives), and the
  converter realigns to the next sample boundary from the frame's stream
  offset.
- **Conversion:** at the client rate of 250 kS/s, `fox_iqpass` (DC removal
  and the same automatic gain as `fox_iqconv`, no resampling) converts in
  place from the DMA frames, with the Cortex-M4's DSP instructions (one
  saturating packed subtract removes DC from I and Q, halfword multiplies,
  a dual multiply-accumulate for the power): 33 cycles per pair, measured at
  every boot, against ~70 for the float form. Other rates up to 1.25 x 250 kS/s go through the
  resampler; higher rates keep sending 250 kS/s with the same
  `rate_too_high` warning as the ESP32 build (rtl_tcp cannot tell a client
  the true rate), and the rate resets when the client leaves. The output
  ring drops the newest samples when the client lags, and counts them.
- **Network:** the USB device is CDC-NCM ("SDR-FOX node") plus, by default,
  a CDC-ACM console (logs; a 1200-baud open restarts into serial DFU, the
  Arduino/Adafruit convention). 192.168.7.1/24; the firmware's own DHCP
  server offers 192.168.7.2-5, 60-minute leases, no router and no DNS
  (lwIP needs `LWIP_IP_ACCEPT_UDP_PORT(67)`, or it drops requests from
  0.0.0.0). lwIP's mDNS responder advertises `sdrfox.local` and
  `_rtl-tcp._tcp`, `_rtltcp._tcp`, `_sondefox-sdr._tcp` (TXT
  `frontend=lr2021`, `rates=250000`, `board=x1`) and `_http._tcp`. Transmit
  follows the W12's rules: frames drop at once while the bus is suspended,
  a frame waits at most 10 ms for a free NTB, and after one frame has used
  the whole 10 ms later frames get one attempt each. The wait (spinning on
  `tud_task()`) paces TCP by the link; a queue that let TCP run ahead was
  tried and overflowed into retransmissions.
- **rtl_tcp and web:** same behaviour as the ESP32 build: one client (a
  second is refused), greeting with 13 gains, 15 s stall drop, abortive
  close. The web server answers the subset `/`, `/api/status`, `/api/config`
  (gain step, IQ scale, ppm trim, front end, GPS), `/api/log`, `/api/reboot`,
  `/api/poweroff` and `/api/bootloader`, with the same Host/Origin checks
  (192.168.7.1 or `sdrfox.local`). Settings are the ESP32's `node_settings_t` blob, checked by
  `settings_rules.c`; the link rule refuses `usb_mode=1` (409), since USB is
  the X1's only link. The X1's own fields (`x1_settings_t`: the GPS switch)
  travel in the same record, after the blob.
- **Flash writes:** settings live in one 4 KB page at 0xEC000, between the
  application and the bootloader, as appended records ("SFX2": the blob plus
  `x1_settings_t`; a page of the earlier "SFX1" records still loads, and the
  next save rewrites it); the page is erased only when full. As on the W12, a save stalls the CPU (page erase ~85 ms)
  long enough to cost one FIFO loss and a new session.
- **Power off:** a 3 s button hold (red LED on), released, or `/api/poweroff`.
  Power off waits for the release because the wake-up is level-sensed: a
  button still down would start the chip again at once. The firmware then
  turns things off, signals before supplies:
  1. It stops the radio, releases SPIM3 and disconnects the LR2021 pins.
  2. It detaches USB.
  3. It switches the GPS off as at boot, and the LEDs too.
  4. It turns off the battery divider and the charge-status pull-up.
  5. It drops `PIN_3V3_EN`, the radio rail.
  6. It waits for the button to stay low for 50 ms, then enters System OFF
     with only the button armed (SENSE high, pull-down).
  A press resets the chip and the Adafruit bootloader starts the app as
  usual (GPREGRET cleared first).
- **Getting back in without touching it:** `/api/bootloader` (UF2 drive, or
  serial DFU with `mode=serial`), the console's 1200-baud touch, and a 10 s
  button hold all restart into the Adafruit bootloader (GPREGRET 0x57 /
  0x4E, as the Adafruit core's `enterUf2Dfu`/`enterSerialDfu`). Faults
  (HardFault, bus, usage, memory) and a main loop that stops for 4 s (a
  software watchdog on RTC2 at the highest priority; the hardware WDT would
  keep running into the bootloader) record what happened and restart; after
  three in a row the node stays in the UF2 bootloader. The fault record
  (kind, PC, LR, CFSR) shows in `/api/status` and the log of the next boot.
- **Time and sleep:** milliseconds come from RTC2 and a ~1 kHz RTC1 tick
  wakes the loop; SysTick stops in WFI on the nRF52, which first left the
  clock (and lwIP's timers) frozen. The loop sleeps in WFI with interrupts
  masked so it can time its sleep exactly: `cpu.total` in the status is the
  share of wall time not asleep. On the X1: 45% with no client (reader 13%,
  conversion 18-19%); 95-99% while streaming, of which 20-48% is the
  transmit wait above and ~37% the USB interrupt (TinyUSB's nRF driver takes
  two interrupts per 64-byte packet, ~8,400 packets/s at 4 Mbit/s).
- **Memory:** 110 KiB of flash; 166 of 192 KiB of main RAM (the 64 KB output
  ring, 40 KB of lwIP heap, NCM transfer blocks, a bounded 4 KB heap) plus
  49 KiB in RAM0-6 (frame ring, log buffers), all static.
- **Diagnostics:** `POST /api/debug/tcxo` (`variant`, `us`, `tune`) stops the
  session and runs a TCXO start-up variant step by step, returning each
  step's result, status bytes and GetErrors; it found the start-time units.
- **GPS module:** off by default and in every state but one. Meshtastic's
  pins: P1.11 main supply (active high), P1.13 backup/RTC supply (Meshtastic
  keeps it on), P0.08 reset (active high), P0.30 sleep (high = awake),
  P0.29 RTC wake, NMEA on P0.14 at 115200. Off means both supplies off and
  every signal low or disconnected, so nothing feeds the module through its
  pins; firmware before this setting drove only P1.11 low and left the
  backup supply pin floating. The `gps` setting (live) turns it on with
  Meshtastic's states and counts its NMEA sentences on UARTE0 (receive only,
  priority 6), which shows in `/api/status` as proof it runs. Nothing uses
  the position: the switch exists to compare spurs with the module running.
  Measured: running, it adds spurs at 892.27 and 915.75 MHz; the board's
  other lines (near every 4 MHz, ~5 ppm off the TCXO, most likely the
  nRF52840's crystal) do not change with it (VALIDATION.md).
- **Board:** P1.07 (3V3_EN) high and the haptic driver and RTC off; LEDs
  on P0.03/P0.24/P0.28; button P0.06 (active high); battery on AIN0 through a
  1:2 divider (Meshtastic's 3.0 V reference and OCV table). The front end
  is the 863–928 MHz variant.

## Memory

Internal RAM is what Wi-Fi, lwIP, the radio's capture path and every task
that writes to flash must have; PSRAM (8 MB on the S3R8 boards) is plentiful
but slower and unusable while the flash cache is off. A board with a display
and a GPS (the W12) once had 33 KB of internal RAM free at idle, and under
2 KB at its lowest. After a pass over where it went (2026-12-03, measured on
the W12 with the tracker on) it has about 95 KB free at idle, about 75 KB
with the uplink joined, and the lowest seen under a deliberately rough test
(six page loads at once) was 11 KB.

`GET /api/mem` shows where it is: both heaps (free, lowest, largest block)
and the internal RAM left after each start-up step. `GET /api/mem?tasks=1`
adds every task's stack with the part never used; FreeRTOS collects that
list with both cores stopped for a few milliseconds, which costs the radio a
capture session, so ask for it only when it is wanted.

| Start-up on the W12, step by step | internal RAM taken, KB | free afterwards, KB |
|---|---|---|
| at the start of `app_main` | | 217 |
| display | 9 | 208 |
| Wi-Fi (own network) | 56 | 152 |
| USB network device | 5 | 146 |
| radio and engine | 8 | 139 |
| tracker, uploader, GPS | 19 | 119 |
| web and rtl_tcp servers | 16 | 103 |

(Measured with a 32 KB capture ring; it is 16 KB now.) Task stacks in
internal RAM, counted in the steps above, come to 56 KB; the larger
instruction cache took 16 KB off the heap before any of this.

What was changed, and the rules that follow:

- **A task that never touches flash can have its stack in PSRAM**
  (`xTaskCreatePinnedToCoreWithCaps`): the decoder, the uploader, the GPS
  reader, the radio's statistics line, mDNS. A task that writes settings (the
  web server, the display task) cannot: ESP-IDF asserts when a flash
  operation starts on a stack that the cache gives access to.
- **Buffers for a front end that is not running are not reserved.** The test
  generators allocate theirs when selected.
- **What is written rarely or read rarely lives in PSRAM**: the log ring, web
  answers, the block nobody reads when no client and no tracker takes the
  output.
- **The decoder reads its samples where they lie** in its ring instead of
  copying them to an internal buffer first.
- **A long web answer is sent a piece at a time.** lwIP copies what is being
  sent into internal RAM, up to its 32 KB send buffer per connection; one
  send of the 31 KB page failed on the W12 before this.
- Ring buffer code and mDNS moved out of IRAM and internal RAM by
  configuration (`sdkconfig.defaults.esp32s3`).

Not taken, with what they would give:

| Option | Gain | Why not |
|---|---|---|
| `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP` | lwIP's packet buffers in PSRAM: removes the dip under several large sends at once | every packet then goes through PSRAM; its effect on the SDR stream over Wi-Fi could not be measured here |
| lwIP and Wi-Fi IRAM optimisations off | about 31 KB | speed of the stream over Wi-Fi, unmeasured |
| Fewer Wi-Fi receive buffers | about 6 KB | not needed any more |
| The display's frame buffers and the HTTP handlers' static bodies to PSRAM | about 8 KB | many small changes for little |

The cache sizes are a trade between the two memories and speed
([TRACKER.md](TRACKER.md), "Measured limits"): the build uses a 32 KB
instruction cache (16 KB of internal RAM, a tenth off the decoder's time)
and 64-byte data cache lines (free, 3%); a 64 KB data cache would give 5 to
9% more for 32 KB.

A build directory configured before these settings keeps its old
`sdkconfig`: delete the generated `sdkconfig.<board>` (or set the options of
`sdkconfig.defaults.esp32s3` in it) to get them.

## rtl_tcp server

- One client at a time. The accepted socket's local address says which
  link it came in on (USB is 192.168.7.0/24).
- A client that reads nothing for 15 s is dropped, so a hung client cannot
  hold the single slot.
- Client sockets are closed abortively (`SO_LINGER` 0, so
  `CONFIG_LWIP_SO_LINGER=y`), and tasks are only ever woken with
  `shutdown(SHUT_RD)`. A graceful close queued a FIN behind up to 32 KB of
  samples; with a client that had stopped reading (zero window), lwIP kept
  that queue, in internal RAM, indefinitely. Two such clients took the
  internal heap down to 1.3 KB in a test; now the queue is freed at once.

## On-device UI

Boards with a button and a 128x64 OLED (first: the Meshnology W12) get a
status and settings UI; the full specification is [UI.md](UI.md).

- **Split:** the state machine (`ui.c`), the screen text (`ui_view.c`), the
  rasteriser (`ui_raster.c`, fonts, QR via the vendored Nayuki encoder), the
  gesture classifier (`ui_button.c`) and the settings rules
  (`settings_rules.c`) are plain C with no ESP-IDF headers, so `host/` tests
  them: golden screens, invariants over every gesture sequence to depth 8,
  and a monkey through the real classifier. `ui_task.c`, `oled.c` and
  `battery.c` are the thin ESP side.
- **Real time:** the UI task runs on core 0 at priority 2 and creates the
  I2C bus there, so its interrupt lands on core 0. It polls the button every
  10 ms (no GPIO interrupt: on SX127x builds the ISR service lives on core
  1), reads status getters every 500 ms, and flushes only changed pages (one
  page ≈ 2.9 ms at 400 kHz). Every I2C transfer has a 50 ms timeout.
- **Flash writes:** every NVS commit briefly stalls core 1, so the UI writes
  settings only when the user commits a change, and Wi-Fi keeps its own
  configuration in RAM (`esp_wifi_set_storage(WIFI_STORAGE_RAM)`).
- **One rule for every link change:** `settings_update()` (web and device)
  runs `settings_validate()`: a change that leaves no network link now or
  after the next boot is refused (409 on the web, a note on the screen).
  At boot the AP is forced on, for that boot only, whenever USB is not a
  network device.
- **Live Wi-Fi:** AP on/off, channel and password apply live as stop →
  set_config → start (`net_ap_apply()`); a client on Wi-Fi is dropped first
  so the single rtl_tcp slot frees at once. The USB port mode and the front
  end apply at the next restart, shown as pending in both UIs.
- **Web requests:** the server answers only requests addressed to the node by
  one of its own names (192.168.4.1, 192.168.7.1, `sdrfox.local`), and
  refuses POSTs whose `Origin` is another site. That blocks DNS rebinding
  (a web page reading the clear-text Wi-Fi password) and cross-site form
  posts. The page sends only the fields the user changed, so it cannot undo
  a change made on the device meanwhile.
- **Wi-Fi channels 1-11 only:** the IDF's default country ("01") refuses 12
  and 13, and a refused stored channel once aborted `net_start` on every
  boot. Stored values are now range-checked when loaded, and Wi-Fi setup
  errors at boot fall back to the default channel instead of aborting.
- **Test hooks:** `GET /api/screen` (the canonical frame as PBM/raw/text),
  `GET /api/ui` (state, rows, attributes), `POST /api/ui/press` (`ms=N`
  through the real debouncer, or `ev=short|long|...|home`).
  `tools/ui_probe.py` drives them.

## Engine

`firmware/main/engine.c`, one task pinned to core 1, ticking every 1 ms:

1. Drain messages: rtl_tcp commands, client connect/disconnect, settings.
2. Poll the front end. Every 1 ms read RSSI and update SNR; every 10 ms set
   the synthetic amplitude; every 100 ms run the AFC.
3. Render everything up to *now − 200 µs* into the current 8 KB block. Full
   blocks go to the sender's queue. If the sender lags, the oldest queued
   block is dropped and counted, like rtl_tcp does. With no client the DSP
   keeps running (AFC, scan) and output is discarded.
4. Publish status for the web UI every 100 ms.

Listen modes:

- **follow** (default): listen at the client's centre plus an optional
  offset. Tune SondeFox to the sonde.
- **fixed**: listen at a set frequency inside the client's span.
- **scan**: sweep the client's span on a 10 kHz raster by RSSI (about 2 ms
  per channel), lock on the strongest channel more than 6 dB over the floor,
  hold while SNR stays above 3 dB, and rescan after 10 s of loss.

After every big retune the node probes RSSI at ±75 kHz to seed the noise
floor, so SNR means something even when the sonde was already there at tune
time.

Profiles (`auto`, `rs41`, `dfm`, `m10-m20`, `wide`) set RxBw, deviation and
smoothing. `auto` (12.5 kHz) decodes everything tested. Narrower profiles
gain sensitivity.

## Ideas for the client side (SondeFox)

- Read the mDNS TXT record `frontend=sx1276` and show "SX1276 node
  (resynthesized)" instead of "unknown tuner".
- When a sonde type is identified, `POST /api/config profile=<n>` to narrow
  the node's filter (worth 4–5 dB on DFM per the validation runs).
- Default to 250 kS/s for these nodes.

## Why a separate repository

`sdr-fox` is a host-side Rust workspace (USB drivers, DSP, bindings). This is
ESP-IDF C firmware with its own toolchain and release cadence. The two share
a protocol (rtl_tcp), not code. Licence is Apache-2.0. rtl_tcp is
implemented from the documented wire protocol, with no GPL code.
