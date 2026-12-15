# sdr-fox-node

Turn a cheap ESP32 LoRa board into an **rtl_tcp source** on its own Wi-Fi
hotspot, so a phone running SondeFox (or any rtl_tcp client) does all the
radiosonde decoding. Part of the SDR-FOX family. It's a separate repository
because it's firmware, not part of the host-side
[`sdr-fox`](https://github.com/SondeFox/sdr-fox) Rust workspace.

> **Experimental.** The SX1276 resynthesis path is validated offline against
> real RS41 and DFM recordings. The LR2021 raw-IQ path runs on a Meshnology
> W12, including rtl_tcp over its Wi-Fi and over USB (CDC-NCM, tested from
> macOS). The SX1276 path runs on a **LilyGO T-Beam v1.2** (433 MHz, AXP2101):
> rtl_tcp over its Wi-Fi at 250 kS/s and exact retuning, with the OLED and
> button UI. Not yet done: a real sonde through any path, and an iPhone/iPad
> over USB. A port to the **Seeed SenseCAP MeshTracker
> X1** (nRF52840 + LR2021, USB only) streams 250 kS/s over USB to macOS with
> no lost samples (60 s test); an iPhone has not been tried. See
> [docs/VALIDATION.md](docs/VALIDATION.md).

## How it works on an SX1276 board

The SX1276 has no IQ output. In continuous FSK mode its DIO2 pin carries the
demodulator's 1-bit decision. The node timestamps every edge on DIO2 and
**rebuilds a clean FSK carrier** from those edges at the rate the client asks
for, placed where the sonde really is in the client's span. Its amplitude
follows the chip's RSSI, and a duty-cycle AFC corrects crystal error. The
client still demodulates and decodes everything itself.

In offline tests through an SX1276 model, SondeFox's own decoder gets every
frame from the resynthesized stream: 2/2 RS41 frames, 9/9 DFM records,
through ±6 kHz of LO error with AFC. The cost is sensitivity: about 2–3 dB
with a matched filter profile and 6–8 dB with the wide `auto` profile,
because only hard decisions reach the phone.

Boards with an **LR2021** stream **real IQ** instead, through the chip's
undocumented ROM 1.24 raw route: 250 kS/s CS16 over SPI, converted to cu8
with automatic digital gain. This runs on a **Meshnology W12** (ESP32-S3),
streaming over its own Wi-Fi to an rtl_tcp client at ~4 Mbit/s with no lost
samples. The usable span is about ±25 kHz around the tuned frequency. The
W12 tested is the 915 MHz build (SAW filter). The **Meshnology W16** module
has no filter, but Meshnology specifies its sub-GHz port for 868/915 MHz,
and its sensitivity around 400 MHz has not been measured. So for sondes use
a 433 MHz LR2021 board. See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).


## Tracker mode (experimental)

