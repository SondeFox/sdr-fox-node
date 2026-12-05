// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Tracker mode: decode radiosondes on the node itself.
//
// With no rtl_tcp client connected the engine hands the front end's raw IQ to
// this module instead of converting it for the wire; a decoder task runs it
// through libsonde (SondeFox's decoder core, built in its embedded numeric
// profile) and keeps a table of the sondes heard. A client on port 1234 always
// wins: the engine stops feeding the tracker the moment one connects and
// resumes when it leaves.
//
// libsonde is not part of this repository. The firmware is built with it when
// a libsonde checkout is found (FOXNODE_LIBSONDE_DIR, or one beside this
// repository; see firmware/CMakeLists.txt); without it every call here is a
// stub and the node is the plain rtl_tcp source it always was.
//
// Frequencies: the tracker listens on a list of up to TRACKER_MAX_FREQS
// frequencies. Those closer together than `span_hz` share one tune of the
// radio and are decoded at the same time, each by its own chain; the rest are
// visited in turn, `dwell_ms` each.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TRACKER_MAX_FREQS 8
#define TRACKER_MAX_CHAINS 6 // libsonde's limit per context (SONDE_MAX_SCAN_CHAINS)
#define TRACKER_MAX_SONDES 12

// tracker_config_t.amateur: the lanes for amateur high-altitude balloon
// payloads. They listen on the same frequencies as everything else.
#define TRACKER_AMATEUR_HORUS 1 // Horus Binary v1, v2, v3 (100 baud 4FSK)
#define TRACKER_AMATEUR_RTTY 2  // the openSTRATOkit tracker's RTTY (300 baud)

typedef struct {
    uint32_t version;
    uint8_t enabled;   // decode while no rtl_tcp client is connected
    uint8_t rs41;      // decoder families: Vaisala RS41 ...
    uint8_t others;    // ... DFM, M10 and M20 ...
    uint8_t core;      // core the decoder task runs on (0: with the network, 1: with the radio)
    uint8_t n_freqs;
    uint8_t demod_96k; // 1: ~96 kS/s demodulator (libsonde's wide setting) instead of ~50 kS/s
    uint8_t dc_notch;  // 1: libsonde's in-channel DC notch (the LO normally sits off the sonde: 0)
    uint8_t repeat;    // test aid: decode freqs[0] on this many chains at once (0, 1: off)
    uint16_t dwell_ms; // per group of frequencies when there are several groups
    uint8_t afsk;      // ... and iMet-1/iMet-4, SRS-C50 (only with a libsonde that has them: tracker_has_afsk)
    uint8_t amateur;   // TRACKER_AMATEUR_*: amateur balloon payloads (tracker_has_amateur)
    uint32_t bw_hz;    // channel filter, total width
    uint32_t span_hz;  // frequencies within this span share one tune
    uint32_t freqs[TRACKER_MAX_FREQS];
} tracker_config_t;

// Load the saved configuration and start the decoder task. ESP_ERR_NOT_SUPPORTED
// when the firmware was built without libsonde.
esp_err_t tracker_start(void);
bool tracker_built(void);
// The decoder linked in has the iMet and SRS-C50 lanes (the `afsk` setting).
bool tracker_has_afsk(void);
// ... and the Horus Binary and RTTY lanes (the `horus` and `rtty` settings).
bool tracker_has_amateur(void);

// ---- engine side (called from the engine task, core 1) ----

// The centre frequency the tracker wants the radio on right now, in the same
// sense as an rtl_tcp client's centre; 0: nothing to do (disabled, no
// frequencies, not built).
uint32_t tracker_wanted_centre(void);
// Raw IQ, `pairs` interleaved int16 I/Q, captured with the radio's LO at
// `lo_hz` (the wanted centre plus the front end's LO offset). Never blocks:
// what the decoder cannot take is dropped and counted.
void tracker_push_iq(const int16_t *iq, size_t pairs, double rate_hz, uint32_t lo_hz);
// A client took the radio (true) or gave it back (false).
void tracker_set_preempted(bool preempted);

// ---- every decoded frame, for a consumer such as the SondeHub uploader ----

#define TRACKER_FRAME_SERIAL_CONFIRMED 1 // the decoder vouches for the serial
#define TRACKER_FRAME_EPOCH_COMPLETE 2   // position and time belong to one fix
#define TRACKER_FRAME_REPLAY 4           // decoded from a recording, not off the air
#define TRACKER_FRAME_BURST_TIMER 8      // burst_timer is valid
#define TRACKER_FRAME_AMATEUR 16         // an amateur payload: the four fields at the end are filled

#define TRACKER_CALLSIGN_MAX 65 // libsonde's payload_callsign
#define TRACKER_RAW_HEX_MAX 513 // a 256-byte original as hex

