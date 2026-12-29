/* Command console on the USB serial port (USB Serial/JTAG).
 *
 * A low-priority task reads keys and runs one command at a time. It polls the
 * receive buffer directly, without the interrupt driver: output then stays on
 * the simple path that gives up after 50 ms when nobody reads, so a closed
 * terminal can never block a task that prints.
 *
 * Whether a terminal is open cannot be read from the chip: the C3 does not
 * expose the port's DTR. But Windows and Linux ask the data endpoint for data
 * only while a program has the port open, and the chip flags those requests
 * (IN tokens on endpoint 1). That is how the help appears on opening. */

#include "console.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "hal/usb_serial_jtag_ll.h"
#include "nvs.h"

#include "app_config.h"
#include "net_config.h"
#include "wifi_sta.h"

#define POLL_MS         20
#define CLOSED_MS       500     /* no request for this long = port closed */
#define SETTLE_MS       300     /* let a terminal get ready before printing */
#define CONNECT_S       20      /* how long to watch a new connection */
#define LIST_MAX        20

#define KEY_NONE        (-1)
#define KEY_CLOSED      (-2)    /* the terminal was closed */
#define KEY_CTRL_C      0x03
#define KEY_ESC         0x1B

static volatile bool s_log;
static bool          s_open;        /* a terminal has the port open */
static bool          s_greet;       /* it was opened just now */
static TickType_t    s_seen;        /* last request from the PC */

/* ---- keys and lines --------------------------------------------------- */

/* Text without a newline stays in the chip's buffer until told to go. */
static void flush(void)
{
    fflush(stdout);
    usb_serial_jtag_ll_txfifo_flush();
}

/* One key, or KEY_NONE after POLL_MS without any. */
static int poll_key(void)
{
    if (usb_serial_jtag_ll_get_intraw_mask() & USB_SERIAL_JTAG_INTR_TOKEN_REC_IN_EP1) {
        usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_INTR_TOKEN_REC_IN_EP1);
        s_seen = xTaskGetTickCount();
        if (!s_open) {
            s_open  = true;
            s_greet = true;
        }
    } else if (s_open && xTaskGetTickCount() - s_seen > pdMS_TO_TICKS(CLOSED_MS)) {
        s_open = false;
        return KEY_CLOSED;
    }

    uint8_t c;
    if (usb_serial_jtag_ll_read_rxfifo(&c, 1) == 1) {
        return c;
    }
    vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    return KEY_NONE;
}

/* Edit one line, echoing it (as * for a password). False if it was cancelled
 * with Esc or Ctrl-C, or the terminal was closed or newly opened. */
static bool read_line(char *buf, size_t size, bool secret)
{
    static bool after_cr;       /* a terminal may send CR LF for Enter */
    size_t n = 0;
    flush();
    for (;;) {
        int c = poll_key();
        if (c == KEY_CLOSED || s_greet) {
            return false;
        }
        if (c == KEY_NONE) {
            continue;
        }
        bool lf_of_crlf = (c == '\n' && after_cr);
        after_cr = (c == '\r');
        if (lf_of_crlf) {
            continue;
        }
        if (c == '\r' || c == '\n') {
            buf[n] = '\0';
            printf("\n");
            return true;
        }
        if (c == KEY_ESC) {
            /* Alone it cancels. Arrow keys and the like also start with it:
             * swallow those up to their final letter or ~. */
            c = poll_key();
            if (c == '[' || c == 'O') {
                do {
                    c = poll_key();
                } while (c >= 0 && !isalpha(c) && c != '~');
                continue;
            }
            c = KEY_CTRL_C;
        }
        if (c == KEY_CTRL_C) {
            printf("\n");
            return false;
        }
        if (c == '\b' || c == 0x7F) {
            if (n > 0) {
                /* A UTF-8 character is one column but several bytes. */
                while (n > 1 && ((uint8_t)buf[n - 1] & 0xC0) == 0x80 && !secret) {
                    n--;
                }
                n--;
                printf("\b \b");
                flush();
            }
        } else if (c >= 0x20 && n < size - 1) {
            buf[n++] = (char)c;
            putchar(secret ? '*' : c);
            flush();
        }
    }
}

/* A question with a default for a bare Enter. False = cancelled. */
static bool ask_yes_no(const char *question, bool def, bool *yes)
{
    char a[8];
    for (;;) {
        printf("%s (y/n) [%c]: ", question, def ? 'y' : 'n');
        if (!read_line(a, sizeof(a), false)) {
            return false;
        }
        char c = (char)tolower((unsigned char)a[0]);
        if (c == '\0' || c == 'y' || c == 'n') {
            *yes = (c == '\0') ? def : (c == 'y');
            return true;
        }
    }
}

