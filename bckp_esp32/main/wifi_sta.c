/* WiFi in station mode (a client of your router, not an access point).
 *
 * ESP-IDF WiFi is event-driven: you start the driver, and it reports what
 * happens by posting events to the default event loop, which calls
 * on_event() in the event task. The sequence on a normal boot:
 *
 *   esp_wifi_start()
 *     -> WIFI_EVENT_STA_START        we call esp_wifi_connect()
 *     -> (associated with the AP)
 *     -> IP_EVENT_STA_GOT_IP         address known; set BIT_CONNECTED
 *
 * and whenever the link drops:
 *     -> WIFI_EVENT_STA_DISCONNECTED clear the bit, wait 2 s, connect again
 *
 * The event group bit is how other tasks (app_main) can wait for "connected"
 * without polling. */

#include "wifi_sta.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "nvs_flash.h"

#include "app_config.h"

static const char *TAG = "wifi";

#define BIT_CONNECTED   BIT0

static EventGroupHandle_t s_events;
static char              s_ip[16] = "0.0.0.0";

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
        return;
    }

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_events, BIT_CONNECTED);
        strcpy(s_ip, "0.0.0.0");
        /* Keep trying forever: an oven controller should come back on its own
         * after a router reboot without needing a power cycle. The delay runs
         * in the event task and only paces the retries. */
        vTaskDelay(pdMS_TO_TICKS(2000));
        ESP_LOGW(TAG, "disconnected, retrying");
        esp_wifi_connect();
        return;
    }

    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = (const ip_event_got_ip_t *)data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&e->ip_info.ip));
        ESP_LOGI(TAG, "connected: http://%s:%d/", s_ip, HTTP_PORT);
        xEventGroupSetBits(s_events, BIT_CONNECTED);
    }
}

#if WIFI_USE_STATIC_IP
static void apply_static_ip(esp_netif_t *netif)
{
    /* The DHCP client must be stopped before the address can be set by hand,
     * otherwise it would overwrite it on the next lease. It has not
     * necessarily been started yet at this point, and that is not an error,
     * so ALREADY_STOPPED is tolerated - letting ESP_ERROR_CHECK abort on it
     * would turn a normal boot into a reset loop. */
    esp_err_t derr = esp_netif_dhcpc_stop(netif);
    if (derr != ESP_OK && derr != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_ERROR_CHECK(derr);
    }

    esp_netif_ip_info_t ip = {0};
    ip.ip.addr      = esp_ip4addr_aton(WIFI_STATIC_IP);
    ip.netmask.addr = esp_ip4addr_aton(WIFI_STATIC_NETMASK);
    ip.gw.addr      = esp_ip4addr_aton(WIFI_STATIC_GATEWAY);
    ESP_ERROR_CHECK(esp_netif_set_ip_info(netif, &ip));

    esp_netif_dns_info_t dns = {0};
    dns.ip.type             = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr  = esp_ip4addr_aton(WIFI_STATIC_DNS);
    ESP_ERROR_CHECK(esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns));

    ESP_LOGI(TAG, "static address %s, gateway %s",
             WIFI_STATIC_IP, WIFI_STATIC_GATEWAY);
}
#endif

esp_err_t wifi_sta_start(void)
{
    /* The WiFi driver keeps calibration data in NVS. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    s_events = xEventGroupCreate();
    configASSERT(s_events != NULL);

    /* esp_netif is the TCP/IP side (lwIP): addresses, DHCP, DNS. The WiFi
     * driver below only moves packets; this ties the two together. */
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *netif = esp_netif_create_default_wifi_sta();
    configASSERT(netif != NULL);

#if WIFI_USE_STATIC_IP
    apply_static_ip(netif);
#endif

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &on_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &on_event, NULL, NULL));

    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid,     WIFI_SSID,     sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, WIFI_PASSWORD, sizeof(cfg.sta.password));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    /* No power save: it adds latency to every HTTP request for no benefit
     * on a mains-powered controller. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "connecting to \"%s\"", WIFI_SSID);
    return ESP_OK;
}

bool wifi_sta_wait_connected(uint32_t timeout_ms)
{
    EventBits_t bits = xEventGroupWaitBits(s_events, BIT_CONNECTED, pdFALSE,
                                           pdTRUE, pdMS_TO_TICKS(timeout_ms));
    return (bits & BIT_CONNECTED) != 0;
}

const char *wifi_sta_ip(void)
{
    return s_ip;
}
