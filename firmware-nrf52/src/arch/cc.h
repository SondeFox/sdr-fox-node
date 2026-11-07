// SPDX-License-Identifier: MIT OR Apache-2.0
// lwIP architecture glue: GCC on Cortex-M4, newlib-nano.
#pragma once

#include <stdint.h>
#include <stdlib.h>

#define LWIP_NO_STDINT_H 0
#define LWIP_NO_INTTYPES_H 0
#define BYTE_ORDER LITTLE_ENDIAN
#define LWIP_PLATFORM_DIAG(x) do { } while (0)
#define LWIP_PLATFORM_ASSERT(x) do { } while (0)
#define LWIP_ERRNO_STDINCLUDE 1
