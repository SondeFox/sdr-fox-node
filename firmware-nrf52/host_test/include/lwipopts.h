// SPDX-License-Identifier: MIT OR Apache-2.0
// The firmware's lwIP options, plus loopback so test clients in the same
// stack can connect to the node's own address, and 64-bit host alignment.
#pragma once
#include "../../src/lwipopts.h"
#define LWIP_NETIF_LOOPBACK 1
#define LWIP_LOOPBACK_MAX_PBUFS 0
#undef MEM_ALIGNMENT
#define MEM_ALIGNMENT 8
#define LWIP_DONT_PROVIDE_BYTEORDER_FUNCTIONS 1
