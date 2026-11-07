// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void rtltcp_srv_init(void);
// Move queued samples into TCP (main loop). True when it wrote something.
bool rtltcp_srv_poll(void);
// True while a client is connected; copies its address and bytes acknowledged.
bool rtltcp_srv_client(char *peer, size_t cap, uint64_t *sent);
void rtltcp_srv_kick(void);
uint32_t rtltcp_srv_write_failures(void);
