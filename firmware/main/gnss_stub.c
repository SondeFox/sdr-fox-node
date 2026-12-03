// SPDX-License-Identifier: MIT OR Apache-2.0
//
// GNSS (gnss.h) on a board without one, or built without SondeFox's app library.
#include <math.h>
#include <string.h>

#include "board.h"
#include "gnss.h"

#if !(defined(FOXNODE_HAVE_LIBSONDE_APP) && BOARD_HAS_GNSS)

bool gnss_built(void) { return false; }
esp_err_t gnss_start(void) { return ESP_ERR_NOT_SUPPORTED; }
void gnss_set_enabled(bool on) { (void)on; }
void gnss_status(gnss_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->alt_msl = NAN;
    out->hdop = NAN;
    out->fix_age_ms = -1;
}
bool gnss_fix(double *lat, double *lon, double *alt_msl, int64_t *age_ms)
{
    (void)lat;
    (void)lon;
    (void)alt_msl;
    (void)age_ms;
    return false;
}
#endif