// One frame that passed its checksum, as libsonde reported it: nothing is
// rounded, filled in or carried over from earlier frames. NaN: not decoded.
typedef struct {
    int64_t sonde_utc_ms; // the sonde's own time (GPS time for RS41, M10, M20); 0: unknown
    int64_t rx_mono_us;   // esp_timer_get_time() when it was decoded
    double lat_deg, lon_deg, alt_m;
    double speed_mps, heading_deg, climb_mps;
    double burst_timer;
    float temp_c, rh_pct, press_hpa, batt_v;
    uint32_t freq_hz;       // the frequency listened on, not a measurement
    uint32_t frame_counter; // the sonde's own counter
    int32_t sats;           // -1: unknown
    uint8_t type;           // libsonde's sonde_type
    uint8_t flags;          // TRACKER_FRAME_*
    uint8_t pad[2];
    char serial[16];        // as decoded; may be empty
    char subtype[16];
    // Amateur payloads only (TRACKER_FRAME_AMATEUR), as libsonde gives them.
    int32_t payload_id;     // Horus v1/v2: the number the payload sends; -1: none
    int32_t baud_rate;
    char payload_callsign[TRACKER_CALLSIGN_MAX]; // in full (`serial` holds 15 characters of it); empty:
                                                 // a Horus v1/v2 number nothing names
    char raw_hex[TRACKER_RAW_HEX_MAX];           // the checksummed original, packet or sentence; empty:
                                                 // none, or longer than this
} tracker_frame_t;

// Called for every such frame on the decoder task, with no tracker lock held.
// It must not block: the decoder has about 0.2 s of buffered signal to spare.
typedef void (*tracker_frame_sink_t)(const tracker_frame_t *f, void *user);
void tracker_set_frame_sink(tracker_frame_sink_t sink, void *user);

// ---- configuration and status (any task) ----

void tracker_get_config(tracker_config_t *out);
// One "key=value" change on a copy; tracker_commit() validates, applies and
// saves. Keys: enabled, rs41, others, afsk, horus, rtty, core, demod_96k,
// dc_notch, repeat, dwell_ms, bw_hz, span_hz, freqs (comma-separated Hz, or
// MHz with a decimal point). ESP_ERR_NOT_FOUND: unknown key;
// ESP_ERR_INVALID_ARG: bad value.
esp_err_t tracker_edit(tracker_config_t *cfg, const char *key, const char *value);
esp_err_t tracker_commit(const tracker_config_t *cfg);
// Forget the sondes heard and zero the counters.
void tracker_clear(void);
// Names for the numbers Horus v1 and v2 payloads identify themselves by: the
// published list, one "id,callsign" per line (libsonde's
// sonde_set_horus_payload_ids). The text is copied and given to every
// decoder; NULL or len 0 forgets it. Without one such a payload is decoded
// under a placeholder ("HORUSV2-123"). What libsonde made of the list is in
// tracker_json() as "horus_ids": the number of names, -1 when it refused it.
esp_err_t tracker_set_horus_ids(const char *text, size_t len);
// Status as one JSON object; returns the length written (always terminated).
size_t tracker_json(char *out, size_t cap);

// ---- a short copy of the state, for the display ----

#define TRACKER_ST_OFF 0      // switched off
#define TRACKER_ST_IDLE 1     // on, with nothing to decode (no frequency, or no decoder)
#define TRACKER_ST_CLIENT 2   // paused: an rtl_tcp client has the radio
#define TRACKER_ST_DECODING 3
#define TRACKER_ST_REPLAY 4   // decoding a recording

typedef struct {
    bool running;      // the decoder task runs on this board
    uint8_t state;     // TRACKER_ST_*
    uint8_t n_freqs;   // frequencies in the list
    bool overload;     // input is being dropped
    float load;        // the decoder task's share of its core, 0..1
    uint32_t freq_hz;  // the first frequency of the tune it is on; 0: none
    uint32_t frames;   // frames decoded
    bool have_sonde;   // the four below describe the sonde heard last
    char serial[16];   // may be empty (no serial yet)
    const char *type;  // "RS41", ...: static text, never NULL
    double alt_m;      // NaN: none
    uint32_t age_s;    // since it was heard
} tracker_status_t;

void tracker_status(tracker_status_t *out);

// ---- replay: decode a recording instead of the radio (test and benchmark) ----

#define TRACKER_REPLAY_CU8 0  // rtl_tcp's unsigned 8-bit I/Q
#define TRACKER_REPLAY_CS16 1 // little-endian int16 I/Q, the radio's own format

// Run `len` bytes of recorded IQ through the decoder `loops` times, with the
// configured frequencies and decoders, as if the radio's LO had been at
// lo_hz. `data` must come from heap_caps_malloc and belongs to the tracker
// from here on (also when this fails). realtime: paced like the radio would
// deliver it; otherwise as fast as the decoder goes, which measures how much
// signal one core can decode per second. The radio is ignored meanwhile; the
// result is in tracker_json() under "replay".
esp_err_t tracker_replay(void *data, size_t len, int fmt, uint32_t rate_hz, uint32_t lo_hz, unsigned loops,
                         bool realtime);
void tracker_replay_stop(void);
// PSRAM that must stay free beside a recording for the decoders it will run
// through (with the configured frequencies and lanes).
size_t tracker_replay_reserve(void);

#ifdef __cplusplus
}
#endif
