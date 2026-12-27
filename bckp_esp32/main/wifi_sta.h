#pragma once

#include <stdbool.h>
#include "esp_err.h"

/* Bring up WiFi in station mode and start connecting. Returns as soon as the
 * attempt is under way; reconnection afterwards is automatic and permanent. */
esp_err_t wifi_sta_start(void);

/* Block until an IP address is assigned, or the timeout expires.
 * Returns true if connected. */
bool wifi_sta_wait_connected(uint32_t timeout_ms);

/* Dotted-quad address of this device, or "0.0.0.0" when not connected. */
const char *wifi_sta_ip(void);
