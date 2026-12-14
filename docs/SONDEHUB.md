<!-- SPDX-License-Identifier: Apache-2.0 -->
# SondeHub upload from the node

A node in [tracker mode](TRACKER.md) can send the sondes it decodes to
[SondeHub](https://sondehub.org), as the SondeFox apps do. Three things were
added for it: the uploader, a Wi-Fi client ("uplink") so the node has a route
to the internet, and a reader for a GPS module on boards that have one.

Status of this document: written 2026-12-02 from one Meshnology W16 on a
bench. What was tested and what was not is at the end. **Nothing has been
uploaded to the real SondeHub**, and the firmware as it builds by default
cannot upload to it (see "Before a first real upload").

## The same uploader as the apps

What is uploaded, and what is held back, is not decided by this firmware. It
links SondeFox's own uploader library, `libsonde_app`, unmodified. The build
looks for it beside libsonde: a checkout of its own next to a libsonde
checkout, or `native/libsonde_app` in a SondeFox checkout. That library is the C++
port of the phone apps' upload path and is checked byte for byte against
vectors exported from the apps' own code. It supplies:

- the gate (checksum, confirmed serial, complete position, plausible times,
  callsign set, upload switched on),
- the plausibility check on each sonde's track, duplicate suppression and the
  hold on short DFM batches,
- the JSON of a telemetry entry and of the station record, with the apps'
  number and time formats,
- the queue (live data only: nothing older than 120 s is sent), the 15 s
  bundle cadence, and what to do with each answer (200, 202, 429, errors),
- the station-record triggers.

The node's part ([`sondehub.cpp`](../firmware/main/sondehub.cpp)) is wiring:
frames from the tracker in, HTTP requests out, settings and status. The
sequence of calls is the one the library documents for a device.

Requests are the apps' requests: `PUT /sondes/telemetry` with
`Content-Encoding: gzip`, `Content-Type: application/json`, a `Date` header
and `User-Agent: <name>/<version> (<board>)`; `PUT /listeners` for the
station record, uncompressed and without `Date`. Amateur balloon payloads go
to a second address, `PUT /amateur/telemetry`: see "Amateur payloads" below.

Where the node differs from a phone:

| | Phone apps | Node |
|---|---|---|
| `software_name` | `SondeFox` | whatever the build was given with `-DFOXNODE_SONDEHUB_NAME=...`; there is no default, and without one the node does not upload |
| `software_version` | the app's release | the release tag the build was made from, exactly (`vX.Y.Z`, clean tree, clean libsonde and libsonde_app checkouts); any other build has none and does not upload |
| `uploader_radio` | a setting, empty by default | a setting, `<board> (sdr-fox-node)` by default |
| `snr` | sent when the app measured it | never sent: the node measures none |
| gzip | compressed | a valid gzip member with stored (uncompressed) blocks |
| failed requests | retried until the frames are 120 s old | the library's device policy, as SondeHub's API asks: 4xx dropped, 5xx and network errors retried up to 5 times with back-off |
| station position | the phone's GPS, or typed in | typed in, or a GPS module on the board |
| iMet-1, SRS-C50 | decoded in the app | decoded by libsonde on the node; the node maps their types itself, and the library uploads iMet-1/iMet-4 only |

## Build

Like libsonde, libsonde_app is not in this repository. It is found beside
libsonde (`FOXNODE_LIBSONDE_DIR/../libsonde_app`), so the two checkouts next
to this repository that [TRACKER.md](TRACKER.md#build) asks for are enough.
The configure output says which it is
("SondeHub upload: ..."). Without it the firmware builds with stubs and
`/api/sondehub` answers `{"built":false}`.

| CMake option | Effect |
|---|---|
| `-DFOXNODE_SONDEHUB_NAME=name` | the `software_name` sent. Without it the firmware does everything but upload (state `no-agreed-name`) |
| `-DFOXNODE_SONDEHUB_VERSION=X.Y.Z` | the `software_version`, for a source tree with no git (a tarball). In a git checkout the version is decided at every build by [`tools/sondehub_version.py`](../firmware/tools/sondehub_version.py): it is the tag when the node's tree is exactly a release tag (`git describe` gives `vX.Y.Z` with nothing after it, nothing uncommitted) and the libsonde and libsonde_app directories built in have no uncommitted or untracked file in their checkouts. Otherwise there is none: state `no-release-version`, no upload |
| `-DFOXNODE_SONDEHUB_TYPES=RS41,DFM` | the types this build may upload, by the library's names (the amateur ones are `HORUS_V1`, `HORUS_V2`, `HORUS_V3`, `OPENSTRATOKIT`); it can only narrow the library's own sets. Default: all of them |
| `-DFOXNODE_SONDEHUB_MOCK=host:port` | a **test build**: uploads go by plain HTTP to that stand-in server and nowhere else, under a placeholder name and version; the clock may be set by hand, frames decoded from a recording are accepted, and `POST /api/sondehub/vectors` is there |

Every other build talks HTTPS to `api.v2.sondehub.org` only; the address is
not a setting. The configure output says when a build will not upload.

The switches are bound to the server they were set for. Settings saved by a
test build do not switch a normal build on, or the other way round: at boot
upload, the upload of amateur payloads, the station record, GPS and the
typed-in position start off again, and the texts (callsign, radio, antenna)
stay.

The image no longer fits the 1.5 MB app partition of ESP-IDF's
"single app (large)" table, so the firmware now has its own
[`partitions.csv`](../firmware/partitions.csv) with a 3 MB app. The ESP32-S3
boards use [`partitions-s3.csv`](../firmware/partitions-s3.csv), which is the
same with a larger partition for the record. NVS has not moved: a node keeps its settings when the partition table (at 0x8000) and
the app (at 0x10000) are written. A merged image written from 0x0 erases
the settings, as it always did.

On the ESP32-S3 boards mbedTLS now allocates through the firmware
(`tls_calloc` in `main.c`: PSRAM for its buffers, internal RAM for small
pieces and as the fallback) and the certificate bundle is ESP-IDF's "common"
set (`sdkconfig.defaults.esp32s3`). A build directory configured before this
change keeps its old `sdkconfig`: delete it or set
`CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC`,
`CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_CMN` and
`CONFIG_PARTITION_TABLE_CUSTOM` there.

## Settings (web page, or the API)

"SondeHub upload" on the node's page, or `GET`/`POST /api/sondehub`:

| field | meaning | default |
|---|---|---|
| `upload` | send telemetry; refused without a callsign | 0 |
| `listener` | also send the station record, which puts the station on SondeHub's map | 0 |
| `callsign` | required, public | empty |
| `antenna`, `radio` | as SondeHub shows them | `403 MHz whip`, `<board> (sdr-fox-node)` |
| `email` | contact for SondeHub's admins | empty (sent as `none@none.com`, as the apps do) |
| `lat`, `lon`, `alt` | the station's own position, typed in; empty `lat` and `lon` remove it | none |
| `gps` | take position and time from the board's GPS instead (boards with one) | 0 |
| `amateur` | with `upload`: also send amateur balloon payloads, to SondeHub's Amateur service | 0 |

A position, typed in or from GPS, is sent with every telemetry entry
(`uploader_position`) and in the station record, and is public. With no
position the entries carry none and no station record is sent.

`GET /api/sondehub` also reports the state (`off`, `no-callsign`, `no-clock`,
`no-uplink`, `ready`, `backoff`, or `no-agreed-name` / `no-release-version`
for a build that may not upload), the server and identity in use, the clock
and its source, the queue, counters, the last answer, and how many frames
were held back for which reason. `GET /api/sondehub/last` returns the JSON
of the last bundle of radiosondes as it was before gzip, and
`GET /api/sondehub/last?api=amateur` that of the last bundle of amateur
payloads. `apis` in the status has the counters and the last answer of each
of the two services.

`POST /api/sondehub` with `test=1` ("Test the connection" on the page) tries
the way to the server: it connects, completes the TLS handshake with the
server's certificate checked, and disconnects. No request is made and nothing
is sent. The result is under `link_test`. It works in a build that may not
upload.

Switching upload off, or the upload of amateur payloads off, discards what
was waiting to be sent, radiosonde frames included in both cases (the
library's queue is emptied as a whole). A wait a server had asked for (a 429,
or the back-off after an error) is kept across that. When a setting changes
while a flush is under way, the request that is out finishes and no further
one is started on the old settings.

Nothing is uploaded:

- while `upload` is off or there is no callsign;
- while the node does not know the time (frames are then held back as
  `no_receive_time`);
- from a recording (`POST /api/tracker/replay`): those frames are marked and
  the library refuses them (`synthetic_frame`), and the decoder is reset
  after a replay so live frames do not start from the recording's state;
- while an rtl_tcp client has the radio (the tracker decodes nothing then).

## Recording entries for SondeHub's check

SondeHub checks a new uploader's output before it admits it, and asks for
at least 30 minutes of the JSON it would send, per sonde type. The node can
keep that JSON: "Record for SondeHub's check" on the page, or
`GET`/`POST /api/sondehub/record`.

What is recorded is what an upload would send, built the same way. A second
copy of the library's upload queue gets every decoded frame, as if `upload`
were on. Amateur payloads go to it too, as if `amateur` were on. It is
flushed on the same 15 s cadence, so the library's gate, duplicate filter,
send-time checks and DFM grouping decide what is in a bundle, and
`write_batch` writes it. Each bundle is then split into its entries, and
every entry goes to its sonde's record, keyed by `serial` (by
`payload_callsign` for an amateur payload). Nothing is sent. Recording works
with upload off, without an uplink, and in a build that may not upload.
What it needs:

- **The time.** Without a clock the gate holds every frame back
  (`no_receive_time`), as for an upload.
- **A callsign.** Without a valid one, entries carry `N0CALL`, and the
  status says so (`callsign_placeholder`).
- **A software name and version.** A build without an agreed name (every
  build so far) writes `SondeFox-Node` and the tree's `git describe`
  (`0.1.0-10-gc5a8423-dirty`), and the status says so
  (`identity_placeholder`). Hand SondeHub a record made by a build with the
  name agreed with them, or tell them the name is a stand-in.

Like an upload, the record holds the station's position (`uploader_position`)
when one is set, and the sonde's own positions. Treat a downloaded file as
being as public as an upload would be.

**Storage.** Entries are staged in PSRAM and written to the `sondelog`
partition (SPIFFS, made at the first start after the partition table is
written). Each sonde gets one file of JSON lines, `<serial>.ndj`. The
partition is 4 MB on the ESP32-S3 boards (`partitions-s3.csv`) and 960 KB on
the 4 MB ESP32 boards (`partitions.csv`). An RS41 entry is about 500 bytes,
so 30 minutes of one RS41 is about 0.9 MB. A record stops growing at
`max_kb`, or when the partition is 90% full. Entries staged and not yet
written are lost if the power goes.

**Flash writes cost radio.** While the flash is written, both cores stop
running code from flash, and the LR2021's FIFO can overflow. Measured on the
W16 on 2026-12-14 (250 kS/s, a strong RS41 on the bench, `save_s` 60):

- a write of 0.5-25 KB took 50-310 ms;
- nearly every write overflowed the FIFO about once, small writes too, so
  the cost is per write, not per byte;
- about one write in three also lost 1-3 sonde frames;
- the first start after a new partition table formats the partition: 5.4 s
  for 4 MB, with 87 overflows, once.

So the stages are written in batches, and the default interval is long:

- every `save_s` seconds;
- when a stage reaches 128 KB;
- when a sonde has not been heard for 30 s (after a flight, or when it went
  out of range);
- on request (`save=1`);
- when recording is switched off.

A longer `save_s` means fewer writes, and so fewer lost frames, but more
to lose if the power goes. A stage holds 160 KB, about five minutes of one
RS41, and is written out at 128 KB whatever `save_s` says.

| field | meaning | default |
|---|---|---|
| `enabled` | record (saved; survives a restart) | 0 |
| `max_kb` | a sonde's record stops at this size (8-16384) | 1536 |
| `save_s` | write the stages to flash this often (5-3600 s) | 300 |
| `save=1` | write the stages now | |
| `delete=<serial>` | delete one sonde's record | |
| `clear=1` | delete the whole record | |

`GET /api/sondehub/record` returns the settings, the identity used, the
partition's size and use, counters (frames offered and taken, bundles,
entries, flash writes and their duration, write errors), and one line per
sonde: entries, bytes, how many are not yet in flash, the first and last
`datetime`, and whether the record is full or lost entries.
`GET /api/sondehub/record/data?key=<serial>` returns a sonde's record as a
JSON array, the form of a `PUT /sondes/telemetry` body (`/amateur/telemetry`
for an amateur payload). Add `&download=1` to get it as a file,
`sondehub-<serial>.json`.

