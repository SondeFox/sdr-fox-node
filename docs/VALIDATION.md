# Validation

What has been checked, how, and what has not.

## Status at a glance

| Check | How | Result |
|---|---|---|
| Core unit tests | `make -C host test` | 10/10 pass (plus the UI suites below); includes `fox_iqpass`, the X1's pass-through converter (its Cortex-M4 DSP path runs only on the target) |
| Resynthesis keeps sondes decodable | real RS41 + DFM recordings → SX127x model → resynth → SondeFox `libsonde` | pass (table below) |
| AFC pulls in crystal error | same, with injected LO error | pass to ±6 kHz (DFM) |
| rtl_tcp server + real-time pacing | `foxsim serve` + `tools/rtltcp_probe.py` over TCP, decoded by `sonde_replay` | 30 CRC-valid DFM records from 8 s, 4.00 Mbit/s, no stalls |
| Firmware compiles and links | ESP-IDF 5.5.5 (pioarduino 55.03.311): esp32 (T3, T-Beam), esp32s3 (W12, W16), linked with ninja in the PlatformIO-generated build tree (`pio run`'s own link step failed on the development machine); Heltec V2 not built | no warnings |
| LR20xx command layer + raw session | `host/tests/test_lr20xx.c`: mock chip that enforces the documented rules | 7/7 pass (CalibFE fallback added: a cell the chip rejects falls back to the next-nearest; TCXO session added, with the start time in the 32 MHz units measured on the X1; the drain split into plan/done gives identical frame and flag counts) |
| **LR2021 raw IQ on hardware** | Meshnology W12, ROM 1.24 (section below) | **60 s continuous, 0 losses** |
| **SX127x firmware on hardware** | LilyGO T-Beam v1.2 (AXP2101, 433 MHz SX1276-family, RegVersion 0x12), section below | **runs**: rtl_tcp over its Wi-Fi at 250 kS/s, 0.7% blocks dropped over 3 min, no stalls |
| Real SX1276 DIO2 behaviour | same board: edge rate, RSSI and duty on noise and on the chip's own 416 MHz crystal harmonic | 12.4k edges/s on noise (RxBw 12.5 kHz), RSSI floor −110 dBm; the slicer is **not 50/50 on noise**, which drove the AFC to its limit until it was gated on SNR |
| Retuning the SX127x from a client | 10 kHz steps across 416 MHz over rtl_tcp | the line appears only at 416.00–416.02 MHz (−90 dBm against −111), so every step lands; crystal ≈ −1.3 ppm |
| rtl_tcp client over the ESP32 soft-AP | Mac joined the W12's AP, `tools/rtltcp_probe.py`, 30 s at 906.875 MHz | **3.9–4.1 Mbit/s, ~250 kS/s each second, 0 stalls** |
| Real RF through the LR2021 path | W12 tuned to the local Meshtastic channel (906.875 MHz) | bursts up to 55 dB over the floor |
| LR2021 I/Q orientation (spectrum sign) | step-tune 20 kHz around the LR2021's own 32 MHz harmonics (416, 928 MHz) over rtl_tcp | **+offset = +frequency** (not mirrored); lines at exactly ±20.00 / ±39.99 kHz |
| Retuning from an rtl_tcp client | same step test; `set_freq` → new raw session at the new frequency | **works**; each 20 kHz step moves the line by exactly 20 kHz |
| High client sample rates | rtl_tcp at 250 k / 1.024 M / 2.4 MS/s, tuned 20 kHz from the 416 MHz line | 250 k: 99.2% delivered, line exact; 1.024 M: 37%; 2.4 M: 16% (core 1 at 99%, input lost). Node now warns and resets to 250 k when the client leaves |
| Stalled rtl_tcp clients | 4 clients at 2.4 MS/s that stop reading, then half-close; a client that never reads | internal heap low 41 KB (was 1.3 KB); the never-reading client is dropped after 15 s and the next client connects |
| A sonde decoded through any path on hardware | — | **not yet** (the W12 has a 902–928 MHz SAW; the 433 MHz T-Beam can hear 400–406 MHz but no sonde was up during its run) |
| Adversarial code review | 4 lenses, each finding re-checked by a skeptic | 14 findings, 4 upheld (all low), all fixed |
| Review of the T-Beam charger code | 2 lenses (registers against the datasheet; failure modes), after a 3-source register cross-check | 5 findings, all fixed: charging never re-enabled after a failed check (high); battery/TS writes gating the radio rail; an unchecked disable write; AXP192 readback missing the enable bit; no retry of the chip-ID read |
| Adversarial review of the USB code | 2 lenses (netif, handover/log), each finding re-checked | 8 findings, 5 upheld (all low), all fixed; re-tested on the W12 |
| **USB network device (W12, macOS host)** | CDC-NCM, rtl_tcp probe over the cable | **4.0 Mbit/s, 249.9 kS/s avg over 30 s, 0 drops** |
| **LR2021 raw IQ on the Meshnology W16 (USB, macOS host)** | TCXO session at 1.8 V, CDC-NCM, `tools/rtltcp_probe.py` 60 s at 906.875 MHz, LR2021 counters read after the stream (section below) | **249,843 S/s avg, 0 stalls, 0 LR2021 losses or errors, 0 of 3,661 blocks dropped**; 30 s at 403 MHz also lossless; Meshtastic LongFast packets from a nearby X1 up to 17.8 dB over the floor |
| W16 SPI clock spurs | line clusters at multiples of the 16 MHz LR2021 SPI clock; A/B of the SPI pins' drive strength with a fixed IQ scale (section below) | weaker drive (`GPIO_DRIVE_CAP_0`, now the W16 default) lowers them by 5-13 dB (400.02 MHz: 13 dB) and still streams losslessly; they remain 24-39 dB over the floor. W12 not checked |
| W16 and an RS41 at 400 MHz | SondeFox debug capture (iPhone over Wi-Fi) of RS41 Y1332039 next to the W16, decoded offline; bench test of the same sonde over USB (section below) | the 400.02 MHz spur is not the problem (20.8 kHz from the sonde). Tuned onto the sonde, the receiver's 3rd-harmonic response puts an inverted copy with 3× the deviation on top of it: 0 of 60 frames clean in the capture. With the LR2021 now tuned 10 kHz below the client's centre and shifted back, the copy lands 40 kHz below the sonde: **11 of 11 frames clean**, 30 s at 400 MHz lossless. W12 not checked |
| USB link from an iPhone/iPad | — | **not yet tested** |
| Reflash with no buttons | `POST /api/usb-serial`, then esptool | **works**: port in ~3 s, back on NCM ~2 s after flashing (19 s in all) |
| USB suspend, unplug on battery, host stops reading | — | **not yet tested**; TX fails fast by design (see ARCHITECTURE) |
| On-device UI logic (host) | `make -C host test`: classifier boundaries, settings rules (32 link-rule cases, v6→v7 migration), 65 golden screens (7 pages), raster/QR placement, fuzz, every gesture sequence to depth 8 on 6 models, 5000-timeline monkey | all pass; `make soak` (100k timelines) passes |
| On-device UI on the W12 | `/api/ui`, `/api/screen`, `/api/ui/press`, `tools/ui_probe.py` (section below) | **works**: the six pages HOME to NODE, menus, live Wi-Fi changes, link-rule refusals, Recovery |
| TRACKER page on the W12 | `/api/ui` rows after `ev=home` and taps (2026-12-02) | **works** for: tracker off, decoding with nothing heard, a replayed Horus recording, two frequencies, hold = screen off. Not looked at on the panel itself; upload, GPS-fix and overload rows only in host tests |
| UI isolation from core 1 | 60 s USB stream while walking pages and holding (row 1 at 20 Hz) | **0 LR2021 losses, 0 drops, 249,947 S/s, 0 I2C errors** |
| JOIN QR from the panel's own frame | zxing-cpp on `/api/screen` | decodes `WIFI:T:WPA;S:SDRFOX-xxxx;P:sondefox;;` |
| Adversarial review of the UI feature | 4 lenses (real time, lockout, state machine, web), each finding re-checked by a skeptic | 28 findings, 26 upheld (2 high, 4 medium, 20 low), all fixed; portable fixes re-verified independently |
| Web server under idle keep-alive connections | 9 idle HTTP keep-alive connections held open, then a new web client and an rtl_tcp stream | both connect (was: refused, "closed before greeting") |
| Upright panel, yellow band at the top | checked by eye on the W12 (A1/C8, `OLED_FLIP 0`) | **upright** |
| JOIN QR with a phone camera | — | **not yet scanned with a phone** |
| X1 firmware compiles and links | `make -C firmware-nrf52`: arm-none-eabi-gcc 12.3.1, nrfx 3.14, TinyUSB master (2026-11-06), lwIP 2.2.1 | no warnings; 110 KiB flash, 166 of 192 KiB main RAM + 49 KiB in RAM0-6, all static |
| X1 network side on a desktop | `make -C firmware-nrf52/host_test test`: the firmware's DHCP, HTTP, rtl_tcp, IQ engine, settings store and log on real lwIP, AddressSanitizer + UBSan (section below) | pass |
| **LR2021 raw IQ on the Seeed MeshTracker X1** | nRF52840, ROM 1.24, TCXO, over USB from macOS (section below) | **60 s rtl_tcp at 250 kS/s, 0 FIFO losses, 0 stalls**; retuning exact, not mirrored |
| X1 GPS module and spurs | spur sweeps and on/off A/B over rtl_tcp (section below) | the GPS adds two spurs (892.27, 915.75 MHz) only while on, and is now held fully off by default; the earlier birdies are not the GPS (same with it on or off) |
| **X1 in the radiosonde band (404 MHz)** | bench RS41 over rtl_tcp at 250 kS/s (section below) | while the sonde transmitted, CalibFE failed every time on the 404 MHz cell (402-406 MHz), so no samples there until the **fallback to a neighbouring cell**; then the sonde at 404.0004 MHz, **41-45 dB** SNR in ±6 kHz, about 0.7 s of every second; not yet decoded on the X1 |
| **X1 power off** | 3 s button hold and `/api/poweroff` on the board (section below) | off (System OFF), and stays off with USB plugged in; a press of the button starts it again; current while off not measured |


## SX127x on a LilyGO T-Beam v1.2 (2026-11-07)

The first SX1276-path run on hardware. The board: ESP32-D0WDQ6-V3 (no PSRAM),
4 MB flash, CH9102 USB bridge, AXP2101 PMU (chip id 0x4A), u-blox GPS,
SSD1306 OLED at 0x3C, 433 MHz radio reporting RegVersion 0x12 (SX1276/77/78/79;
Meshtastic had it on EU_433). It came with Meshtastic 2.7.24, which was erased.

| Check | Result |
|---|---|
| PMU | AXP2101 found; radio rail (ALDO2) on, GPS rail (ALDO3) off, read back from 0x90 |
| Radio | found on the T3/T-Beam pins, FSK continuous RX in band 2 (opmode 0x0D) |
| RX mode after image calibration | **was standby** (opmode 0x09): the driver polled ImageCalRunning before it rose and sent RX mid-calibration. Now waits 2 ms, then polls, then reads the mode back |
| Edges on noise | 12.3k–12.9k/s at RxBw 12.5 kHz, 0 ring overflows |
| RSSI | floor −108 to −112 dBm at 403 MHz; −89.5 dBm on the 416 MHz crystal harmonic; −128 dBm at 100 MHz (out of range, PLL unlocked) |
| AFC on noise | ran to its −8 kHz limit within seconds of boot. Now fed only at ≥ 6 dB SNR, held for 2 s through a fade, then relaxed to 0: stays at 0 Hz on noise, pulls +8 kHz / −8 kHz onto the harmonic from 10 kHz away, settles at −531 Hz on it |
| Out-of-range warning | client at 100 MHz: status `freq_out_of_range`, OLED HOME row 5 "100M: use 137-1020M" (inverted); clears at 403 MHz |
| OLED and button | upright with the A1/C8 default; the middle button (IO38) changes pages (checked by the user); all five pages render (`ui_probe.py walk`) |
| Battery, no cell | the PMU reports none; the UI says "battery: none" and `/api/status` `battery: null` |
| Battery, 18650 fitted | 4,077–4,102 mV on charge (STATUS1 0x38, STATUS2 0x32: charging); OLED `chg`, web `charging: true` |
| USB pulled | no reset (uptime continuous); `usb_power` false at once, the next 10 s sample 3,998 mV, 81%, header `81%`; 3,985 mV a minute later (AP up, no client) |
| USB back | `usb_power` true at once, charging and `chg` within 2 s, no reset |
| AXP2101 fuel gauge (0xA4) | read 12% at 4.08 V on charge, against about 80% from the voltage; 54% an hour later: not used |
| Charger safety paths (fault injected) | a test build expecting the wrong current code: "did not read back ... charging disabled", 0x18 0E → 0C, STATUS2 "not charging", radio rail still on. The real build on the next ESP32 reset: "cell charging was off (0x18=0x0C): switching it on", 0x18 back to 0E, charging. A further clean boot: no warnings |
| Charger setup | firmware writes 4.2 V / 500 mA, TS out of the charge path and battery detection each boot, then reads them back. On this board: 50=10, 68=01, 64=03, 62=0B, 67=E6 (both safety timers on), still charging (4,114 mV, CC phase). The values were cross-checked between the AXP2101 datasheet V1.4, XPowersLib and Meshtastic/LilyGO (PROVENANCE.md) |

**Streaming over the AP** (Mac on the node's Wi-Fi, `tools/rtltcp_probe.py`,
250 kS/s, 403 MHz). Without PSRAM the block pool, lwIP and Wi-Fi share the
internal heap, and that set the limit:

| Build | Idle heap | Result |
|---|---|---|
| 10-block pool, 32 KB TCP send buffer, Wi-Fi defaults from the W12 | 27 KB | **stalled after 2–4 s**; the node stopped answering HTTP until the client gave up |
| 6 blocks, 16 KB send buffer | 75 KB | 30 s: 7.6% blocks dropped, heap down to 20 KB under load |
| 8 blocks, 16 KB, 16 dynamic RX buffers, BA window 8 | 57 KB | 60 s: 0.05–2.5% dropped across runs; heap minimum 1–2 KB |
| 8 blocks, 11.5 KB send buffer | 57 KB | 60 s: 7.7% dropped, heap still dipped to 5 KB (worse) |
| **8 blocks, 16 KB, 6 static + 16 dynamic RX buffers, BA window 6** (shipped) | **60 KB** | 60 s runs: 0% and 3.2%; **3 min: 248.2 kS/s delivered, 0.7% dropped, 0 stalls**, heap back to 59 KB afterwards |

Per-task heap tracking (a diagnostic build) put the transient use in lwIP's
thread (`tiT`, up to 38 KB: the send queue plus Wi-Fi's copies of each frame)
and the Wi-Fi task (34 KB held, up to 44 KB). The heap still dips to about
2 KB at peaks; lwIP and Wi-Fi absorb the failed allocations and the node
recovers. The W12 (PSRAM pool) has none of this.

Not measured here: a sonde (none in range on this run), the T3 v1.6 build
(enabled the same way, not run), and an AXP192 T-Beam.

## LR2021 on a Meshnology W12 (2026-11-06)

Console log over USB-Serial-JTAG, no client connected (the engine converts
every sample anyway, so the full path runs):

| Measurement | Result |
|---|---|
| Session start | ROM 1.24; route stat1 0x04 (OK); ClearRxFifo in RX stat1 0x05 (OK); GetErrors 0x0000 |
| Continuous capture | 15.0 M pairs in 60 s in one session, 0 FIFO losses, 0 ring drops |
| Measured rate (vs ESP32 crystal) | 249,997–250,011 S/s |
| Peak FIFO level | 668 of 1024 bytes |
| Engine output / load | ~250 kS/s at 31% of core 1 |
| Noise level, gain step 12, no signal | −74 dBFS; auto digital gain ×2.1 |

Over Wi-Fi (the Mac joined `SDRFOX-xxxx`; the DHCP server offered no
gateway, so the Mac kept its default route on Ethernet):

| Measurement | Result |
|---|---|
| mDNS | `SDR-FOX node xxxx` advertised as `_rtl-tcp._tcp` |
| Greeting / commands | tuner "unknown", 13 gains; rate, frequency and gain-mode commands applied, retune = new session |
| Throughput | 3.9–4.1 Mbit/s, 243–257 kS/s per second, 0 stalls in 30 s |
| Loss | 43 blocks (~0.7 s) dropped by the engine while TCP/Wi-Fi ramped up after connect; none afterwards |
| Internal heap while streaming | min 54 KB (block pool in PSRAM) |
| Spectrum at 906.875 MHz | flat ±30 kHz, rolling off past ±40 kHz: passband ≈ LoRa BW, as documented |
| Level | −40 dBFS average, 100 ms peaks to −19 dBFS (local 915 MHz traffic) vs −74 dBFS at 403 MHz |

Bugs found only on hardware, all fixed:

1. `SetDioFunction` on DIO5 with sleep pull "none": processing error. DIO5
   needs pull-up.
2. Block pool and capture ring didn't both fit in RAM: `ESP_ERR_NO_MEM`.
3. Console logging from the reader blocked longer than the FIFO lasts:
   periodic losses.
4. Polling SPI for FIFO frames spun core 1, which starved the engine (ring
   drops, watchdog).
5. Draining the FIFO to empty never converged with ~90 µs of fixed cost
   per read. Fixed with one read per periodic wake.
6. Double-precision math in the IQ converter: the ESP32-S3 has no double
   FPU, so the engine was CPU-bound at about 175 kS/s.
7. `esp_timer` wakes (task on core 0, behind Wi-Fi) occasionally arrived
   late enough to overflow the FIFO. Fixed with a GPTimer interrupt on core 1.
8. The rtl_tcp server marked the client alive only *after* sending the
   greeting, so `send_all` aborted and the socket closed.
9. With the block pool in internal RAM, about 53 KB was left for Wi-Fi/lwIP.
   Streaming stalled after three TCP segments (ACKs and commands were lost).
   The S3 build now uses the W12's 8 MB PSRAM for the pool, which leaves
   about 140 KB of internal RAM.

The review also caught two subtle errors, fixed:

- The sample-rate estimate counted the last FIFO read twice and started its
  clock late, giving +230 ppm right after each session start. It's now a
  least-squares fit, which reads 249,993.9 S/s from the first estimate.
- The LR2021 gain step set in the web UI was saved but not applied until the
  client changed gain.

### USB network device on the W12 (2026-11-06, macOS host)

| Measurement | Result |
|---|---|
| Enumeration | "SDR-FOX node" (303a:4000) appears as an Ethernet hardware port on macOS |
| DHCP | 192.168.7.2 in about 1 s. The lease has no router and no DNS (after `CONFIG_LWIP_DHCPS_ADD_DNS=n`), so the default route stays on the Mac's own link |
| mDNS | `SDR-FOX node xxxx` as `_rtl-tcp._tcp`; `sdrfox.local` → 192.168.7.1 over USB |
| Ping | ~1.2 ms, 0% loss |
| rtl_tcp, 250 kS/s | 4.0 Mbit/s steady, 249.6–249.9 kS/s average over 30 s, 0 stalls, 0 engine block drops, 0 USB TX drops during streaming |

Problems found on the way, all fixed:

1. mDNS had no slot for the USB interface: `MDNS_MAX_INTERFACES=3` was taken
   by the predefined STA/AP/ETH interfaces. The unused STA/ETH ones are now
   disabled.
2. The DHCP server advertised itself as DNS whenever DNS offering was
   turned off. This affected the Wi-Fi AP too. Fixed with
   `CONFIG_LWIP_DHCPS_ADD_DNS=n`.
3. A restart without first detaching from USB left macOS holding a stale
   device. Fixed with `tud_disconnect()` and a 250 ms wait before any
   restart that hands the port over.
4. `FORCE_DOWNLOAD_BOOT` plus restart booted the app rather than the ROM.
   Replaced by a one-shot USB-Serial-JTAG boot, stored in NVS; a flag in RTC
   memory didn't survive the restart in practice.
5. "Serial console" mode in an early build left the PHY routed to USB-OTG,
   so the port went silent. The PHY is now explicitly routed back via
   `RTC_CNTL_USB_CONF`.
6. After a manual BOOT+RST, the download strap stays latched through
   USB-triggered resets. RST or `esptool --after watchdog-reset` clears it.

From the USB code review (findings upheld by a second, skeptical pass;
all low), fixed and re-tested:

7. The TX retry loop only gave up on "not mounted". A suspended bus counts
   as mounted, so with the host asleep, or the board unplugged on battery,
   each frame held the lwIP thread for about 20 ms. That thread is shared
   with Wi-Fi, so the result was a ~0.3 s stall, then more on every TCP
   retransmission. TX now drops at once while suspended, waits at most
   10 ms otherwise, and makes one attempt per frame once the link counts
   as stalled.
8. Status kept `mounted: true` after an unplug or re-enumeration. It now
   follows TinyUSB's configured state and reports `suspended`.
9. `settings_put` changed the RAM copy before the NVS write. A failed write
   reported an error, but a later unrelated save persisted the change, for
   example a pending one-boot serial flag. RAM now changes only after
   `nvs_commit`. The serial flag has its own NVS key, and
   `/api/usb-serial` stores it before replying `ok`.
10. A failed USB start left the PHY on USB-OTG with nothing behind it. It
    now falls back to USB-Serial-JTAG.
11. `/api/log` copied 8 KB byte by byte with interrupts masked (~240 µs).
    It now uses two `memcpy` calls.
12. Found while flashing the fix: the old firmware **panicked** (reset
    reason 4) on `/api/usb-serial`. The NVS write ran in a 2 KB task and
    most likely overflowed its stack, though there was no core dump to
    confirm it. The write now runs in the HTTP task (6 KB), and the restart
    tasks have 4 KB, because `esp_restart` runs the Wi-Fi shutdown handlers
    on the caller's stack.

Re-test after the fixes (W12, macOS, same probe): 249,866 S/s average over
30 s, 0 stalls, 0 TX retries, 0 LR2021 losses, 0 engine block drops. The
only TX drops were 2 frames sent at boot before the host had configured
the device. `/api/usb-serial` → esptool → NCM took 19 s, the next boot was
a network device again, and a config save survived `/api/reboot` (reset
reason SW). Settings format is now version 6, so older saved settings
reset to defaults once.

### On-device UI on the W12 (2026-11-07, over USB from macOS)

| Check | Result |
|---|---|
| Bring-up | SSD1315 found at 0x3C at 400 kHz; 0 I2C errors across every test |
| Settings migration | the stored v6 blob loaded as v7 (`loaded settings (v6, migrated to v7)`); `test_settings_rules` checks every v6 field survives |
| Pages | HOME, WI-FI, JOIN QR, USB, RADIO, NODE in that order; frames saved with `/api/screen` match the goldens' layout |
| Hold feedback | a 1.5 s injected press: bar from 0.6 s, `let go: Wi-Fi setup` at 0.88 s, menu opens on release |
| Default is safe | a hold on an unchanged channel edit, and on Cancel in the new-password screen, did nothing |
| Live Wi-Fi while streaming over USB | channel 6→11→6, a new password, Wi-Fi off and on again, all from the button UI: each applied, the USB rtl_tcp stream never reconnected (0 stalls over 75 s) |
| Link rule | with the USB port saved as serial, Wi-Fi off was refused by the web (409) and on the device (note `CAN'T TURN WI-FI OFF`) |
| Recovery | a 12 s press then a hold: Wi-Fi on, USB back to network, no restart |
| Isolation | page walks and 2.5 s holds for 52 s during a 60 s stream: 0 LR2021 FIFO losses, 0 engine drops, 249,947 S/s |

**Cost of saving a setting while streaming.** Every NVS commit stalls core
1 while the flash is written, and the LR2021 FIFO (about 1 ms deep at
250 kS/s) overflows: one FIFO loss per commit, about 30-40 ms of IQ. In the
live Wi-Fi run, 9 commits cost 9 losses and the 75 s average fell to
248,806 S/s (about 80k samples). Saves happen only when the user commits a
change, so a decode sees at most one short gap per change.

From the review of the UI feature, fixed and re-tested:

1. **Boot loop on channel 12/13 (high).** The web form offered channels
   12-13, but the IDF's default country ("01") refuses them: the AP went
   down at once and every later boot aborted in `net_start`. Channels are
   now 1-11 everywhere, stored values are range-checked when loaded, and a
   refused Wi-Fi configuration at boot falls back to the default channel
   instead of aborting.
2. **DNS rebinding and cross-site posts (medium).** Any web page could
   change settings, and a rebinding page could read the password. Requests
   must now name the node by its own address or `sdrfox.local`, and POSTs
   from another site's origin get 403 (checked with curl: 200, 200, 403,
   403).
3. **Web forms undid device changes (medium).** The page sent every field
   it had loaded; it now sends only what the user changed.
4. **A dismissing press leaked past a toast (medium).** A press held while a
   1.5 s toast expired acted on the menu underneath (it turned Wi-Fi back on
   after "Wi-Fi off"). A release now only acts on the state its press
   began in (invariant I7, checked on every release in the tests).
5. Low: a press during the splash acted on HOME; a stale restart prompt; a
   failed panel power command never retried; rollbacks that overwrote
   unrelated settings; a race in dropping the Wi-Fi client; panel retries
   during a press; unchecked task creation; strict %-decoding; printable
   ASCII for SSID and password; front ends limited to the board's own;
   JSON with UTF-8; event timeouts reported as 503.

Found on the hardware during the final regression: with the in-app browser
polling the page, the node refused new web clients and rtl_tcp clients
("closed before greeting"). lwIP had 10 sockets for 11 users (httpd listen,
control and up to 7 sessions; rtl_tcp listen and client). Now 16 sockets,
and httpd closes its least recently used session instead of refusing a new
one.

The panel is upright with the yellow band on top (checked by eye with the
default A1/C8 orientation). Not yet checked: scanning the JOIN QR with an
iPhone and an Android phone (it decodes from the
frame, and in simulation across the yellow/blue seam).

### Caveat: this W12's RF front end is a 915 MHz build

SoapyLR20xx's W12 measurements were taken "through the 902–928 MHz SAW". The
board's sub-GHz path (GC1109 PA/LNA plus SAW) is the US 915 variant, and
the quiet −74 dBFS at 403 MHz is consistent with that. The raw route itself
works at 403 MHz, but radiosonde reception needs a 433 MHz board variant or
another LR2021 board with a 400–470 MHz front end.

## Meshnology W16 (2026-11-29 and 2026-11-30, on hardware, macOS host)

The W16 is an LR2021 module (schematic W16-LR2021-MOD-V0.1) on Meshnology's W11
ESP32-S3R8 mini module. Unlike the W12 it has a TCXO and no front end, so it
exercises the ESP32 TCXO session and the no-RF-switch path.

- **Band.** Meshnology's W16 wiki specifies the sub-GHz port as "Sub-GHz
  (868/915 MHz)" and names no band variants. The schematic has no SAW
  filter: the LF port goes through a matching network of a few nH and pF
  straight to its IPEX connector. The W16's sensitivity around 400 MHz has
  not been measured.
- **Pins.** SPI, NRESET, BUSY and the DIO7 IRQ are from the vendor's Arduino
  demos. Driving each LR2021 DIO as a GPIO output (RadioLib test firmware)
  showed DIO7 -> GPIO42, DIO8 -> GPIO40, DIO9 -> GPIO41, and nothing for DIO5,
  6, 10 and 11.
- **Reference.** With VTCXO off, RadioLib's `begin()` failed (-707) and
  `GetErrors` reported HF_XOSC_START_ERR; at 1.6, 1.8 and 3.0 V it started
  clean. The node uses 1.8 V, as the vendor demos do. The ROM is 1.24 (0x0118).
- **Stability.** With the W16 sending CW at 915.000 MHz and this repo's X1
  build as the receiver (FFT of 1 s of IQ per point), the W16 sat at -176 Hz
  (-0.19 ppm) relative to the X1, within +/-2 Hz over 8 s. 85 s of CW at
  +22 dBm (LR2021 die 31 -> ~37 C) moved it by +394 Hz (+0.43 ppm), easing
  back once the power dropped. Retuning the X1 into that +22 dBm carrier at a
  few centimetres failed front-end calibration (opcode 0x0123, chip error
  0x4000, SRC saturation); tuning first and keying the carrier after avoids it.
- **Session (2026-11-29).** `/api/status` read after boot, before any stream:
  `frontend_ok`, 2 sessions, 0 losses, 0 errors, peak FIFO 676 B, CDC-NCM
  mounted at 192.168.7.1. That day's loss count covers only the boot; the
  2026-11-30 runs below read it after streaming.
- **Stream (2026-11-29).** `tools/rtltcp_probe.py --host 192.168.7.1 --freq
  906875000 --seconds 30 --out w16-906.cu8` (the rail fraction and the burst
  analysis need the saved capture): 14,979,296 bytes, 3.98-4.02 Mbit/s each
  second, 249,651 S/s average, stalls=0, rail fraction 0.15%.
- **Real RF.** An X1 running Meshtastic (US LongFast) sent three packets
  during the capture; each shows as a 0.6 s burst 16.3-17.8 dB over the
  floor, occupying about +/-107 kHz.
- **Stream (2026-11-30, flashed from 11478cf).** 60 s at 906.875 MHz:
  249,843 S/s, 0 stalls; `lr2021` in `/api/status` after the stream: 3
  sessions, 0 losses, 0 errors; 0 of 3,661 blocks dropped. 30 s at 403 MHz:
  249,648 S/s, 0 stalls, 0 losses.
- **Clocks.** The node measures the raw rate against the ESP32's crystal
  at 249,986.6 S/s (`iq_in_rate`): that crystal runs about +53 ppm against
  the W16's TCXO. The LR2021's 416 MHz reference harmonic (13 x 32 MHz),
  tuned at 416.010 MHz, lands at -9.9983 kHz (65536-point FFT, 3.8 Hz bins),
  29 dB over the in-band median.
- **Noise level at 403 MHz.** -57 to -64 dBFS (the node log's raw level) at
  gain step 12; -66.3 dBFS in a later reading. The W12, behind its 902-928 MHz
  SAW, shows -74 dBFS there. These are levels, not sensitivity.
- **Reflash with no buttons.** `POST /api/usb-serial`: serial port in 3 s,
  back on USB networking 19 s after the request. Four later reflashes with
  esptool at 921600 baud: port after 2.2-2.3 s, flash done after 11.3-11.4 s,
  web server answering 16.3-16.4 s after the request. The web page (HTTP 200)
  and the mDNS `_rtl-tcp._tcp` advert are seen over USB.
- **Build.** Same as the W12: `pio run` compiles, its SCons link step fails
  here (`SCons.Tool.FortranCommon`), and ninja in the generated build tree
  links; `tools/make_dist.sh --no-build meshnology-w16` then converts and
  merges with the system esptool.
- **Not tested:** Wi-Fi soft-AP streaming, the battery, 2.4 GHz, 400 MHz
  sensitivity, and a sonde.

### W16: SPI clock spurs (2026-11-30)

Fixed-frequency line clusters sit at 416.0213 MHz and 928.0476 MHz, 30-41 dB
over the floor at gain step 12. They are the 26th and 58th harmonics of the
LR2021's 16 MHz SPI clock, which is made from the ESP32's crystal: 16.00082 MHz,
+51 ppm against the TCXO. They drift with that crystal (416.02155 to
416.02196 MHz across the day). The strongest lines of a cluster are about
1.67 kHz apart, the 600 µs FIFO-read cadence (`WAKE_US` in `fe_lr2021.c`),
because the clock runs only during reads; at 416 and 928 MHz weaker lines sit
in between. Every multiple of 16 MHz is affected, including 400.02 MHz at the
bottom of the sonde band.

**Experiment: weaker SPI drive.** `gpio_set_drive_capability(...,
GPIO_DRIVE_CAP_0)` on SCK, MOSI and NSS after `spi_bus_add_device` (the
default is `GPIO_DRIVE_CAP_2`), compared build against build on the same W16.
The order was B, A, B, reflashing each time. Each capture used a fixed IQ scale
(`iq_shift=2`, so dBFS compares across builds) and manual gain 47.5 dB (step
12). It ran 8 s after 1.5 s of settling, with a 16384-point Hann FFT averaged
over 243 half-overlapping frames (15.3 Hz bins). The floor is the median within
±25 kHz of the tuned frequency, leaving out ±3 kHz around the cluster.

| Line (tuned at) | Default drive (A) | `GPIO_DRIVE_CAP_0` (B, two flashes) | Change |
|---|---|---|---|
| 400.0208 MHz (400.030 MHz) | -10.7 dBFS, 47.1 dB over the floor | -24.1 / -23.4 dBFS, 35.7 / 38.6 dB | -13 dB |
| 416.0216-416.0220 MHz (416.030 MHz) | -16.9 dBFS; floor -51.6 dBFS | -28.4 / -26.0 dBFS; floor -61.0 / -61.8 dBFS | line -9 to -12 dB, floor -10 dB |
| 928.0475 MHz (928.060 MHz) | -12.7 dBFS, 30.9 dB | -18.2 / -17.7 dBFS, 24.7 / 24.3 dB | -5 dB |
| Control: the TCXO's 416.000 MHz harmonic (416.010 MHz) | -29.2 dBFS, 20.8 dB | -29.2 / -29.0 dBFS, 30.7 / 31.7 dB | line 0 dB |
| Floor at 403.000 MHz, away from any harmonic | -60.4 dBFS | -60.5 dBFS | 0 dB |

- The weaker drive lowers the SPI lines by 5-13 dB. It also removes a
  broadband skirt that raised the floor around 416.02 MHz by about 10 dB,
  which is why the TCXO line 21 kHz away gained 10 dB over its floor. The
  floor away from the harmonics (403 MHz) and the TCXO line are unchanged.
  So the gain matches across the builds, and the drive change acts only on
  the spurs. The lines still stand 24-39 dB over the floor: reduced, not gone.
- With automatic digital gain (first runs), the 416 MHz cluster's level over
  its floor hardly changed, because that floor fell with it. Only a fixed
  scale shows the absolute drop.
- Streaming with the weaker drive: 60 s at 906.875 MHz, 249,839 S/s, 0 stalls,
  0 LR2021 losses and 0 errors during the stream, 0 of 3,661 blocks dropped.
  Every session start and retune of the spur runs succeeded (`lr2021.errors`
  stayed 0). The change is kept, for the W16 only
  (`LR_SPI_DRIVE` in `board.h`).
- **W12 not checked** (none attached). Its LR2021 SPI also runs at 16 MHz
  from the ESP32 crystal, so the same multiples are likely there. Its
  416.0213 MHz line would sit 21 kHz from its crystal's 416.000 MHz harmonic.
- Not tried: a lower SPI clock (16 MHz gives 2 MB/s for the 1 MB/s stream)
  and jittering the read cadence to spread the lines.
- The 400.02 MHz line can't be moved by choosing another SPI clock. The ESP32's
  SPI clocks are 80 MHz (APB) or 40 MHz (XTAL) divided by a whole number, and
  400 MHz = 5 × 80 MHz, so every choice has a harmonic at 400 MHz × the
  crystal's error. This crystal's +52 ppm puts it 20.8 kHz above 400.000 MHz.

### W16: an RS41 at 400 MHz and the 3rd-harmonic image (2026-11-30)

**The capture.** SondeFox 0.15.5's debug bundle: an iPhone on the W16's Wi-Fi,
60 s of IQ at 400.000 MHz and 250 kS/s, with RS41 Y1332039 transmitting next
to the W16. SondeFox decoded 1 frame in the session. Offline (FM
discriminator, RS41 header correlation, block CRCs without Reed-Solomon):

- Frame headers were found in 57 of the 60 seconds, but 0 of 60 frames had
  every block's CRC good (34% of blocks good).
- The SPI spur at 400.0208 MHz sits 20.8 kHz from the sonde, which occupies
  about ±7 kHz, so a channel filter removes it. It is not the cause.
- The channel held **two copies of the sonde at the same centre**: the normal
  one (±2.2 kHz), and an inverted one with 3× the deviation (±6.6 kHz; eye
  opening ratio 3.05). The decodable one was the inverted copy. This is
  the receiver's 3rd-harmonic response: the sonde's 1200 MHz harmonic, mixed
  by the 3rd LO harmonic, arrives inverted at −3× its offset from the LO. The
  W16 is matched for 868/915 MHz with no filter, so 1200 MHz gets in about as
  well as 400 MHz.
- Also in the capture: bursts of about 1.7 ms every 102.4 ms (79% of the
  long ones within 1% of a multiple of 102.4 ms: Wi-Fi beacons) and shorter
  0.1 ms bursts (data), about 10 a second, 10-20 dB over the signal. Zeroing
  them left the block pass rate unchanged (33-34%), so they are secondary.
  Over USB with no Wi-Fi client, only small events tied to the SPI cadence
  appear.

**Bench test** (later that day: the same sonde, now on 404.000 MHz, the W16
over USB to the Mac, `tools/rtltcp_probe.py`, 8-12 s per run; frames counted
by exact header and clean data blocks):

| Tuning | Result |
|---|---|
| LO on the sonde (old firmware) | 7 of 7 frames clean; the image was weak in this geometry |
| LO 30 kHz below the sonde | image at −91.4 kHz (= −3 × 30.47 kHz), inverted and 3× as wide, 13 dB below the direct signal (after the channel filter's roll-off); only 2 frames with a clean header (the sonde near the filter edge) |
| LO 10 / 15 kHz below | 5 / 5 frames found, all clean |
| LO 20 kHz below | only 2 frames with a clean header |
| New firmware: client at 404.000 MHz, LO 10 kHz below, IQ shifted back | **11 of 11 frames clean**; the sonde at +0.47 kHz as before; the image at −41.4 kHz; the LO's DC at −10 kHz, 5.8 dB over the floor |

**The change** (`LR_LO_OFFSET_HZ` in `fe_lr2021.c`, `frontend_t.lo_offset_hz`,
`fox_iqconv_set_shift`): the LR2021 tunes 10 kHz below the client's centre
and the converter shifts the IQ up by 10 kHz after DC removal, so the client
sees its centre at DC as before. A sonde at the centre then has its image
40 kHz below it, away from the spur above 400 MHz. With the new firmware:
30 s at 400 MHz, 0 stalls, 0 LR2021 losses, 0 of 2,562 blocks dropped, core 1
at 37% (about the same as before). The status JSON shows `lo_offset_hz`.

Not tested: a sonde in flight (how strong the image is depends on the
geometry: equal to the direct copy in the phone capture, 13 dB below on the
bench), and the W12.

## Seeed MeshTracker X1 (2026-11-07, on hardware, macOS host)

Flashed over USB serial DFU (Adafruit bootloader; Meshtastic replaced),
then updated in place with `make -C firmware-nrf52 flash` (1200-baud touch on
the node's console) and `/api/bootloader`.

| Check | Result |
|---|---|
| Enumeration | "SDR-FOX node" CDC-NCM + console (pid.codes 1209:0001); macOS gets 192.168.7.2 from the node's DHCP server (no router, no DNS); web page, `/api/status`, `/api/log` answer |
| LR2021 | ROM **1.24**; session set-up 24 ms; route stat1 0x05 (OK), ClearRxFifo stat1 0x05, GetErrors 0x0000 |
| Capture, no client | 250,000 ± 10 S/s against the nRF52840's crystal; 0 FIFO losses, 0 frame drops; peak FIFO 672-684 of 1024 B; noise −68 dBFS at 403 MHz, step 12 |
| rtl_tcp over USB, 60 s, 250 kS/s (`firmware-nrf52/tools/x1_check.sh 60`) | 249,829 S/s average including connection start (−685 ppm), 4.00 Mbit/s steady, **0 stalls, 0 FIFO losses**, 0 samples dropped |
| Settings | a saved gain step survives `/api/reboot` |
| Retuning (`firmware-nrf52/tools/tone_steps.py`) | every 20 kHz step moves the line by 20.000 kHz (±3 Hz) at 928, 896 and 864 MHz; **+offset = +frequency** (not mirrored) |
| Which clocks make the lines | the strongest line near each multiple of 4 MHz sits **+5.0 to +5.1 ppm** of the frequency above it, measured back to back (+4396 / +4474 / +4555 / +4637 / +4719 Hz at 864 / 880 / 896 / 912 / 928 MHz, and +2.04 kHz at 400 MHz): one clock about 5 ppm off the TCXO that clocks the LR2021, most likely the nRF52840's 32 MHz crystal (section "GPS module and spurs" below). Weaker families sit at about +0.75-0.9 ppm and +1.3 ppm (source unknown). The morning's per-line figures (+2.42 / +0.87 / +0.94 kHz) mixed lines of different families taken at different times. The offset drifts (+5.09 to +4.81 ppm within half an hour), so these lines do not measure the LO's accuracy |
| CPU (exact: time not asleep in WFI) | no client 45% (reader 13%, conversion 18-19%); streaming 95-99%, of which 20-48% is the transmit path waiting for a free USB transfer block; the USB interrupt takes ~37% while streaming |
| Battery | 4262 mV, charging, read through AIN0 |
| Recovery | `/api/bootloader` → UF2 drive `X1` and bootloader serial port; `make flash` (1200-baud touch) → serial DFU; both used for every update in this run |

Problems found only on the board, all fixed:

1. **TCXO start time units (the radio never started).** Calibrate failed with
   HF_XOSC_START_ERR. A diagnostic (`POST /api/debug/tcxo`, step-by-step
   status and GetErrors) showed the chip waited far less than the 5 ms
   programmed: the standby-XOSC transition takes 0.1 / 1.0 / 2.0 ms for start
   values 3277 / 32768 / 65536, about 31 ns per unit (32 MHz cycles), not the
   30.52 µs RadioLib assumes from the LR11xx. Calibrate fails at 1599 units
   (~50 µs) and passes at 3277 (~100 µs). The X1 now programs 1 ms (32,000).
   RadioLib's default "1 s" works out to ~1 ms, which is why Meshtastic runs.
2. **Frozen millisecond clock.** SysTick stops while the core sleeps in WFI,
   so time barely advanced: no lwIP timers, no session retry, uptime 0. Time
   now comes from RTC2, with a ~1 kHz RTC1 tick to wake the loop.
3. **64-bit numbers in JSON.** newlib-nano's printf has no `%llu` (it printed
   `lu`); a small formatter replaces it.
4. **BUSY race (preventive).** On bare metal the next SPI frame can start
   within a microsecond, possibly before the chip raises BUSY; transfers now
   wait 2 µs first (RadioLib waits 1 µs).
5. **CPU.** The float pass-through converter cost ~70 cycles per pair; the
   Cortex-M4 DSP version (packed saturating DC subtract, halfword
   multiplies, dual MAC) costs 33 (boot benchmark in the log). The
   instruction cache, off after reset, is now enabled (no measurable change
   here).
6. **Transmit pacing.** A transmit queue that let TCP run ahead of USB
   (tried to stop the wait loop from counting as busy) overflowed and caused
   retransmissions (240 kS/s average); the W12-style wait in linkoutput, which
   paces TCP by the link, gives 0 drops and is kept.

From the independent review (before any of this ran), fixed:

- after three faults the crash count was not cleared on the way into the
  bootloader, so a reflashed board would bounce straight back (until a power
  cycle);
- interrupt enables left by the bootloader on CLOCK, RTC2 and TIMER1 are
  cleared; the low-frequency clock start-up is bounded;
- a TIMER1 compare racing `timer_stop` could start an orphaned DMA;
- `.sbss`, `.tbss` and the heap had been placed in the SPI-only RAM block, and
  the stack check was inert (the heap now sits in main RAM, `_sbrk` is
  bounded, and the check now fails a build that does not fit);
- HTTP: 400 replies are sent once, a client FIN no longer cuts a response
  short, the log reply is copied;
- WFI and the FPU (anomaly 87), DHCP replies padded to 300 bytes, a hardware
  WDT left running by a previous firmware is fed, `USB_CONSOLE=0` builds.

Not yet done on the X1: an iPhone or iPad over USB, a sonde (the board is an
863–928 MHz build), a known external carrier to measure the LO's accuracy,
and the LEDs and the 5 s button hold (nobody was at the board). The
button was first used for power off (below).

### GPS module and spurs (2026-11-07, afternoon, same board)

Question: do the X1's birdies come from its GPS module? The firmware that
showed them already held the GPS main supply (P1.11) low, but left the GPS
backup-supply, reset, sleep and wake pins floating. The firmware now holds
the module fully off (both supplies off, every pin low or disconnected) and
has a `gps` setting that powers it with Meshtastic's pin states. With it on,
the module sent NMEA ($GNGGA, no fix indoors; 642 sentences in 306 s), so it
was running.

Method (`firmware-nrf52/tools/spur_survey.py`): fixed gain (rtl_tcp 47.5 dB =
step 12) and fixed digital scale (`iq_shift` 2); 0.5 s captures every 200 kHz
over 400–406 and 863–928 MHz (357 per run), 4096-point Hann spectra (61 Hz
bins), spurs 10 dB or more over the median bin. Runs: GPS off, on, off. Then
`spur_survey.py ab` switched the GPS on and off three times on one connection
and measured each candidate in both states.

| Check | GPS off (two runs) | GPS on |
|---|---|---|
| Distinct spurs 400–406 MHz | 92, 81 | 89 |
| Distinct spurs 863–902 MHz | 105, 109 | 118 |
| Distinct spurs 902–928 MHz | 273, 204 (ISM traffic comes and goes) | 357, of which ~108 are one external burst at 911.2 MHz |
| **892.2696 MHz** (A/B, 3 cycles) | noise floor | **−26.9 dBFS, 29 dB over the floor, every cycle** |
| **915.7504 MHz** (A/B, 3 cycles) | noise floor | **−36.1 dBFS, 20 dB over the floor, every cycle** |
| Other GPS-on-only candidates (904.39, 906.78, 907.99, 912.15, 916.80, 924.95 MHz) | noise floor | noise floor (passing signals, not the GPS) |
| 928 MHz line (A/B; offset from 928.0046 MHz) | −33.4 dBFS, +29 Hz | −32.7 dBFS, +54 Hz; the line drifts ~−40 Hz per minute either way, and the step the GPS adds is at most ~10 Hz (0.01 ppm) |
| 864 MHz lines (+4.3 and +1.1 kHz), 400.002 and 401.002 MHz (A/B) | −20.7, −20.6, −26.1, −48.0 dBFS | −20.9, −20.3, −25.9, −48.4 dBFS |

Results:

- **The GPS adds spurs of its own, and only while it is on:** 892.2696 and
  915.7504 MHz. They fit the 38th and 39th harmonics of 23.48078 MHz to
  within 1 Hz, but the 37th (868.7889 MHz) is not visible, so that is a fit,
  not a confirmed harmonic series. No GPS-only spur turned up in 400–406 MHz.
  Holding it off (the default) removes them.
- **The birdies seen before are not the GPS:** the lines near multiples of
  4 MHz, their offsets and levels are the same with the GPS on or off, and
  they were present when the GPS's main supply was already off. Their
  strongest member tracks a clock ~5 ppm off the LR2021's TCXO (most likely
  the nRF52840's crystal; the node's own fit of the TCXO-made sample rate
  against that crystal read 249,998.6–249,998.8 S/s at rest, i.e. ~5 ppm,
  but it wanders by several ppm across retunes, so it cannot pin this down).
- **Sonde band:** the strongest line there is 400.00206 MHz at −25 dBFS
  (43 dB over the floor), with sidebands every 1.667 kHz, the radio reader's
  600 µs SPI cycle; weaker ones at 401.002, 402.002 and 406.002 MHz. They
  are there with the GPS off.
- Runs between identical settings already differ a lot (the two GPS-off runs
  share 291 of their spurs): drift moves lines by hundreds of Hz and the
  902–928 MHz band carries other users' traffic. The table's counts are
  therefore not evidence by themselves; the A/B lines are.

Found on the way: in one of ~300 retunes (910.2 MHz) the session failed at
CalibFE (opcode 0x0123, chip error 0x4000). The node retried after its 5 s
back-off and carried on; it now retries the first failure after 100 ms. This
has not recurred in the 1,179 sessions since, so the shorter retry has not run
on hardware yet.

Desktop test of the network side (`make -C firmware-nrf52/host_test test`,
real lwIP, AddressSanitizer and UBSan), which also caught a configuration bug
before the first flash (lwIP dropped DHCP requests from 0.0.0.0 without
`LWIP_IP_ACCEPT_UDP_PORT`):

| Check | Result |
|---|---|
| DHCP | DISCOVER → OFFER 192.168.7.2 broadcast, mask /24, lease 3600 s, no router, no DNS; REQUEST → ACK; wrong address → NAK; a second host gets .3; a REQUEST naming another server is ignored |
| HTTP | every endpoint; the page byte-exact from flash; valid JSON; Host or Origin of another site → 403; `usb_mode=1` → 409; bad values → 400; a request split across three segments |
| Settings | survive a reload; 40 saves wrap the page and keep the latest; a page left by another firmware is ignored until the first save |
| rtl_tcp | greeting; 1:1 pass-through; ppm retune; 240 kS/s resampled; 2.4 MS/s → `rate_too_high`; gain mapping; second client refused; a client that stops reading is dropped after 15 s and the rate resets |

### Radiosonde band: CalibFE fails on the 404 MHz cell (2026-12-14, same board)

The first X1 test in the sonde band, with an RS41 on the bench at
404.000 MHz.

- **What happened.** A sweep from 400 MHz in 200 kHz steps ran cleanly up to
  401.9 MHz. At 402.1 MHz the stream stopped. From then on every session
  between 402 and 406 MHz failed at CalibFE (opcode 0x0123): status 07 21,
  GetErrors 0x4000. Each time the node retried after 100 ms and then every
  5 s, with no samples in between. CalibFE takes the nearest 4 MHz cell,
  and all of those frequencies round to cell 101 (404 MHz). Cell 100
  (400 MHz) calibrated every time. Bit 0x4000 is not named in the sources
  here.
- **Fix.** `lr20xx_raw_start` now falls back when CalibFE is rejected. It
  clears the error and calibrates on the next-nearest cell, then on the one
  beyond it. On a tie, the cell above is tried first. `cal_freq_hz` records
  the cell that was used. A cell that calibrates is unaffected, so
  sessions on other boards and frequencies are unchanged.
  `host/tests/test_lr20xx.c` covers it, with a mock chip that rejects one
  cell.
- **Result.** The node was tuned 50 kHz above the sonde, which put the
  calibration on the 408 MHz cell. The setup showed GetErrors 0x0000. The
  sonde sat at 404.0004 MHz, about 5 kHz wide at −10 dB. It keyed for about
  0.7 s of every second, at 41-45 dB SNR in ±6 kHz and about −7 dBFS, with
  AGC on.
- **The likely cause: a strong signal on the cell.** About 15 minutes later
  the sonde was no longer transmitting: a 400-406 MHz sweep showed only the
  board's 400.002 MHz line. From then on the 404 MHz cell calibrated
  cleanly at 402.35, 404.05 MHz and across the sweep. So the chip is not
  bad on that cell. CalibFE most likely fails when a strong carrier sits on
  the calibration frequency. That fits: the W16 received the same sonde at
  404 MHz without this. It has not been confirmed with the sonde back on.
- **Not done.** The sonde has not been decoded from the X1's samples. Image
  rejection when calibrated 4 MHz away has not been measured. The theory
  above has not been confirmed by turning the sonde on and off.

### Power off (2026-12-14, same board)

The X1 now powers off. Hold the button 3 s until the red LED comes on,
then let go; `/api/poweroff` does the same. Power off uses the nRF52840's
System OFF, and a press of the button starts it again. The bootloader hold
moved from 5 s to 10 s to make room (`docs/ARCHITECTURE.md` gives the
sequence).

| Check | Result |
|---|---|
| `/api/poweroff`, USB plugged in | the X1 left USB at once and stayed off: no USB device and no network for 20 s |
| Press of the button while off | it booted and came back over USB |
| 3 s hold | the red LED came on; on release the X1 powered off |
| Press after that | it booted again |
| Reset reason after a wake-up | `/api/status` reports "button (woken from power off)" (POWER RESETREAS OFF); the build before that change reported "other" |

Not checked:
- the current drawn while off;
- whether plugging USB in wakes it;
- whether the bootloader reacts to a button still held as it starts. The
  presses above were short, and the X1 booted to the app each time.

## Offline method

`host/foxsim render` runs the firmware's own core code (`foxcore/`) on a
desktop. The SX127x is replaced by a model (`host/sx_emul.c`):

1. mix to the chip's LO (with an optional deliberate error),
2. windowed-sinc channel filter at RxBw (single-sided, SX127x convention),
3. FM discriminator,
4. zero-threshold slicer → DIO2 edges, timestamps interpolated to the zero
   crossing and dithered by ±1 µs to model GPIO ISR latency.

The edges go through the same resynthesizer, RSSI→amplitude map and
duty-cycle AFC as on the ESP32, and the cu8 output is decoded by SondeFox's
`sonde_replay` (an independent decoder; nothing from it is in this repo).
`tools/verify_offline.sh /path/to/SondeFox` reproduces the numbers.

Recordings (from SondeFox's libsonde test data):

- RS41, real off-air FM-discriminator capture, 96 kHz, 1.71 s, 2 frames of
  N3920808 with genuine channel bit errors.
- DFM, real off-air IQ at 250 kS/s, 2.75 s, 9 telemetry records.

### Decode vs SX127x channel filter (clean signal)

| RxBw (single-sided) | RS41 frames (of 2) | DFM records (of 9) |
|---|---|---|
| 5.2 kHz | – | 9 |
| 6.25 kHz | 2 | 9 |
| 7.8 kHz | 2 | 9 |
| 10.4 kHz | 2 | 9 |
| 12.5 kHz | 2 | 9 |
| 15.6 kHz | 2 | 4 |
| 20.8 kHz | 2 | – |

### Frequency error (RxBw 12.5 kHz)

| LO error | DFM, AFC off | DFM, AFC on | RS41, AFC off | RS41, AFC on |
|---|---|---|---|---|
| +1 kHz | 5 | 9 | 2 | 2 |
| +2 kHz | 8 | 9 | 0 | 2 |
| ±3 kHz | 1–2 | 9 | 0 | 1* |
| +5 kHz | 0 | 8 | 0 | 1* |
| −6 kHz | – | 9 | – | 1* |

\* The RS41 slice is only 1.71 s long and its first frame starts almost
immediately, so the first frame is lost while the AFC pulls in. A real sonde
transmits continuously, so this costs at most the first frame.

Pure noise for 10 s moved the AFC by −314 Hz (bounded at ±8 kHz), so the AFC
runs ungated rather than relying on an RSSI-SNR gate (which fails when the
sonde is present from the moment of tuning).

### Sensitivity cost of hard decisions (DFM, added white noise)

Highest added noise (int16 σ) that still decodes 9/9:

| Path | Last 9/9 | First failure |
|---|---|---|
| Real SDR (original IQ straight into libsonde) | σ 420 | σ 500 (4/9) |
| Resynthesis, RxBw 5.2 kHz | σ 280 | σ 350 (7/9) |
| Resynthesis, RxBw 6.25 kHz | σ 220 | σ 280 (7/9) |
| Resynthesis, RxBw 10.4 kHz | σ 120 | σ 150 (8/9) |

So the 1-bit path costs roughly 2–3 dB with a narrow, type-matched channel
filter and 6–8 dB with a wide "decode anything" filter. That is why the node
has per-sonde profiles, and why a client hint ("I am decoding an RS41") that
narrows the filter is worth adding.

## Caveats

- The SX127x model is an idealised discriminator. The real chip's demodulator,
  post-detection filtering and DIO2 timing are unmeasured here. The first
  hardware run should capture DIO2 edge rates with and without a signal
  (`/api/status` → `edges_per_s`) and decode a known sonde or a signal
  generator.
- M10/M20, iMet and others had no recordings available, so they are untested.
  The `m10-m20` profile is a guess based on bit rate.