/* ---- addresses -------------------------------------------------------- */

/* Strict a.b.c.d; the library function also takes "1" or "10.5". */
static bool parse_ip(const char *s, esp_ip4_addr_t *out)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        int digits = 0, part = 0;
        while (isdigit((unsigned char)*s) && digits < 3) {
            part = part * 10 + (*s++ - '0');
            digits++;
        }
        if (digits == 0 || part > 255 || *s != (i < 3 ? '.' : '\0')) {
            return false;
        }
        s++;
        v = (v << 8) | (uint32_t)part;
    }
    out->addr = esp_netif_htonl(v);
    return true;
}

/* Why this combination cannot work, or NULL. */
static const char *check_addresses(const net_config_t *c)
{
    uint32_t ip = esp_netif_htonl(c->ip.addr), mask = esp_netif_htonl(c->mask.addr);
    uint32_t gw = esp_netif_htonl(c->gw.addr), host = ~mask;
    if (mask == 0 || host < 3 || (host & (host + 1)) != 0) {
        return "the subnet mask is not valid, a usual one is 255.255.255.0";
    }
    if ((ip >> 24) == 0 || (ip >> 24) >= 224 || (ip >> 24) == 127 ||
        (ip & host) == 0 || (ip & host) == host) {
        return "the IP address cannot be used for a device";
    }
    if ((ip & mask) != (gw & mask)) {
        return "the gateway is not in the same subnet as the IP address";
    }
    if (ip == gw) {
        return "the IP address and the gateway must differ";
    }
    return NULL;
}

static bool ask_ip(const char *name, esp_ip4_addr_t *ip)
{
    char a[20];
    for (;;) {
        printf("%s [" IPSTR "]: ", name, IP2STR(ip));
        if (!read_line(a, sizeof(a), false)) {
            return false;
        }
        if (a[0] == '\0' || parse_ip(a, ip)) {
            return true;
        }
        printf("Not an address. Example: 192.168.1.50\n");
    }
}

/* ---- commands --------------------------------------------------------- */

static void cmd_help(void)
{
    printf("\nReflow oven controller - commands:\n"
           "  status     show the network settings, connection and flash use\n"
           "  wifi       choose the WiFi network and enter its password\n"
           "  ip         set DHCP or a fixed address, subnet mask, gateway, DNS\n"
           "  defaults   go back to the network settings built into the firmware\n"
           "  log        show live measurements and messages, any key stops\n"
           "  help       this list (also h or ?)\n"
           "Esc cancels a question.\n");
}

static void print_network(void)
{
    net_config_t c;
    net_config_load(&c);
    wifi_info_t w;
    wifi_sta_info(&w);

    printf("Network  : %s\n", c.ssid);
    if (w.connected) {
        printf("State    : connected, signal %d dBm\n", w.rssi);
    } else {
        printf("State    : not connected%s%s\n", w.problem ? ", " : "",
               w.problem ? w.problem : "");
    }
    printf("Address  : %s\n", c.dhcp ? "automatic (DHCP)" : "fixed");
    if (c.dhcp && !w.connected) {
        return;             /* nothing assigned yet */
    }
    if (c.dhcp) {
        c.ip = w.ip; c.mask = w.mask; c.gw = w.gw; c.dns = w.dns;
    }
    printf("IP       : " IPSTR "\n", IP2STR(&c.ip));
    printf("Mask     : " IPSTR "\n", IP2STR(&c.mask));
    printf("Gateway  : " IPSTR "\n", IP2STR(&c.gw));
    printf("DNS      : " IPSTR "\n", IP2STR(&c.dns));
    if (w.connected) {
        printf("Web page : http://" IPSTR ":%d/\n", IP2STR(&w.ip), HTTP_PORT);
    }
}

static void cmd_status(void)
{
    print_network();
    nvs_stats_t st;
    if (nvs_get_stats(NULL, &st) == ESP_OK) {
        /* available leaves out the page NVS keeps in reserve. */
        printf("Storage  : %u of %u entries used\n", (unsigned)st.used_entries,
               (unsigned)(st.used_entries + st.available_entries));
    }
}

