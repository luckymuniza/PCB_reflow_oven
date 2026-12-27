#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_netif_ip_addr.h"

#include "net_config.h"

/* Bring up NVS and WiFi in station mode with the saved network settings and
 * start connecting. Returns as soon as the attempt is under way; reconnection
 * afterwards is automatic and permanent. */
esp_err_t wifi_sta_start(void);

/* Switch to other settings at once, without a restart. Does not save them.
 * Call it, and wifi_sta_scan(), from one task only (the console). */
esp_err_t wifi_sta_apply(const net_config_t *cfg);

typedef struct {
    char   ssid[33];
    int8_t rssi;            /* dBm */
    bool   open;            /* no password */
} wifi_net_t;

/* List the visible networks, strongest first, each name once. Takes 2-3 s. */
esp_err_t wifi_sta_scan(wifi_net_t *out, size_t max, size_t *count);

typedef struct {
    bool           connected;       /* associated and with an address */
    esp_ip4_addr_t ip, mask, gw, dns;
    int8_t         rssi;
    const char    *problem;         /* why not connected, NULL = no failure yet */
} wifi_info_t;

void wifi_sta_info(wifi_info_t *out);