An RS41's `datetime` is GPS time, about 18 s ahead of UTC. libsonde sends it
unconverted because SondeHub's validation notes ask for that, so in the
record `datetime` runs about 16 s ahead of `time_received`.

## Amateur payloads: the second service

SondeHub keeps amateur high-altitude balloons apart from radiosondes: another
site (amateur.sondehub.org), another address for uploads
(`PUT /amateur/telemetry`) and another format (`payload_callsign` and
`modulation` instead of manufacturer, type and serial). The node sends there
what its Horus Binary and RTTY lanes decode ([TRACKER.md](TRACKER.md),
`horus` and `rtty`), when `amateur` is on as well as `upload`. It is off by
default, and amateur frames are then not offered to the uploader at all
(`amateur_upload_off` among the reasons held back).

The split is the library's, as in the apps: it never puts the two kinds in
one request, tells the node which address each request goes to, and keeps
duplicates, a 429 and the retry back-off apart per service. One 15 s flush
makes at most two requests. The same headers, gzip, identity and station
position are used; there is no second station record (the apps have none).

What the library insists on for these, as the apps do:

- The entry of a Horus v3 or RTTY frame is built from its checksummed
  original, decoded again when the request is written. A Horus v3 packet
  marked as relayed, the RTTY default callsign `N0CALL`, an RTTY sentence
  with fewer than four satellites, and a frame without position, altitude or
  time are not sent.
