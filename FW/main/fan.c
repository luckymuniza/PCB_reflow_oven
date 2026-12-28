/* Fan inverter (SUSWE, Doc/suswe.pdf) over Modbus RTU.
 *
 * All traffic runs in one low-priority task: it sends a command when there is
 * one and otherwise asks for the state once a second. So a missing inverter
 * only ever makes this task wait, never the web server or the control loop.
 *
 * Register 40000 + n is parameter Pn; the number is the address on the wire
 * (40000 = 9C40h). The inverter keeps a written P102 in RAM only (checked by
 * switching it off and on), so the speed variation may write it every
 * FAN_VARY_MS. Other parameters are not checked: do not write them cyclically.
 *
 * On the inverter P00 must be 5 (frequency from RS485) and P01 must be 2
 * (start/stop from RS485), or it answers but ignores the commands. */

#include "fan.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_check.h"
#include "esp_log.h"
#include "nvs.h"

#include "app_config.h"

static const char *TAG = "fan";

#define PIN_TX          GPIO_NUM_21
#define PIN_RX          GPIO_NUM_20
#define PIN_DERE        GPIO_NUM_0      /* low = transmit; open-drain only */
#define FAN_UART        UART_NUM_1

#define REG_FREQ_SOURCE 40000   /* P00, 5 = RS485 */
#define REG_RUN_SOURCE  40001   /* P01, 2 = RS485 */
#define REG_FREQ_MAX    40003   /* P03, 50.00 Hz from the factory */
#define REG_FREQ_SET    40102   /* P102 */
#define REG_RUN         40103   /* P103: bit 0 run, bit 1 reverse, ... */
#define REG_STATE       40180   /* bits 0-3: 1 = stopped, more = running */
#define REG_FAULT       40189

#define FN_READ         0x03
#define FN_WRITE        0x10

#define REPLY_TIMEOUT_MS 200
#define TRIES           3
#define POLL_MS         1000
#define TASK_PRIORITY   4       /* below the HTTP server (5) */

typedef enum { CMD_NONE = 0, CMD_START, CMD_STOP } cmd_t;

static SemaphoreHandle_t s_lock;    /* guards the variables below */
static fan_status_t      s_status = { .saved_pct = -1 };
static cmd_t             s_cmd;     /* newest command not yet taken */
static uint8_t           s_cmd_pct;
static bool              s_cmd_vary;
static TaskHandle_t      s_task;

/* ---- Modbus RTU ------------------------------------------------------- */

static uint16_t crc16(const uint8_t *p, size_t n)
{
    uint16_t crc = 0xFFFF;
    while (n--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++) {
            crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : crc >> 1;
        }
    }
    return crc;     /* goes out low byte first */
}

/* Send tx[0..n) plus CRC and receive a reply of want bytes, CRC included. */
static esp_err_t transfer(uint8_t *tx, size_t n, uint8_t *rx, size_t want)
{
    uint16_t crc = crc16(tx, n);
    tx[n++] = crc & 0xFF;
    tx[n++] = crc >> 8;

    /* The silence between frames, at least 3.5 characters (4 ms). */
    vTaskDelay(pdMS_TO_TICKS(20));
    uart_flush_input(FAN_UART);
    uart_write_bytes(FAN_UART, tx, n);
    ESP_RETURN_ON_ERROR(uart_wait_tx_done(FAN_UART, pdMS_TO_TICKS(100)), TAG, "send");

    int got = uart_read_bytes(FAN_UART, rx, want, pdMS_TO_TICKS(REPLY_TIMEOUT_MS));
    if (got <= 0) {
        return ESP_ERR_TIMEOUT;
    }
    /* An exception reply is always 5 bytes, shorter than any normal one. */
    if (got >= 5 && rx[0] == tx[0] && rx[1] == (tx[1] | 0x80) &&
        crc16(rx, 5) == 0) {
        ESP_LOGW(TAG, "register %d refused, exception %d",
                 (tx[2] << 8) | tx[3], rx[2]);
        return ESP_ERR_NOT_SUPPORTED;
    }
    /* The CRC over a frame including its own CRC is 0. */
    if ((size_t)got != want || rx[0] != tx[0] || rx[1] != tx[1] ||
        crc16(rx, want) != 0) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

static esp_err_t read_reg(uint16_t reg, uint16_t *value)
{
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < TRIES; i++) {
        uint8_t tx[8] = { FAN_MODBUS_ADDR, FN_READ, reg >> 8, reg & 0xFF, 0, 1 };
        uint8_t rx[7];      /* addr, fn, byte count, value, CRC */
        err = transfer(tx, 6, rx, sizeof(rx));
        if (err == ESP_OK && rx[2] != 2) {
            err = ESP_ERR_INVALID_RESPONSE;
        }
        if (err == ESP_OK) {
            *value = (uint16_t)((rx[3] << 8) | rx[4]);
            break;
        }
        if (err == ESP_ERR_NOT_SUPPORTED) {
            break;          /* it answered; asking again changes nothing */
        }
    }
    return err;
}

