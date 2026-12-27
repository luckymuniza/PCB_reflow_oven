#pragma once

#include <stdint.h>
#include "esp_err.h"

/* Start the HTTP server. chip_name and period_ms are reported to the browser
 * so the page can label itself and size its time axis. */
esp_err_t web_server_start(const char *chip_name, uint32_t period_ms);