- A Horus v1 or v2 payload sends a number. Its callsign comes from the list
  the Horus project publishes, and a number the list does not name is not
  sent. The node fetches that list as the apps do: one pinned revision
  (`payload_id_list.txt` of projecthorus/horusdemodlib at commit `8cc43de`,
  11,793 bytes), from raw.githubusercontent.com over the uplink, only once
  `upload` and `amateur` are both on and the Horus lane is listening, and it
  is used only if its SHA-256 is the expected one. It is kept in memory, so
  it is fetched once per boot; after a failure the next try is 10 minutes
  later. A test build fetches it the same way (besides the time server, it
  is the one connection such a build makes beyond its stand-in server). The
  list is as old as that
  revision: a payload number assigned since then is not sent.
- A callsign longer than 23 characters is not sent (the apps can send up to
  64).

Not the apps' behaviour: the apps upload amateur payloads whenever upload is
on; the node asks separately. The apps listen for them at the SDR's centre
only; the node on every listed frequency.

An uploader library from before it had the Amateur service builds too; the
node then uploads radiosondes only and `has_amateur` is false. It is false
as well, and the switch is not offered, in a build whose
`-DFOXNODE_SONDEHUB_TYPES` names no amateur type.

## The uplink

The node is normally only an access point and a USB network device, with no
route to the internet. "Internet uplink" on the page (`GET`/`POST
/api/uplink`: `enabled`, `ssid`, `pass`, `pass_clear=1`) makes it also join
a Wi-Fi network. ESP32-S3 boards only.

