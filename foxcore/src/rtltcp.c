// SPDX-License-Identifier: MIT OR Apache-2.0
#include "fox/rtltcp.h"

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

void fox_rtltcp_greeting(uint8_t out[FOX_RTLTCP_GREETING_LEN], uint32_t tuner, uint32_t gain_count)
{
    out[0] = 'R';
    out[1] = 'T';
    out[2] = 'L';
    out[3] = '0';
    put_be32(out + 4, tuner);
    put_be32(out + 8, gain_count);
}

void fox_rtltcp_encode(uint8_t out[FOX_RTLTCP_CMD_LEN], uint8_t id, uint32_t param)
{
    out[0] = id;
    put_be32(out + 1, param);
}

void fox_rtltcp_parser_reset(fox_rtltcp_parser_t *p)
{
    p->have = 0;
}

size_t fox_rtltcp_feed(fox_rtltcp_parser_t *p, const uint8_t *data, size_t len,
                       fox_rtltcp_emit_fn emit, void *ctx)
{
    size_t emitted = 0;
    for (size_t i = 0; i < len; ++i) {
        p->buf[p->have++] = data[i];
        if (p->have == FOX_RTLTCP_CMD_LEN) {
            fox_rtltcp_cmd_t cmd = {.id = p->buf[0], .param = get_be32(p->buf + 1)};
            p->have = 0;
            if (emit) {
                emit(&cmd, ctx);
            }
            ++emitted;
        }
    }
    return emitted;
}

bool fox_rtltcp_rate_is_rtl_legal(uint32_t rate_hz)
{
    return (rate_hz > 225000u && rate_hz <= 300000u) || (rate_hz > 900000u && rate_hz <= 3200000u);
}

const char *fox_rtltcp_cmd_name(uint8_t id)
{
    switch (id) {
    case FOX_RTLTCP_SET_FREQ: return "set_freq";
    case FOX_RTLTCP_SET_SAMPLE_RATE: return "set_sample_rate";
    case FOX_RTLTCP_SET_GAIN_MODE: return "set_gain_mode";
    case FOX_RTLTCP_SET_GAIN: return "set_gain";
    case FOX_RTLTCP_SET_FREQ_CORRECTION: return "set_freq_correction";
    case FOX_RTLTCP_SET_IF_GAIN: return "set_if_gain";
    case FOX_RTLTCP_SET_TEST_MODE: return "set_test_mode";
    case FOX_RTLTCP_SET_AGC_MODE: return "set_agc_mode";
    case FOX_RTLTCP_SET_DIRECT_SAMPLING: return "set_direct_sampling";
    case FOX_RTLTCP_SET_OFFSET_TUNING: return "set_offset_tuning";
    case FOX_RTLTCP_SET_RTL_XTAL: return "set_rtl_xtal";
    case FOX_RTLTCP_SET_TUNER_XTAL: return "set_tuner_xtal";
    case FOX_RTLTCP_SET_GAIN_BY_INDEX: return "set_gain_by_index";
    case FOX_RTLTCP_SET_BIAS_TEE: return "set_bias_tee";
    default: return "unknown";
    }
}
