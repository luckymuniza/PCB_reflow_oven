#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "esp_netif_ip_addr.h"

/* The network settings, kept in flash (NVS) and edited on the USB console.
 * Until something is saved there, the values of app_config.h apply. */
typedef struct {
    char ssid[33];              /* up to 32 bytes */
    char pass[65];              /* 8..63 characters, or 64 hex; "" = open */
    bool dhcp;                  /* true: the addresses below are not used */
    esp_ip4_addr_t ip, mask, gw, dns;
} net_config_t;

/* These need NVS to be initialised. */
void      net_config_defaults(net_config_t *cfg);   /* app_config.h */
void      net_config_load(net_config_t *cfg);       /* saved, else defaults */
esp_err_t net_config_save(const net_config_t *cfg);
esp_err_t net_config_erase(void);