- The access point keeps running, on the joined network's channel while
  connected: phones on the node's Wi-Fi see one channel change.
- Reconnects are spaced out (1 s, then 5, 10, 20 ... up to 5 minutes; a
  minute or more after a wrong-password failure), because each attempt scans
  and takes the radio off the access point's channel. No attempt is made
  while an rtl_tcp client streams over Wi-Fi.
- The password is stored on the node (NVS is not encrypted) and is never
  returned by the API, shown or logged.
- A network that uses 192.168.4.x or 192.168.7.x, the node's own ranges, or
  that contains them, is left again at once (`address-conflict`) and looked
  at again every 5 minutes.
- While an rtl_tcp client streams over the node's Wi-Fi the uplink is not
  joined (`deferred`): the attempt would interrupt the stream.
- The web page and the rtl_tcp stream answer only on the node's own two
  addresses (192.168.4.1 on its access point, 192.168.7.1 over USB). While
  the uplink is on, connections that arrive any other way are refused: the
  page has no login.
- The clock comes from `pool.ntp.org` (SNTP) once the uplink has an
  address.

## GPS

On a board with a GNSS connection (`BOARD_HAS_GNSS` in
[`board.h`](../firmware/main/board.h); today the Meshnology W12's header for
an L76K module), `gps=1` powers the module, reads NMEA at 9600 baud and uses
it for:

