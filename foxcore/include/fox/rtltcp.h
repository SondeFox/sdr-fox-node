// SPDX-License-Identifier: MIT OR Apache-2.0
//
// rtl_tcp wire protocol: the documented facts only (12-byte greeting,
// 5-byte big-endian commands, interleaved unsigned 8-bit IQ). No GPL rtl_tcp
// source is used; this is an independent implementation of the protocol.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FOX_RTLTCP_DEFAULT_PORT 1234u
#define FOX_RTLTCP_GREETING_LEN 12u
#define FOX_RTLTCP_CMD_LEN 5u

enum fox_rtltcp_cmd_id {
    FOX_RTLTCP_SET_FREQ = 0x01,
    FOX_RTLTCP_SET_SAMPLE_RATE = 0x02,
    FOX_RTLTCP_SET_GAIN_MODE = 0x03,   // 0 = auto, 1 = manual
    FOX_RTLTCP_SET_GAIN = 0x04,        // tenths of a dB
    FOX_RTLTCP_SET_FREQ_CORRECTION = 0x05, // signed ppm
    FOX_RTLTCP_SET_IF_GAIN = 0x06,
    FOX_RTLTCP_SET_TEST_MODE = 0x07,
    FOX_RTLTCP_SET_AGC_MODE = 0x08,
    FOX_RTLTCP_SET_DIRECT_SAMPLING = 0x09,
    FOX_RTLTCP_SET_OFFSET_TUNING = 0x0a,
    FOX_RTLTCP_SET_RTL_XTAL = 0x0b,
    FOX_RTLTCP_SET_TUNER_XTAL = 0x0c,
    FOX_RTLTCP_SET_GAIN_BY_INDEX = 0x0d,
    FOX_RTLTCP_SET_BIAS_TEE = 0x0e,
};

// Tuner ids carried in the greeting.
enum fox_rtltcp_tuner {
    FOX_RTLTCP_TUNER_UNKNOWN = 0,
    FOX_RTLTCP_TUNER_E4000 = 1,
    FOX_RTLTCP_TUNER_FC0012 = 2,
    FOX_RTLTCP_TUNER_FC0013 = 3,
    FOX_RTLTCP_TUNER_FC2580 = 4,
    FOX_RTLTCP_TUNER_R820T = 5,
    FOX_RTLTCP_TUNER_R828D = 6,
};

typedef struct {
    uint8_t id;
    uint32_t param;
} fox_rtltcp_cmd_t;

// Incremental parser: TCP may split a 5-byte command across reads.
typedef struct {
    uint8_t buf[FOX_RTLTCP_CMD_LEN];
    uint8_t have;
} fox_rtltcp_parser_t;

typedef void (*fox_rtltcp_emit_fn)(const fox_rtltcp_cmd_t *cmd, void *ctx);

void fox_rtltcp_greeting(uint8_t out[FOX_RTLTCP_GREETING_LEN], uint32_t tuner, uint32_t gain_count);
void fox_rtltcp_encode(uint8_t out[FOX_RTLTCP_CMD_LEN], uint8_t id, uint32_t param);
void fox_rtltcp_parser_reset(fox_rtltcp_parser_t *p);
// Feeds bytes and calls `emit` once per complete command. Returns the count.
size_t fox_rtltcp_feed(fox_rtltcp_parser_t *p, const uint8_t *data, size_t len,
                       fox_rtltcp_emit_fn emit, void *ctx);
// True for rates a real RTL2832U accepts (225001..300000, 900001..3200000).
bool fox_rtltcp_rate_is_rtl_legal(uint32_t rate_hz);
const char *fox_rtltcp_cmd_name(uint8_t id);

#ifdef __cplusplus
}
#endif
