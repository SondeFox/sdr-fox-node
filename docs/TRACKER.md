<!-- SPDX-License-Identifier: MIT OR Apache-2.0 -->
# Tracker mode: decoding on the node

With no rtl_tcp client connected, a node with a native-IQ front end (LR2021)
can decode radiosondes itself. The decoder is libsonde, SondeFox's decoder
core, in its embedded numeric profile. A client on port 1234 always wins: the
tracker stops the moment one connects and resumes when it leaves.

Status of this document: measured on a Meshnology W16 (ESP32-S3R8, LR2021) on
2026-12-01/02 with one RS41 on the bench and with recordings. Nothing here
has been measured on a W12, a classic ESP32, or with a weak signal.

## Build

libsonde is not in this repository and has its own licence. The build looks
for it in this order:

1. `-DFOXNODE_LIBSONDE_DIR=/path/to/SondeFox/native/libsonde`
2. the environment variable `FOXNODE_LIBSONDE_DIR` (for PlatformIO:
   `FOXNODE_LIBSONDE_DIR=... pio run -e meshnology-w16`)
3. a SondeFox checkout beside this repository (`../SondeFox`)

`-DFOXNODE_LIBSONDE_DIR=` (empty) leaves the decoder out even when a checkout
is there. The configure output says which it is ("Tracker mode: ...").

Without libsonde the firmware builds as before; `/api/tracker`
then answers `{"built":false}`. The decoder adds about 160 KB to the image
(1.15 MB of the 1.5 MB app partition on the W16).
`-DFOXNODE_STAGE_PROFILE=1` adds libsonde's per-stage cycle counters to the
status (`stage_cycles`).

## HTTP API

`GET /api/tracker` returns the configuration, the frequency groups and their
chains, decoder load, and the sondes heard (serial, type, frame, position,
PTU, age).

`POST /api/tracker` takes form fields; all are applied together and saved:

| field | meaning | default |
|---|---|---|
| `enabled` | decode while no client is connected | 0 |
| `freqs` | up to 8 frequencies, comma-separated, Hz or MHz (`404.000`) | none |
| `rs41` | Vaisala RS41 decoder | 1 |
| `others` | DFM, M10 and M20 decoders | 1 |
| `span_hz` | frequencies this close together share one tune and decode at the same time | 100000 |
| `dwell_ms` | time on each group when the list needs more than one tune | 2500 |
| `bw_hz` | channel filter, total width | 25000 |
| `core` | core of the decoder task (0: network core, 1: radio core) | 0 |
| `demod_96k` | libsonde's ~96 kS/s demodulator instead of ~50 kS/s | 0 |
| `dc_notch` | libsonde's in-channel DC notch | 0 |
| `repeat` | test aid: decode the first frequency on N chains at once | 0 |
| `clear=1` | forget the sondes heard, zero the counters | |

```sh
curl -X POST --data "enabled=1&freqs=404.000" http://192.168.7.1/api/tracker
curl http://192.168.7.1/api/tracker
```

`POST /api/tracker/replay?fmt=cs16|cu8&lo=<Hz>[&rate=250000][&loops=1][&pace=1]`
with a recording as the body (up to about 6 MB, held in PSRAM) decodes it
instead of the radio: flat out by default, which measures how much signal one
core decodes per second, or paced like the radio with `pace=1`. The result is
under `replay` in the status. `?stop=1` ends one and frees the recording.

## How it works

- The engine (core 1) keeps reading the radio. With no client and a tracker
  frequency set, it tunes where the tracker asks and hands the raw int16 IQ to
  `tracker_push_iq()` instead of converting it to cu8.
- The tracker sorts its frequencies into groups that fit `span_hz`. Each
  group is one tune of the radio and one libsonde context with one chain per
  frequency. Contexts are kept while the radio is elsewhere, so RS41
  calibration and DFM serial assembly survive the hops.
- A decoder task takes the samples from a 262 ms ring in PSRAM and pushes
  them into the active group's context, synchronously.
- libsonde's memory (operator new) goes to PSRAM except for objects under
  512 bytes: about 195 KB of PSRAM and 1 KB of internal RAM per RS41 chain.

## Measured limits (W16, 250 kS/s, ESP32-S3 at 240 MHz)

Live, one RS41 at 404.000 MHz, decoder task on core 0:

| configuration | frames decoded | decoder task | 
|---|---|---|
| RS41 only, 1 chain | 30 of 30 | 19% of the core |
| RS41 only, 4 chains | 80 of 80 | 87% |
| RS41 only, 5 chains | about 1 in 3 | saturated |
| RS41 + DFM + M10/M20, 1 chain | 30 of 30 | 42% |
| RS41 + DFM + M10/M20, 2 chains | 40 of 40 | 87% |

- So one core carries four RS41-only frequencies at once, or two with every
  decoder on. Past that the decoder falls behind; the tracker then drops
  input in whole stretches (`overruns`, `dropped_samples`), and frames are
  lost.
- Core 1 runs at 46 to 48% with the radio's reader and the engine, whatever
  the tracker does. Only one core decodes today.
- A noise-only chain costs about as much as one with a sonde on it.
- A real DFM recording (libsonde's `dfm_real_iq250k_i16.bin`) decodes on the
  node. M10 and M20 have not been tried: there is no recording.
- Span of one tune: the bench RS41 (strong, -4 dBFS) decoded 12 of 12 frames
  placed anywhere from 10 to 90 kHz from the LO. The radio's filter falls
  away from the LO (noise floor -1 dB at about 35 kHz, -3 dB at 55 kHz, -10
  dB at 85 kHz), so a weak sonde far from the LO will lose margin; how much is
  not measured.
- Hops: a retune costs about 80 ms of signal. With the strong sonde on the
  bench the LR2021's front-end calibration failed on the first try at some
  frequencies (402.49 and 403.0 MHz) and each failure cost another 500 ms.
- SDR priority: with an rtl_tcp client connected the tracker reported
  `sdr-client` and decoded nothing, the client's 8 s stream decoded normally
  on a desktop, and decoding resumed by itself after the client left. The
  return from a client's manual gain to the node's own setting is in the code
  but was not exercised (the test client used automatic gain).

## Not done

- iMet, C50, Horus and RTTY: SondeFox decodes these in Kotlin, not libsonde.
- SondeHub upload; a telemetry feed other than polling the status.
- Decoding on both cores.
- Any SX127x board (no IQ) and the nRF52840 port.
- An overload guard that refuses a fifth chain rather than shedding input.
