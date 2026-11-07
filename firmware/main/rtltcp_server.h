// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t rtltcp_server_start(uint16_t port);

typedef struct {
    bool connected;
    char peer[24];
    uint64_t bytes_sent;
    uint32_t commands;
    float mbit_s;
    uint32_t sessions;
    uint8_t link; // RTLTCP_LINK_*: which interface the client came in on
} rtltcp_stats_t;

#define RTLTCP_LINK_NONE 0
#define RTLTCP_LINK_WIFI 1
#define RTLTCP_LINK_USB 2

void rtltcp_server_stats(rtltcp_stats_t *out);
// Drop the client if it is on that link (before the AP stops or restarts),
// so the single client slot is free at once instead of after a keepalive.
void rtltcp_server_kick(uint8_t link);
