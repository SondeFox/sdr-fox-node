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

libsonde is not in this repository. It is SondeFox's decoder core, published
at <https://github.com/SondeFox/libsonde> under the Apache License 2.0; the
uploader library for [SondeHub upload](SONDEHUB.md) and the GPS is
<https://github.com/SondeFox/libsonde_app>, under the same licence. Put both
beside this repository and the build finds them:

```bash
git clone https://github.com/SondeFox/libsonde ../libsonde
git clone https://github.com/SondeFox/libsonde_app ../libsonde_app
```

(run in this repository's top directory). The build looks for libsonde in
this order:

1. `-DFOXNODE_LIBSONDE_DIR=/path/to/libsonde`
2. the environment variable `FOXNODE_LIBSONDE_DIR` (for PlatformIO:
   `FOXNODE_LIBSONDE_DIR=... pio run -e meshnology-w16`)
3. a libsonde checkout beside this repository (`../libsonde`)
4. a SondeFox checkout beside this repository
   (`../SondeFox/native/libsonde`)

`libsonde_app` is looked for beside whichever libsonde was found, under that
name.

`-DFOXNODE_LIBSONDE_DIR=` (empty) leaves the decoder out even when a checkout
is there. The configure output says which it is ("Tracker mode: ...").

Without libsonde the firmware builds as before; `/api/tracker`
then answers `{"built":false}`. With it, on a front end that gives no IQ
(SX127x), the answer is `{"built":true,"running":false,"no_iq":true}`. The decoder adds about 160 KB to the image
(1.15 MB of the 1.5 MB app partition on the W16; 1.19 MB with the iMet and
SRS-C50 lanes).
`-DFOXNODE_STAGE_PROFILE=1` adds libsonde's per-stage cycle counters to the
status (`stage_cycles`).

## Web page

The node's page (`http://192.168.7.1/` over USB, `http://192.168.4.1/` on its
Wi-Fi) has a Tracker section when the firmware has the decoder:

- the state (decoding, paused for an SDR client, off, nothing to decode), the
  frequencies of each tune with the ones decoding in green, the decoder's load
  on its core, and the input lost to overload, with a warning while it
  happens;
- the sondes heard: serial, type, frequency, frame, age, position, altitude,
  climb, speed, temperature, humidity, pressure, battery, satellites;
- every setting of the table below, a button that forgets the sondes and
  zeroes the counters, and "Decode a recording", which uploads an IQ file to
  the replay endpoint and shows the result.

Amateur balloon payloads appear in the same list as the sondes, under the
first 15 characters of their callsign (the upload uses the whole of it).
They are listened for on the frequencies of the list like
everything else (a Horus payload on 434.2 MHz needs 434.2 in the list): the
Horus lane finds its tones within about 4 kHz of a listed frequency, the RTTY
lane within about 10 kHz. A Horus v1 or v2 payload sends a number, not a
callsign; until the list of names is loaded (see
[SONDEHUB.md](SONDEHUB.md), "Amateur payloads") it shows as
`HORUSV1-<number>` or `HORUSV2-<number>`.

With more than one tune in the list, a payload is heard only when a whole
packet falls inside one stay on its frequency. A Horus packet lasts 1.8 s
(v1), 2.6 s (v2, short v3) and up to 10 s (the longest v3), and payloads
send one every few seconds at best, so the default `dwell_ms` of 2500 misses
nearly all of them: set it to 15000 or more, and expect the other tunes to
go unheard for that long in turn. A single tune has no such limit.

The page polls `/api/tracker` once a second. Settings changed elsewhere show
up in the form unless it has unsaved edits.

## On the display

Boards with a display (the W12 among those that decode) have a TRACKER page
at the end of the page round, after NODE, whenever the firmware decodes on
the board. It is read-only; a hold on it turns the screen off, as on HOME.

```
TRACKER    WU     79%
tap:next hold:scr off
decoding 404.0000 MHz     state, and the frequency (or "3 freqs")
1234 frames  load 35%     frames decoded, the decoder's share of its core
X1234567         RS41     the sonde heard last
12345 m       3 s ago     its altitude, and how long ago
uploaded 120   wait 2     SondeHub upload, or why it is not uploading
GPS fix        7 sats     the GPS; on a board without one, the clock
```

Amateur payloads show under their callsign with `Horus v2` or `RTTY` as the
type. An overload replaces the frames row with `OVERLOAD: input lost`,
inverted. The page changes at most twice a second, and not at all while a
recording is decoded flat out (the decoder then has the core to itself). The
exact rows for every state are in [UI.md](UI.md), section 6.8.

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
| `afsk` | iMet-1/iMet-4 and SRS-C50 decoders; only when the libsonde linked in has them (`has_afsk` in the status), otherwise only 0 is accepted | 0 |
| `horus` | Horus Binary v1, v2 and v3 (amateur balloons; 100 baud 4FSK); only when the libsonde linked in has the lane (`has_amateur`) | 0 |
| `rtty` | the openSTRATOkit tracker's RTTY (300 baud, 610 Hz shift); likewise | 0 |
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

A field with a bad or over-long value, or a broken %-escape, fails the whole
request (400, nothing applied). In the status, `stats.task_cpu`, `core0_load` and `core1_load` are
fractions over the last second or so, `stats.shedding` is true while the
radio's input is being dropped, and `dropped_samples / rate_hz` is the signal lost so far.