static esp_err_t write_reg(uint16_t reg, uint16_t value)
{
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < TRIES; i++) {
        uint8_t tx[11] = { FAN_MODBUS_ADDR, FN_WRITE, reg >> 8, reg & 0xFF,
                           0, 1, 2, value >> 8, value & 0xFF };
        uint8_t rx[8];      /* addr, fn, register, register count, CRC */
        err = transfer(tx, 9, rx, sizeof(rx));
        if (err == ESP_OK && memcmp(rx, tx, 6) != 0) {
            err = ESP_ERR_INVALID_RESPONSE;
        }
        if (err == ESP_OK || err == ESP_ERR_NOT_SUPPORTED) {
            break;
        }
    }
    return err;
}

/* ---- the saved speed --------------------------------------------------
 * Only a suggestion for the page's speed box. The fan never starts from it. */

#define NVS_NAMESPACE   "reflow"
#define NVS_KEY         "fan_pct"

static int8_t load_speed(void)
{
    nvs_handle_t h;
    uint8_t pct = 0;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return -1;
    }
    esp_err_t err = nvs_get_u8(h, NVS_KEY, &pct);
    nvs_close(h);
    return (err == ESP_OK && pct <= 100) ? (int8_t)pct : -1;
}

/* Called from the fan task only, which is also the only writer of saved_pct. */
static void save_speed(uint8_t pct)
{
    if (s_status.saved_pct == pct) {
        return;             /* spare the flash */
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, NVS_KEY, pct);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "speed not saved: %s", esp_err_to_name(err));
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.saved_pct = (int8_t)pct;
    xSemaphoreGive(s_lock);
}

/* ---- the task --------------------------------------------------------- */

/* Settings that decide whether the commands have any effect, logged each time
 * the inverter comes online. Frequencies are in 0.01 Hz, so P03 is normally
 * 5000, the same as FAN_FREQ_MAX. */
static void log_settings(void)
{
    uint16_t p00, p01, p03;
    if (read_reg(REG_FREQ_SOURCE, &p00) != ESP_OK ||
        read_reg(REG_RUN_SOURCE, &p01) != ESP_OK ||
        read_reg(REG_FREQ_MAX, &p03) != ESP_OK) {
        ESP_LOGW(TAG, "inverter online, but its settings cannot be read");
        return;
    }
    ESP_LOGI(TAG, "inverter online: P00=%u P01=%u P03=%u, 100 %% is sent as %d",
             p00, p01, p03, FAN_FREQ_MAX);
    if (p00 != 5) {
        ESP_LOGW(TAG, "P00 must be 5, or the speed is ignored");
    }
    if (p01 != 2) {
        ESP_LOGW(TAG, "P01 must be 2, or start and stop are ignored");
    }
}

static const char *error_text(esp_err_t err)
{
    return err == ESP_ERR_TIMEOUT       ? "inverter does not answer"
         : err == ESP_ERR_NOT_SUPPORTED ? "inverter refused the command"
                                        : "bad reply from the inverter";
}

static esp_err_t write_speed(int pct)
{
    pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    return write_reg(REG_FREQ_SET, (uint16_t)((pct * FAN_FREQ_MAX + 50) / 100));
}

/* The speed variation. Used by the fan task only. */
static int        s_swing;          /* offset in % now set, 0 = no variation */
static TickType_t s_swing_since;

static void set_swing(int swing)
{
    s_swing = swing;
    s_swing_since = xTaskGetTickCount();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.vary = swing != 0;
    xSemaphoreGive(s_lock);
}

/* Go to the other end of the swing. A failure ends the variation. */
static const char *swing_over(void)
{
    esp_err_t err = write_speed(s_status.speed_pct - s_swing);
    set_swing(err == ESP_OK ? -s_swing : 0);
    if (err == ESP_OK) {
        return NULL;
    }
    ESP_LOGW(TAG, "speed variation ended: %s", esp_err_to_name(err));
    return error_text(err);
}

static const char *run_command(cmd_t cmd, uint8_t pct, bool vary)
{
    esp_err_t err = ESP_OK;
    int swing = (cmd == CMD_START && vary) ? FAN_VARY_PCT : 0;
    set_swing(0);
    if (cmd == CMD_START) {
        /* Speed first, so the fan never starts at an old one. */
        err = write_speed(pct + swing);
        if (err == ESP_OK) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_status.speed_pct = pct;
            xSemaphoreGive(s_lock);
        }
    }
    if (err == ESP_OK) {
        err = write_reg(REG_RUN, cmd == CMD_START ? 1 : 0);
    }
    if (err == ESP_OK) {
        if (cmd == CMD_START) {
            ESP_LOGI(TAG, "start, %u %% +-%d", pct, swing);
            set_swing(swing);
            save_speed(pct);
        } else {
            ESP_LOGI(TAG, "stop");
        }
        return NULL;
    }
    ESP_LOGW(TAG, "command failed: %s", esp_err_to_name(err));
    return error_text(err);
}

