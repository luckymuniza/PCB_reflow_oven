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
 * and whenever the link drops or an attempt fails:
 *     -> WIFI_EVENT_STA_DISCONNECTED clear the bit, connect again 2 s later
 *
 * Changing the settings and scanning cannot be done in the middle of an
 * attempt, so both first stop the retries with hold(). */

#include "wifi_sta.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

#include "app_config.h"

static const char *TAG = "wifi";

#define BIT_CONNECTED   BIT0        /* has an address */
#define BIT_IDLE        BIT1        /* neither connected nor trying */

#define RETRY_US        (2 * 1000 * 1000)
#define SCAN_MAX        32

static EventGroupHandle_t s_events;
static esp_netif_t       *s_netif;
static esp_timer_handle_t s_retry;
static volatile bool      s_hold;       /* no automatic connecting */
static volatile bool      s_linked;     /* associated, perhaps no address yet */
static volatile int       s_reason;     /* of the last failure, 0 = none */

static void connect(void)
{
    xEventGroupClearBits(s_events, BIT_IDLE);
    if (esp_wifi_connect() != ESP_OK) {
        xEventGroupSetBits(s_events, BIT_IDLE);
        esp_timer_start_once(s_retry, RETRY_US);    /* no event will follow */
    }
}

static void on_retry(void *arg)
{
    if (!s_hold) {
        connect();
    }
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        s_linked = true;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_linked = false;
        xEventGroupClearBits(s_events, BIT_CONNECTED);
        xEventGroupSetBits(s_events, BIT_IDLE);
        /* Keep trying forever: an oven controller should come back on its own
         * after a router reboot without needing a power cycle. */
        if (!s_hold) {
            s_reason = ((const wifi_event_sta_disconnected_t *)data)->reason;
            ESP_LOGW(TAG, "disconnected (reason %d), retrying", s_reason);
            esp_timer_stop(s_retry);
            esp_timer_start_once(s_retry, RETRY_US);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = (const ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "connected: http://" IPSTR ":%d/", IP2STR(&e->ip_info.ip),
                 HTTP_PORT);
        s_reason = 0;
        xEventGroupSetBits(s_events, BIT_CONNECTED);
    }
}

/* Drop the connection or the attempt under way, and stay idle. */
static void hold(void)
{
    s_hold = true;
    esp_timer_stop(s_retry);
    if (!(xEventGroupGetBits(s_events) & BIT_IDLE)) {
        esp_wifi_disconnect();
        xEventGroupWaitBits(s_events, BIT_IDLE, pdFALSE, pdTRUE, pdMS_TO_TICKS(2000));
    }
}

static void release(void)
{
    s_hold = false;
    connect();
}

static esp_err_t set_addresses(const net_config_t *cfg)
{
    if (cfg->dhcp) {
        esp_err_t err = esp_netif_dhcpc_start(s_netif);
        return err == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED ? ESP_OK : err;
    }

    /* The DHCP client must be stopped before the address can be set by hand,
     * otherwise it would overwrite it on the next lease. It has not
     * necessarily been started yet at this point, and that is not an error,
     * so ALREADY_STOPPED is tolerated - aborting on it would turn a normal
     * boot into a reset loop. */
    esp_err_t err = esp_netif_dhcpc_stop(s_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        return err;
    }
    const esp_netif_ip_info_t ip = { .ip = cfg->ip, .netmask = cfg->mask, .gw = cfg->gw };
    ESP_RETURN_ON_ERROR(esp_netif_set_ip_info(s_netif, &ip), TAG, "address");

    esp_netif_dns_info_t dns = {0};
    dns.ip.type        = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4  = cfg->dns;
    return esp_netif_set_dns_info(s_netif, ESP_NETIF_DNS_MAIN, &dns);
}

