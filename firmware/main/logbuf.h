// SPDX-License-Identifier: MIT OR Apache-2.0
// Recent log lines kept in RAM and served at /api/log, so the node stays
// observable when its USB port is a network device instead of a console.
#pragma once

#include <stddef.h>

void logbuf_init(void);
// Copy the buffered log (oldest first) into out; returns bytes written.
size_t logbuf_copy(char *out, size_t cap);
