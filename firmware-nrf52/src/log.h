// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Log lines: kept in an 8 KB ring for /api/log and copied to the CDC-ACM
// console when a terminal has it open. Main loop only (not from interrupts).
#pragma once

#include <stddef.h>
#include <stdint.h>

void log_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// Copy the ring, oldest first, into out (up to cap bytes); returns the length.
size_t log_snapshot(char *out, size_t cap);
// Decimal text of a 64-bit value: newlib-nano's printf has no %llu (it
// prints "lu"). `buf` needs 21 bytes; returns buf.
const char *u64s(uint64_t v, char *buf);
// Push pending console output to the CDC-ACM port (main loop).
void log_poll(void);
