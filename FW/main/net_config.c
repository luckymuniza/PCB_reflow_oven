#include "net_config.h"

#include <string.h>

#include "esp_netif.h"
#include "nvs.h"

#include "app_config.h"

#define NVS_NAMESPACE   "net"
#define NVS_KEY         "cfg1"      /* new key whenever net_config_t changes */

void net_config_defaults(net_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    strlcpy(cfg->ssid, WIFI_SSID, sizeof(cfg->ssid));
    strlcpy(cfg->pass, WIFI_PASSWORD, sizeof(cfg->pass));
    cfg->dhcp      = !WIFI_USE_STATIC_IP;
    cfg->ip.addr   = esp_ip4addr_aton(WIFI_STATIC_IP);
    cfg->mask.addr = esp_ip4addr_aton(WIFI_STATIC_NETMASK);
    cfg->gw.addr   = esp_ip4addr_aton(WIFI_STATIC_GATEWAY);
    cfg->dns.addr  = esp_ip4addr_aton(WIFI_STATIC_DNS);
}

void net_config_load(net_config_t *cfg)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(*cfg);
        esp_err_t err = nvs_get_blob(h, NVS_KEY, cfg, &len);
        nvs_close(h);
        if (err == ESP_OK && len == sizeof(*cfg)) {
            cfg->ssid[sizeof(cfg->ssid) - 1] = '\0';
            cfg->pass[sizeof(cfg->pass) - 1] = '\0';
            return;
        }
    }
    net_config_defaults(cfg);
}

esp_err_t net_config_save(const net_config_t *cfg)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(h, NVS_KEY, cfg, sizeof(*cfg));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

esp_err_t net_config_erase(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_key(h, NVS_KEY);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}
