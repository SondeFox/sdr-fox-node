// SPDX-License-Identifier: MIT OR Apache-2.0
// Host stand-ins for the few nRF52 names the portable firmware modules use.
#pragma once

#define EGU0_SWI0_IRQn 20
#define NVIC_DisableIRQ(n) ((void)(n))
#define NVIC_EnableIRQ(n) ((void)(n))
#define __DMB() __sync_synchronize()
