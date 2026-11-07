// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include "esp_err.h"

// Status page + JSON API on port 80:
//   GET  /            control page
//   GET  /api/status  live engine / link status (JSON)
//   GET  /api/config  current settings (JSON)
//   POST /api/config  form-encoded key=value pairs (see http_ui.c)
//   POST /api/afc-reset, /api/rescan, /api/reboot
esp_err_t http_ui_start(void);