/* Ticks until the next change of speed; more than POLL_MS if there is none. */
static TickType_t swing_wait(void)
{
    TickType_t passed = xTaskGetTickCount() - s_swing_since;
    if (s_swing == 0 || s_status.state != FAN_RUNNING) {
        return portMAX_DELAY;
    }
    return passed >= pdMS_TO_TICKS(FAN_VARY_MS) ? 0
         : pdMS_TO_TICKS(FAN_VARY_MS) - passed;
}

static void fan_task(void *arg)
{
    bool online = false;
    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        cmd_t   cmd = s_cmd;
        uint8_t pct = s_cmd_pct;
        bool    vary = s_cmd_vary;
        s_cmd = CMD_NONE;
        xSemaphoreGive(s_lock);

        const char *error = NULL;
        if (cmd != CMD_NONE) {
            error = run_command(cmd, pct, vary);
        } else if (swing_wait() == 0) {
            error = swing_over();
        }

        uint16_t state = 0, fault = 0;
        bool ok = read_reg(REG_STATE, &state) == ESP_OK &&
                  read_reg(REG_FAULT, &fault) == ESP_OK;
        if (ok && !online) {
            log_settings();
        } else if (!ok && online) {
            ESP_LOGW(TAG, "inverter does not answer");
        }
        online = ok;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = !ok ? FAN_OFFLINE
                       : (state & 0x0F) > 1 ? FAN_RUNNING : FAN_STOPPED;
        s_status.fault = ok ? fault : 0;
        if (cmd != CMD_NONE || error != NULL) {
            s_status.error = error;
        }
        s_status.busy = (s_cmd != CMD_NONE);    /* a newer one came meanwhile */
        xSemaphoreGive(s_lock);

        /* Until the next poll or change of speed, or at once when a command is
         * posted. */
        TickType_t wait = swing_wait();
        if (wait > pdMS_TO_TICKS(POLL_MS)) {
            wait = pdMS_TO_TICKS(POLL_MS);
        }
        ulTaskNotifyTake(pdTRUE, wait);
    }
}

/* ---- public ----------------------------------------------------------- */

static esp_err_t port_init(void)
{
    const uart_config_t cfg = {
        .baud_rate  = FAN_MODBUS_BAUD,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(uart_driver_install(FAN_UART, 256, 0, 0, NULL, 0), TAG, "install");
    ESP_RETURN_ON_ERROR(uart_param_config(FAN_UART, &cfg), TAG, "config");

    /* The driver switches the direction through RTS, from its interrupt right
     * after the last stop bit. RTS is high while sending; DERE is the other
     * way round, so it is inverted.
     *
     * DERE feeds the LED of an optocoupler whose resistor is on the 3.3 V
     * side, so the pin must never drive high: it is made open-drain BEFORE
     * the UART gets hold of it. Keep this order. */
    ESP_RETURN_ON_ERROR(uart_set_mode(FAN_UART, UART_MODE_RS485_HALF_DUPLEX), TAG, "mode");
    ESP_RETURN_ON_ERROR(uart_set_line_inverse(FAN_UART, UART_SIGNAL_RTS_INV), TAG, "invert");
    ESP_RETURN_ON_ERROR(uart_set_rts(FAN_UART, 1), TAG, "receive");
    ESP_RETURN_ON_ERROR(gpio_od_enable(PIN_DERE), TAG, "open-drain");
    return uart_set_pin(FAN_UART, PIN_TX, PIN_RX, PIN_DERE, UART_PIN_NO_CHANGE);
}

esp_err_t fan_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_status.saved_pct = load_speed();
    ESP_RETURN_ON_ERROR(port_init(), TAG, "RS485 port");
    return xTaskCreate(fan_task, "fan", 4096, NULL, TASK_PRIORITY, &s_task) == pdPASS
               ? ESP_OK : ESP_ERR_NO_MEM;
}

/* A newer command replaces one that has not been sent yet. */
static void post(cmd_t cmd, uint8_t pct, bool vary)
{
    if (s_task == NULL) {
        return;             /* fan_init() failed; the page shows "offline" */
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cmd = cmd;
    s_cmd_pct = pct;
    s_cmd_vary = vary;
    s_status.busy = true;
    s_status.error = NULL;
    xSemaphoreGive(s_lock);
    xTaskNotifyGive(s_task);
}

void fan_start(uint8_t speed_pct, bool vary)
{
    post(CMD_START, speed_pct > 100 ? 100 : speed_pct, vary);
}

void fan_stop(void)
{
    post(CMD_STOP, 0, false);
}

void fan_status(fan_status_t *out)
{
    if (s_task == NULL) {
        *out = (fan_status_t){ .state = FAN_OFFLINE, .saved_pct = -1 };
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_lock);
}