/* Switch to new settings, already saved, and report how it goes. */
static void apply(const net_config_t *c)
{
    esp_err_t err = wifi_sta_apply(c);
    if (err != ESP_OK) {
        printf("The settings were not accepted: %s\n", esp_err_to_name(err));
        return;
    }
    printf("Connecting to \"%s\" ", c->ssid);
    flush();
    wifi_info_t w = {0};
    TickType_t start = xTaskGetTickCount(), dot = start;
    while (xTaskGetTickCount() - start < pdMS_TO_TICKS(CONNECT_S * 1000)) {
        wifi_sta_info(&w);
        if (w.connected) {
            printf("\nConnected. Web page: http://" IPSTR ":%d/\n",
                   IP2STR(&w.ip), HTTP_PORT);
            return;
        }
        if (poll_key() != KEY_NONE) {
            break;
        }
        if (xTaskGetTickCount() - dot >= pdMS_TO_TICKS(1000)) {
            dot = xTaskGetTickCount();
            printf(".");
            flush();
        }
    }
    printf("\nNot connected yet%s%s. The settings are saved and the oven keeps "
           "trying;\ntype status to check again.\n",
           w.problem ? ": " : "", w.problem ? w.problem : "");
}

static void save_and_apply(const net_config_t *c)
{
    esp_err_t err = net_config_save(c);
    if (err != ESP_OK) {
        printf("Cannot save the settings (%s), nothing changed.\n", esp_err_to_name(err));
        return;
    }
    apply(c);
}

static bool valid_password(const char *p)
{
    size_t n = strlen(p);
    return n == 0 || (n >= 8 && n <= 63) ||
           (n == 64 && strspn(p, "0123456789abcdefABCDEF") == 64);
}

/* False = cancelled. */
static bool wifi_dialog(net_config_t *c)
{
    static wifi_net_t list[LIST_MAX];
    size_t n = 0;
    printf("Searching for networks ...\n");
    esp_err_t err = wifi_sta_scan(list, LIST_MAX, &n);
    if (err != ESP_OK) {
        printf("The search failed (%s). You can still type a name.\n", esp_err_to_name(err));
    } else if (n == 0) {
        printf("No network found.\n");
    }
    for (size_t i = 0; i < n; i++) {
        printf("%3u  %-32s %4d dBm%s%s\n", (unsigned)(i + 1), list[i].ssid, list[i].rssi,
               list[i].open ? "  open" : "",
               strcmp(list[i].ssid, c->ssid) == 0 ? "  <- in use" : "");
    }
    printf("Only 2.4 GHz networks work.\n");

    char name[33];
    const wifi_net_t *pick = NULL;
    for (;;) {
        printf("Number from the list, or the name of a hidden network: ");
        if (!read_line(name, sizeof(name), false) || name[0] == '\0') {
            return false;
        }
        char *end;
        long num = strtol(name, &end, 10);
        if (*end == '\0' && num >= 1 && num <= (long)n) {
            pick = &list[num - 1];
        }
        for (size_t i = 0; i < n && pick == NULL; i++) {
            if (strcmp(list[i].ssid, name) == 0) {
                pick = &list[i];
            }
        }
        if (pick != NULL) {
            strlcpy(name, pick->ssid, sizeof(name));
            break;
        }
        char q[80];
        bool yes;
        snprintf(q, sizeof(q), "\"%s\" is not in the list. Use this name?", name);
        if (!ask_yes_no(q, true, &yes)) {
            return false;
        }
        if (yes) {
            break;
        }
    }

    bool same = strcmp(name, c->ssid) == 0;
    char pass[sizeof(c->pass)] = "";
    if (pick == NULL || !pick->open) {
        for (;;) {
            printf("Password for \"%s\"%s: ", name,
                   same ? " (Enter = keep the saved one)"
                        : pick == NULL ? " (Enter = none)" : "");
            if (!read_line(pass, sizeof(pass), true)) {
                return false;
            }
            if (pass[0] == '\0' && same) {
                strlcpy(pass, c->pass, sizeof(pass));
                break;
            }
            if (valid_password(pass) && (pass[0] != '\0' || pick == NULL)) {
                break;
            }
            printf("A WiFi password has 8 to 63 characters.\n");
        }
    }
    strlcpy(c->ssid, name, sizeof(c->ssid));
    strlcpy(c->pass, pass, sizeof(c->pass));
    return true;
}