A node with an LR2021 can also decode radiosondes itself while no rtl_tcp
client is connected, with SondeFox's
[libsonde](https://github.com/SondeFox/libsonde) built in. See
[docs/TRACKER.md](docs/TRACKER.md) for where the build finds it, the HTTP API
and the measured limits. It can upload what it decodes to SondeHub with
SondeFox's own uploader
([libsonde_app](https://github.com/SondeFox/libsonde_app)), over a Wi-Fi
network it joins for the purpose:
[docs/SONDEHUB.md](docs/SONDEHUB.md). It has been tested against a stand-in
server only, and a default build does not upload until a software name has
been agreed with SondeHub.

## Quick start

1. Get a flashable image for your board: download it from the
   [latest release](https://github.com/SondeFox/sdr-fox-node/releases/latest)
   (T-Beam, T3, W12 and X1 images, with checksums and
   [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)), or build one (needs
   PlatformIO and esptool; see Building below). Release v0.1.0 has no W16
   image, so build that one:

   ```bash
   tools/make_dist.sh lilygo-t3    # or tbeam, heltec-v2, meshnology-w12, meshnology-w16
   ```

   That writes `firmware/dist/sdr-fox-node-<env>-merged.bin`. Flash it at 0x0
   (LilyGO T3 v1.6.x / TTGO LoRa32 v2.1 shown):

   ```bash
   esptool --chip esp32 --baud 921600 write-flash 0x0 firmware/dist/sdr-fox-node-lilygo-t3-merged.bin
   ```

   LilyGO T-Beam v1.x (its CH9102 USB bridge drops out at 921600 baud here):

   ```bash
   esptool --chip esp32 --baud 460800 write-flash 0x0 firmware/dist/sdr-fox-node-tbeam-merged.bin
   ```

   Meshnology W12 (ESP32-S3 + LR2021):

   ```bash
   esptool --chip esp32s3 write-flash 0x0 firmware/dist/sdr-fox-node-meshnology-w12-merged.bin
   ```

   Meshnology W16 (LR2021 module on the W11 ESP32-S3 mini module; no screen,
   USB or Wi-Fi only; sub-GHz port specified for 868/915 MHz). Not in
   v0.1.0: build it first with `tools/make_dist.sh meshnology-w16`:

   ```bash
   esptool --chip esp32s3 write-flash 0x0 firmware/dist/sdr-fox-node-meshnology-w16-merged.bin
   ```

   Or build and flash in one step with `pio run -e <env> -t upload`.
   Supported boards: `lilygo-t3`, `tbeam`, `heltec-v2` (SX127x; the board must
   route **DIO2** to a GPIO; heltec-v2 has not been built or run here),
   `meshnology-w12` and `meshnology-w16` (LR2021), or custom SX127x pins via menuconfig. The radio is identified at boot: SX1276/77/78/79, or SX1272/73
   (860–1020 MHz only, so no 400 MHz sondes; the node warns when a client tunes
   outside the chip's range). The T-Beam and T3 builds have the on-device UI
   (OLED; T-Beam middle button, T3 BOOT). On the T-Beam the firmware switches
   the radio's supply on and the GPS's off through the AXP2101/AXP192.

2. On the phone, join Wi-Fi **`SDRFOX-xxxx`** (password `sondefox`). iOS will
   say "No Internet Connection". That's expected: the node offers no gateway,
   so cellular stays up for SondeHub and maps.

3. In SondeFox: Radio → rtl_tcp server `192.168.4.1` port `1234` (or pick
   "SDR-FOX node" from the Bonjour list). Set the sample rate to **250 kHz**
   and tune to the sonde frequency (on the LR2021, within about 15 kHz).

   **Other rtl_tcp clients (SDR++, GQRX, SDR#):** pick **250 kHz** as the
   sample rate too. They default to about 2.4 MS/s, ten times what the
   LR2021 delivers and several times what USB or Wi-Fi carry: the node then
   loses most of the stream and every frequency looks like the same noise.
   The node's screen and web page say `rate 2400k: use 250k` when that
   happens. Only about −35 to +15 kHz around the tuned frequency carries
   signal: the LR2021 listens 10 kHz below it, so that a sonde at the centre
   is not on top of the receiver's own image of its 3rd harmonic.
   The Meshnology W12 tested here is the 915 MHz build (902–928 MHz SAW):
   around 400 MHz it shows little more than noise and the radio's own
   32 MHz crystal harmonics (416 MHz, for example). The W16 has no SAW but
   is specified for 868/915 MHz; its 400 MHz sensitivity is unmeasured, but
   an RS41 next to it decodes. On the W16, also expect narrow line clusters
   at multiples of 16 MHz (the LR2021's SPI clock), such as 400.02, 416.02
   and 928.05 MHz.

4. Open `http://192.168.4.1/` for the node's status page: RSSI, SNR, AFC,
   throughput, listen mode (follow / fixed / scan) and sonde profile.

**Over a USB cable instead (ESP32-S3 boards such as the W12):** plug the node
into a USB-C iPhone or iPad, or a computer. It shows up as a wired Ethernet
adapter called "SDR-FOX node". Use rtl_tcp server `192.168.7.1` port `1234`
(or `sdrfox.local`); the web UI is at `http://192.168.7.1/`. Wi-Fi keeps
working at the same time. While the port is a network device there's no
serial console: logs are at `/api/log`. To reflash without touching the
board, press *USB serial for flashing* in the web UI (or run
`curl -X POST http://192.168.7.1/api/usb-serial`), then flash with esptool
as usual.

**Seeed SenseCAP MeshTracker X1 (nRF52840 + LR2021, no screen, no Wi-Fi):**
the X1 build lives in `firmware-nrf52/` and talks only over the USB cable.
It shows up as the same "SDR-FOX node" network adapter, at `192.168.7.1`
(`sdrfox.local`): rtl_tcp on port 1234, web page at `http://192.168.7.1/`,
250 kS/s only (tested: 60 s at 4.0 Mbit/s with no FIFO losses). Its LEDs: blue for USB (short blink every 2 s = no host,
steady = connected), green while an rtl_tcp client streams, red for a radio
problem. Like the W12, its front end is an 863–928 MHz build, so 400 MHz
sondes come through weakly at best. The X1's GPS module is kept fully off
(the node needs no position); the web page can turn it on for diagnostics.

- **Flash** (replaces Meshtastic; the build is described below):
  `make -C firmware-nrf52 flash` does the 1200-baud touch on the first
  `/dev/cu.usbmodem*` port (or `PORT=...`) and a serial DFU with
  `adafruit-nrfutil` on whichever port the bootloader comes up as
  (Meshtastic answers the touch too). From the bootloader's USB drive, copying
  `firmware-nrf52/build/sdr-fox-node-x1.uf2` onto it works as well.
- **Update later without touching it:** *Firmware update mode* on the web page
  (`curl -X POST http://192.168.7.1/api/bootloader`) restarts into the UF2
  bootloader, and so does a 10-second hold of the button (all LEDs on, then
  let go). The build also has a USB serial console (logs; a 1200-baud open
  enters serial DFU, so `make flash` works on a running node). After three
  crashes in a row the node stays in the bootloader by itself.
- **Power off:** hold the button for 3 seconds until the red LED comes on,
  then let go. The X1 detaches from USB and goes into the nRF52840's System
  OFF with the radio, GPS and LEDs off. A press of the button starts it
  again. `curl -X POST http://192.168.7.1/api/poweroff` does the same.
- **Back to Meshtastic:** flash it again with the Meshtastic web flasher
  (flasher.meshtastic.org) or its UF2 for the X1; the bootloader is not
  touched.

**On the node itself (boards with a screen and button, such as the W12):**
the BOOT button and the OLED show the links, the Wi-Fi name and password,
a QR code to join the Wi-Fi, the radio and the battery, and change the
links without a computer.

- **Tap** (under half a second) goes to the next page: HOME → WI-FI → JOIN QR →
  USB → RADIO → NODE → TRACKER (only on a node that decodes sondes by
  itself; it shows the decoder, the last sonde, the upload and the GPS).
- **Hold** about a second and let go: it opens the menu for that page (on
  HOME and TRACKER, which have none, it turns the screen off). Row 2
  of the screen says what letting go will do before you do. In a menu a tap
  moves and a hold selects.
- Wi-Fi on/off, channel and a **new random password** apply at once; the USB
  port mode and the front end apply at the next restart.
- Nothing that drops a link, restarts or changes the password happens
  without a tap on its last screen, and the node refuses a setting that
  would leave it with no network link.
- **Locked out?** Hold the button for about 12 s, let go, then hold about
  1 s: Wi-Fi comes back on (and the USB port goes back to network mode at the
  next restart). Holding BOOT while resetting is still ROM download mode.

The default password `sondefox` is the same on every node: the WI-FI page
flags it; change it there in five presses. Details: [docs/UI.md](docs/UI.md).

## Layout

| Path | What |
|---|---|
| `foxcore/` | Portable C core: rtl_tcp protocol, ISR-safe edge ring, FSK resynthesizer, duty-cycle AFC, RSSI floor tracker, IQ resampler/converter, bit re-clocking |
| `firmware/` | ESP-IDF 5.5 app: SX127x and LR2021 front ends, test generators, sample engine (core 1), rtl_tcp server, Wi-Fi AP + mDNS, USB network device, web UI, NVS settings, on-device UI (button + OLED; its state machine, screens and settings rules are portable C); `components/qrcodegen` is the vendored QR encoder |
| `firmware-nrf52/` | Bare-metal nRF52840 app for the Seeed MeshTracker X1: LR2021 reader (timer + SPIM3 DMA), pass-through IQ conversion, TinyUSB CDC-NCM + lwIP (DHCP server, mDNS, rtl_tcp, web UI), flash settings, LEDs/button; `host_test/` runs its network side on a desktop. Third-party sources are fetched at pinned commits (`firmware-nrf52/tools/fetch_deps.sh`), not vendored |
| `host/` | Same core on a desktop: unit tests (including the on-device UI: golden screens, exhaustive gesture search, monkey), `uisim` (the UI on a desktop), `foxsim render` (recording → SX127x model → resynth → file) and `foxsim serve` (looped recording behind an rtl_tcp server, for testing clients without hardware) |
| `tools/` | `rtltcp_probe.py` (rtl_tcp client: throughput, measured rate, capture), `verify_offline.sh` (decode check against [libsonde](https://github.com/SondeFox/libsonde)), `ui_probe.py` (drive and capture the on-device UI over HTTP), `qr_decode_check.py`, `bdf2c.py` (font converter), `make_dist.sh` (build an env and merge it into one flashable image) |
| `docs/` | Architecture, validation, on-device UI specification (`UI.md`), tracker mode (`TRACKER.md`), SondeHub upload (`SONDEHUB.md`) |

## Building

Firmware (ESP-IDF 5.5, esp32):

```bash
cd firmware && pio run -e lilygo-t3
```

This needs PlatformIO Core ≥ 6.2; `platformio.ini` pins the pioarduino
`espressif32` platform 55.03.311 (ESP-IDF 5.5.5), the version tested.
Plain ESP-IDF 5.5 also works:

```bash
cd firmware && idf.py set-target esp32 && idf.py -DFOXNODE_BOARD=LILYGO_T3 build
cd firmware && idf.py set-target esp32s3 && idf.py -DFOXNODE_BOARD=MESHNOLOGY_W12 build
cd firmware && idf.py set-target esp32s3 && idf.py -DFOXNODE_BOARD=MESHNOLOGY_W16 build
```

Firmware for the Seeed MeshTracker X1 (nRF52840, bare metal; needs
`arm-none-eabi-gcc` 12 or later with binutils ≥ 2.39 (PlatformIO's GCC 12.3
is picked up automatically), and `pip install adafruit-nrfutil pyserial` for
the DFU package and flashing):

```bash
make -C firmware-nrf52 deps   # TinyUSB, lwIP, nrfx, CMSIS headers at pinned commits
make -C firmware-nrf52        # build/sdr-fox-node-x1.{hex,uf2,zip}
make -C firmware-nrf52/host_test test   # its network side on the desktop
```

Host tools and tests (any C11 compiler):

```bash
make -C host test
```

Try a client against the simulator (needs a recording, e.g. from SondeFox's test data):

```bash
host/build/foxsim serve --in dfm_real_iq250k_i16.bin --fmt cs16 --in-rate 250000 --rf-center 405800000 --afc
```

Then point SondeFox (or `tools/rtltcp_probe.py`) at the computer's IP, port
1234, tuned to 405.80119 MHz.

## Radio-less test modes

On the web UI, *Front end → Test generator* (then reboot) streams synthetic
FSK through either engine path. Use it to check the Wi-Fi link, the client
setup and throughput before involving RF.

## Licence

Apache-2.0: [`LICENSE`](LICENSE), [`NOTICE`](NOTICE). Earlier versions,
including release v0.1.0, were published under MIT OR Apache-2.0 and remain
available under those terms. Contributions are accepted under Apache-2.0, as
section 5 of the licence provides.

rtl_tcp is implemented from the documented wire protocol, with no GPL code.
The LR2021 raw-IQ facts come from the MIT-licensed lr2021-sdr and SoapyLR20xx
documentation.

Exceptions: the QR code generator vendored in
`firmware/components/qrcodegen/` (`qrcodegen.c`, `qrcodegen.h`) is MIT
(Copyright Project Nayuki, see its `LICENSE`); `firmware/main/fonts/` are
generated from the public-domain X.Org misc-misc fonts (see
`fonts/COPYING`); `firmware-nrf52/src/usbnet.c` and `usb_desc.c` contain
portions adapted from TinyUSB examples and carry their MIT notices. Where
facts and third-party material come from: [PROVENANCE.md](PROVENANCE.md).
