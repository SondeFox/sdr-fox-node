// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Where the memory is: the heaps, what each start-up step left free, and
// every task's stack headroom. For GET /api/mem and for tuning a board that
// is short of internal RAM.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// A start-up step is done: remember the internal RAM free now and the lowest
// it has been. `after` must be a string constant. At most 16 marks.
void memstat_mark(const char *after);
// One JSON object; returns the length written (always terminated). With
// `tasks`, every task's stack too: FreeRTOS collects that with both cores
// stopped for a few milliseconds, which costs the radio a capture session,
// so it is for the moment one wants to know.
size_t memstat_json(char *out, size_t cap, bool tasks);

#ifdef __cplusplus
}
#endif
