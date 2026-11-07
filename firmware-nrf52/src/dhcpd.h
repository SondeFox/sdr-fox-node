// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lwip/netif.h"

void dhcpd_init(struct netif *netif);
uint32_t dhcpd_leases(void);