- the station's position (the apps' "GPS" source): sent only while a fix is
  less than 120 s old. The station record is re-sent when the node moves
  30 m, as a fixed station (`mobile: false`): there is no chase-car mode, so
  this is for a node that stays put;
- the time, while no time server has answered. A sentence arrives some
  tenths of a second after the moment it names, so a clock set this way is
  that much slow.

The module is off unless `gps=1`: a running GNSS receiver is one more source
of spurs next to the radio. NMEA is parsed by libsonde_app's parser.

## Before a first real upload

The firmware cannot upload to SondeHub until its owner has done two things
on purpose, and should not until the rest is settled:

1. **Agree the software name with SondeHub**, then build with
   `-DFOXNODE_SONDEHUB_NAME=...`. SondeHub admits uploader software by name
   and version, per sonde type, after checking its output, and blocks new
   names by default. They ask to be contacted by a person, and to be given at
   least 30 minutes of the JSON a new uploader would send for each sonde
   type: the record (above, "Recording entries for SondeHub's check")
   provides that JSON, one file per sonde. SondeFox's own rule for its P4 firmware is a name
   agreed in writing before any public upload.
2. **Build a release**: the node's tree at a release tag, clean, with clean
   libsonde and libsonde_app checkouts (one checkout holding both, or one
   each). The check does not pin which commit of them a node release is
   built with; two builds of one node tag can still differ there.
3. **Decide which sonde types a first release uploads**
   (`-DFOXNODE_SONDEHUB_TYPES`). Only RS41 frames, from a recording, have
   been through the node's uploader. SondeFox's P4 notes recommend RS41
   first and DFM once SondeHub has checked it.
4. **First live run with the station record off** (`listener=0`): telemetry
   only. `PUT /listeners` creates a public station at the given position;
   switch it on after callsign and position are confirmed.
5. **Whether a sonde on a desk should upload at all.** No rule in the apps
   or here holds one back.

SondeFox's P4 documents also ask for evidence from at least three full
flights that the device's accept/skip decisions match the apps'. The node
keeps reason counters and the last bundle, not a per-frame record, so it
cannot produce that evidence yet.

## Tested, and not

On a Meshnology W16, 2026-12-02.

With a test build and SondeFox's `tools/sondehub_mock.py` on the host over
the USB network:

- The uploader built for the ESP32-S3 reproduces SondeFox's golden vectors
  on the node (`POST /api/sondehub/vectors`): 981 telemetry entries and 140
  station records byte for byte, 1,336 gate decisions, and 3,407 numbers,
  timestamps, HTTP dates and GPS-epoch seconds. No mismatches.
- 95 frames decoded from a replayed RS41 recording were uploaded in 15 s
  bundles; every entry passed the mock's validation (SondeFox's
  `sondehub_check.py`). With a 500, a 429 with `Retry-After: 5` and a dropped
  connection injected, the node backed off and retried, and all frames
  arrived.
- The station record was sent with a made-up position, and re-sent after a
  new sonde was heard.
- Upload was refused without a callsign; half a position was refused; a
  decimal comma was accepted.
- Switching upload off and on again dropped the frames that were waiting.
- A normal build flashed over those test settings came up with upload, the
  station record and the position off.

With a normal build, the uplink joined to a home network (-35 dBm) beside
the node's own access point:

- The access point moved to the joined network's channel; the uplink came
  back by itself after a reboot. Joining at boot cost the decoder two overruns
  (about 0.8 s of input); none afterwards.
- The clock was set by SNTP, within 20 ms of the host's.
- "Test the connection": the TLS handshake with `api.v2.sondehub.org`
  completed in about 620 ms, certificate validated with the common bundle,
  35 times. The decoder lost no input during them, internal RAM did not dip
  (lowest about 29 KB free, with both Wi-Fi roles up), and memory did not
  creep. Nothing was sent.
- With upload switched on in that build (no name, no release version) the
  state was `no-agreed-name` and no request was made.
- Free internal RAM at idle: about 54 KB with Wi-Fi off, about 43 KB with the
  access point and the uplink both up (it was about 65 KB before this work).
  Decoder load unchanged (about 45% of core 0 with every decoder on).