static void cmd_wifi(void)
{
    net_config_t c;
    net_config_load(&c);
    if (!wifi_dialog(&c)) {
        printf("Cancelled, nothing changed.\n");
        return;
    }
    if (!c.dhcp) {
        printf("The oven keeps its fixed address " IPSTR ". If this network uses other\n"
               "addresses, type ip afterwards.\n", IP2STR(&c.ip));
    }
    save_and_apply(&c);
}

/* False = cancelled. */
static bool ip_dialog(net_config_t *c)
{
    bool yes;
    if (!ask_yes_no("Get the address from the router (DHCP)?", c->dhcp, &yes)) {
        return false;
    }
    if (yes) {
        c->dhcp = true;
        return true;
    }
    if (c->dhcp) {
        /* What the router assigned is the best suggestion. */
        wifi_info_t w;
        wifi_sta_info(&w);
        if (w.connected) {
            c->ip = w.ip; c->mask = w.mask; c->gw = w.gw; c->dns = w.dns;
        }
        c->dhcp = false;
    }
    printf("Enter keeps the value in brackets.\n");
    for (;;) {
        if (!ask_ip("IP address ", &c->ip) || !ask_ip("Subnet mask", &c->mask) ||
            !ask_ip("Gateway    ", &c->gw) || !ask_ip("DNS server ", &c->dns)) {
            return false;
        }
        const char *why = check_addresses(c);
        if (why == NULL) {
            break;
        }
        printf("This does not work: %s.\n", why);
    }
    printf("Use an address outside the router's DHCP range.\n");
    return ask_yes_no("Save and use these settings?", true, &yes) && yes;
}

static void cmd_ip(void)
{
    net_config_t c;
    net_config_load(&c);
    if (!ip_dialog(&c)) {
        printf("Cancelled, nothing changed.\n");
        return;
    }
    save_and_apply(&c);
}

static void cmd_defaults(void)
{
    net_config_t c;
    net_config_defaults(&c);
    printf("Built-in settings: network \"%s\", ", c.ssid);
    if (c.dhcp) {
        printf("DHCP\n");
    } else {
        printf("fixed address " IPSTR "\n", IP2STR(&c.ip));
    }
    bool yes;
    if (!ask_yes_no("Forget the saved settings and use these?", false, &yes) || !yes) {
        printf("Cancelled, nothing changed.\n");
        return;
    }
    esp_err_t err = net_config_erase();
    if (err != ESP_OK) {
        printf("Cannot erase the settings (%s), nothing changed.\n", esp_err_to_name(err));
        return;
    }
    apply(&c);
}

bool console_log_enabled(void)
{
    return s_log;
}

static void cmd_log(void)
{
    printf("Any key stops.\n"
           "# time[s] T1[C] T1cold[C] T2[C] T2cold[C] SP[C] P[%%]\n");
    esp_log_level_set("*", ESP_LOG_INFO);
    s_log = true;
    while (poll_key() == KEY_NONE && !s_greet) {
    }
    s_log = false;
    esp_log_level_set("*", ESP_LOG_NONE);
}

/* ---- the task --------------------------------------------------------- */

static void run(char *line)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } commands[] = {
        { "help", cmd_help }, { "h", cmd_help }, { "?", cmd_help }, { "h?", cmd_help },
        { "status", cmd_status }, { "wifi", cmd_wifi }, { "ip", cmd_ip },
        { "defaults", cmd_defaults }, { "log", cmd_log },
    };
    /* Trim, and ignore the case. */
    while (*line == ' ') {
        line++;
    }
    size_t n = strlen(line);
    while (n > 0 && line[n - 1] == ' ') {
        line[--n] = '\0';
    }
    for (char *p = line; *p != '\0'; p++) {
        *p = (char)tolower((unsigned char)*p);
    }
    if (n == 0) {
        return;
    }
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        if (strcmp(line, commands[i].name) == 0) {
            commands[i].run();
            return;
        }
    }
    printf("Unknown command \"%s\". Type help for the list.\n", line);
}

static void console_task(void *arg)
{
    char line[64];
    for (;;) {
        if (s_greet) {
            vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
            s_greet = false;
            cmd_help();
        }
        printf("> ");
        if (read_line(line, sizeof(line), false)) {
            run(line);
        }
        while (!s_open) {       /* closed: wait quietly for the next one */
            poll_key();
        }
    }
}

esp_err_t console_start(void)
{
    esp_log_level_set("*", ESP_LOG_NONE);
    return xTaskCreate(console_task, "console", 6144, NULL, 3, NULL) == pdPASS
               ? ESP_OK : ESP_ERR_NO_MEM;
}
