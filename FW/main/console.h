#pragma once

#include <stdbool.h>

#include "esp_err.h"

/* Command console on the USB serial port: network settings and the live log.
 * Starting it silences the log; everything before that still prints. */
esp_err_t console_start(void);

/* True while the "log" command runs: the sampling loop prints its data line. */
bool console_log_enabled(void);