`POST /api/tracker/replay?fmt=cs16|cu8&lo=<Hz>[&rate=250000][&loops=1][&pace=1]`
with a recording as the body (up to about 6 MB, held in PSRAM; less when
many frequencies or the Horus and RTTY lanes need the memory themselves, and
the node then answers 507) decodes it
instead of the radio: flat out by default, which measures how much signal one
core decodes per second, or paced like the radio with `pace=1`. The result is
under `replay` in the status. `?stop=1` ends one and frees the recording.
A recording is decoded with the tracker's settings: the tracker must be
enabled, with a decoder on and a frequency within half the sample rate of
`lo`; otherwise `replay.state` is `no-frequency-in-span`.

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

## Measured limits

### W12, after the speed pass of 2026-12-03

One frequency, cycles of the 240 MHz processor per input sample at 250 kS/s
(960 is a whole core), from libsonde's stage counters while a recording with
an RS41 in it is decoded flat out:

| decoders on | before | after | of a core |
|---|---|---|---|
| RS41 | 216 | 182 | 19% |
| RS41 + Horus | 300 | 230 | 24% |
| RS41 + RTTY | 512 | 332 | 35% |
| RS41 + DFM, M10/M20 | 434 | 358 | 37% |
| RS41 + DFM, M10/M20 + iMet, C50 | not measured | 405 | 42% |
| everything | 869 | 633 | 66% |

By part, after: mixer and decimator 32 to 45, channel filter 42 to 46,
discriminator 38, RS41 65, DFM and M10/M20 about 160 (101 in the
matched-filter lanes), iMet and C50 about 50, Horus 38 to 49, RTTY 139 to 154
while it searches and 117 once locked on a signal of its own.

Listening live with no sonde on the air the decoder task took 21% of its core
with RS41 alone, 23% with Horus added, 26% with RTTY added, 43% with every
radiosonde decoder and 52% with everything.

Where the gain came from:

- **The processor's caches** (`sdkconfig.defaults.esp32s3`): a 32 KB
  instruction cache (was 16 KB) takes about a tenth off, for 16 KB of
  internal RAM; 64-byte data cache lines take 3% and cost nothing. A 64 KB
  data cache would take another 5 to 9% for 32 KB of RAM: everything on came
  to 719 with it against 753 without, before the library work below. Not
  taken; `CONFIG_ESP32S3_DATA_CACHE_64KB` is there for a board that can
  spare the RAM.
- **libsonde's Horus and RTTY receivers** were reworked with their output
  unchanged: Horus from 60 to 38, RTTY from 252 to 139 while searching and
  from 175 to 117 locked.
- The decoder reads the radio's samples in place instead of copying them
  first: 8 KB of internal RAM back, no measurable change in load.

All of this was measured on one W12 with recordings and with a quiet band;
the W16 runs the same settings and was not measured again.

### W16, before that pass (250 kS/s, ESP32-S3 at 240 MHz)

Live, one RS41 at 404.000 MHz, decoder task on core 0:

| configuration | frames decoded | decoder task | 
|---|---|---|
| RS41 only, 1 chain | 30 of 30 | 19% of the core |
| RS41 only, 4 chains | 80 of 80 | 87% |
| RS41 only, 5 chains | about 1 in 3 | saturated |
| RS41 + DFM + M10/M20, 1 chain | 30 of 30 | 42% |
| RS41 + DFM + M10/M20, 2 chains | 40 of 40 | 87% |
| RS41 + iMet/C50, 1 chain | 15 of 15 | 27% |
| iMet/C50 only, 1 chain (no such sonde on air) | none to decode | 21% |
| everything, 1 chain | 15 of 15 | 47% |
| RS41 + iMet/C50, 3 chains | 30 of 30 | 92% |
| everything, 2 chains | 16 of 30 | saturated |

- So one core carries four RS41-only frequencies at once, or two with RS41,
  DFM and M10/M20 on. The iMet and SRS-C50 lanes add 6 to 7% of the core per
  chain (64 cycles per input sample on top of 196 for RS41 alone), which
  takes two chains with every decoder on past what the core carries. Those
  figures are from a libsonde with the lanes that was not yet committed, with
  no iMet or C50 signal: their cost, not their decoding, is what was
  measured. Past the limit the decoder falls behind; the tracker then drops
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

- iMet and SRS-C50 are in libsonde from its AFSK port on, Horus Binary and
  openSTRATOkit RTTY from its amateur port on (the `horus` and `rtty`
  settings). None of the four has decoded a real signal on the node. Horus
  and RTTY have decoded synthetic recordings on a W12, every time once
  libsonde's tone-lock fix of 2026-12-02 was in
  ([SONDEHUB.md](SONDEHUB.md), "Amateur payloads on a W12"). What they cost
  is in "Measured limits" above. The RTTY lane keeps a quarter of a megabyte of
  PSRAM per frequency. iMet serials and the date of an
  amateur payload's time need the node's clock: it is set from a time server
  over the uplink or from GPS ([SONDEHUB.md](SONDEHUB.md)); until then iMet
  frames show without a serial and amateur frames without a date.
- A telemetry feed other than polling the status and the SondeHub upload
  ([SONDEHUB.md](SONDEHUB.md), not yet run against the real service).
- Decoding on both cores.
- Any SX127x board (no IQ) and the nRF52840 port.
- An overload guard that refuses a fifth chain rather than shedding input.