static esp_err_t set_network(const net_config_t *cfg)
{
    /* Both fields may be filled completely, without a terminating zero. */
    wifi_config_t wc = {0};
    memcpy(wc.sta.ssid, cfg->ssid, strnlen(cfg->ssid, sizeof(wc.sta.ssid)));
    memcpy(wc.sta.password, cfg->pass, strnlen(cfg->pass, sizeof(wc.sta.password)));
    return esp_wifi_set_config(WIFI_IF_STA, &wc);
}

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
    xEventGroupSetBits(s_events, BIT_IDLE);
    const esp_timer_create_args_t retry = { .callback = on_retry, .name = "wifi_retry" };
    ESP_ERROR_CHECK(esp_timer_create(&retry, &s_retry));

    /* esp_netif is the TCP/IP side (lwIP): addresses, DHCP, DNS. The WiFi
     * driver below only moves packets; this ties the two together. */
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_netif = esp_netif_create_default_wifi_sta();
    configASSERT(s_netif != NULL);

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &on_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &on_event, NULL, NULL));

    /* net_config.c is the one place that stores the settings. */
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    /* Bad settings must not abort: the console is there to correct them. */
    net_config_t cfg;
    net_config_load(&cfg);
    if (!cfg.dhcp && (err = set_addresses(&cfg)) != ESP_OK) {
        ESP_LOGE(TAG, "address settings: %s", esp_err_to_name(err));
    }
    if ((err = set_network(&cfg)) != ESP_OK) {
        ESP_LOGE(TAG, "network settings: %s", esp_err_to_name(err));
    }

    /* No power save: it adds latency to every HTTP request for no benefit
     * on a mains-powered controller. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "connecting to \"%s\"", cfg.ssid);
    return ESP_OK;
}

esp_err_t wifi_sta_apply(const net_config_t *cfg)
{
    hold();
    s_reason = 0;
    esp_err_t err = set_addresses(cfg);
    if (err == ESP_OK) {
        err = set_network(cfg);
    }
    release();
    return err;
}

esp_err_t wifi_sta_scan(wifi_net_t *out, size_t max, size_t *count)
{
    *count = 0;
    /* A working connection can stay up during a scan, an attempt cannot. */
    bool held = !(xEventGroupGetBits(s_events) & BIT_CONNECTED);
    if (held) {
        hold();
    }

    static wifi_ap_record_t ap[SCAN_MAX];   /* too big for a stack */
    uint16_t n = SCAN_MAX;
    esp_err_t err = esp_wifi_scan_start(NULL, true);
    if (err == ESP_OK) {
        err = esp_wifi_scan_get_ap_records(&n, ap);
    }
    if (held) {
        release();
    }
    if (err != ESP_OK) {
        return err;
    }

    /* The driver sorts by strength, so the first of a name is the best. */
    for (int i = 0; i < n && *count < max; i++) {
        const char *ssid = (const char *)ap[i].ssid;
        bool skip = (ssid[0] == '\0');      /* hidden */
        for (size_t k = 0; k < *count && !skip; k++) {
            skip = strcmp(out[k].ssid, ssid) == 0;
        }
        if (!skip) {
            wifi_net_t *w = &out[(*count)++];
            strlcpy(w->ssid, ssid, sizeof(w->ssid));
            w->rssi = ap[i].rssi;
            w->open = (ap[i].authmode == WIFI_AUTH_OPEN);
        }
    }
    return ESP_OK;
}

static const char *problem_text(void)
{
    if (s_linked) {
        return "no address from the router (DHCP)";
    }
    switch (s_reason) {
    case 0:
        return NULL;
    case WIFI_REASON_NO_AP_FOUND:
        return "network not found";
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_MIC_FAILURE:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "refused, probably a wrong password";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return "the network uses another kind of security (password missing?)";
    default:
        return "connection failed";
    }
}

void wifi_sta_info(wifi_info_t *out)
{
    *out = (wifi_info_t){0};
    out->connected = (xEventGroupGetBits(s_events) & BIT_CONNECTED) != 0;
    if (!out->connected) {
        out->problem = problem_text();
        return;
    }
    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(s_netif, &ip) == ESP_OK) {
        out->ip   = ip.ip;
        out->mask = ip.netmask;
        out->gw   = ip.gw;
    }
    esp_netif_dns_info_t dns;
    if (esp_netif_get_dns_info(s_netif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK) {
        out->dns = dns.ip.u_addr.ip4;
    }
    int rssi = 0;
    if (esp_wifi_sta_get_rssi(&rssi) == ESP_OK) {
        out->rssi = (int8_t)rssi;
    }
}