### Amateur payloads on a W12

On a Meshnology W12 over USB, 2026-12-02, with a test build, SondeFox's
stand-in server and synthetic recordings (strong, clean signals made with
SondeFox's test transmitter, replayed through the node's decoder):

- The uploader on the node reproduces SondeFox's `amateur.tsv` (sent in five
  pieces): 5,089 entries byte for byte, 15,267 gate decisions, 5,089 payload
  callsigns, no mismatch. The three older vector files still pass.
- RTTY sentences and a Horus v3 packet decoded on the node were sent as
  `PUT /amateur/telemetry` and passed the stand-in server's checks (its own
  reading of the Amateur format). The v3 entry carried the callsign from the
  packet, slash included.
- A radiosonde and an RTTY frame waiting at the same flush went out as two
  requests 0.2 s apart, RS41 entries to `/sondes/telemetry` and the RTTY
  entry to `/amateur/telemetry`, each with its own `Date`.
- Horus v1 and v2 frames, with no list of names loaded, were held back
  (`invalid_network_serial`), as intended.
- With the uplink joined, the node fetched the pinned list from GitHub (it
  arrived whole, the checksum matched) and the decoder took 851 names from
  it. A v1 packet with number 0 and a v2 packet with number 256 were then
  listed and uploaded as `4FSKTEST` and `4FSKTEST-V2`.
- With `gps=1` and a fix (4 to 5 satellites indoors by a window), the
  entries carried `uploader_position` and the station record went out once
  (`mobile: false`), both to the stand-in server. Without `gps` and without
  a typed-in position the entries carried none.
- With `amateur` switched off while a frame was waiting, the frame was
  dropped and nothing was sent; frames decoded afterwards were held back as
  `amateur_upload_off`.
- A normal build flashed over those settings came up with upload and the
  upload of amateur payloads off.
- **A decoder fault found on the way, fixed in libsonde the same day.** At
  first the same recording gave all of its packets or none, run by run
  (Horus about half the runs, RTTY 2 of about 20), on the node and on a
  desktop alike: the receivers took a lock on noise before the signal began
  and kept it. With the fixed library, on the node, 16 of 16 replays of a
  Horus v1/v2 recording, 8 of 8 of a v3 one and 12 of 12 of an RTTY one
  decoded every packet, and on a desktop 504 runs over lead-ins of silence
  and noise lost nothing. A libsonde from before that fix (2026-12-02) has
  the fault. The fix cost processor time at first; a rework of both
  receivers has since more than won it back ([TRACKER.md](TRACKER.md),
  "Measured limits").

Not tested:

- **An upload to the real SondeHub**, including how it answers a new
  software name.
- **GPS**, beyond this: on a W12 the module answers once `gps=1` powers it
  (NMEA at 9600 baud, no checksum errors), got a fix by a window within a
  few minutes of first power and within about 40 s after a restart, and
  supplied the position (above) and, in a test build whose clock had been
  set by hand, the time. That clock read 0.7 s behind the host's; a time
  server's, when there is one, is used instead and was within 30 ms. Not
  checked: how good the position is, the re-send of the station record after
  the node has moved, and the power drawn.
- **The W12's memory.** It has about half the W16's free internal RAM (25 to
  29 KB at idle with its own Wi-Fi up; the display, GNSS and I2C code take
  the difference), and the lowest value seen was under 2 KB, at boot and
  during large transfers. Two things were changed for it: the page and long
  answers are now sent in small pieces (a single send of the 31 KB page
  failed there), and their buffers come from PSRAM. With the uplink joined
  beside its own access point, "Test the connection" reached
  `api.v2.sondehub.org` three times (about 0.8 s each, certificate checked,
  nothing sent) and the list fetch from GitHub worked, with 26 KB of
  internal RAM free afterwards; the margin at boot is what remains thin.
- Live sondes: the bench RS41 had stopped transmitting, so the frames came
  from a recording.
- DFM, M10, M20 and iMet uploads from the node.
- Amateur payloads, beyond what "Amateur payloads on a W12" above lists:
  a real Horus or RTTY signal (everything was a synthetic recording), and
  anything of it on the W16.
- What devices on the node's access point experience when the uplink joins
  or drops, and an uplink network numbered like the node's own.
- Any board but the W16.
